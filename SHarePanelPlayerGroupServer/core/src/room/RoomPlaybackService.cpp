#include "syncplayer/room/RoomPlaybackService.h"

#include "syncplayer/lighting/LightingAssetStore.h"
#include "syncplayer/lighting/LightingBindingStore.h"

#include <cmath>
#include <cstdio>
#include <utility>
#include <variant>
#include <vector>

#include "FileUtil.h"
#include "JsonUtil.h"
#include "syncplayer/transport/MonoClock.h"

namespace syncplayer::room {
namespace {

std::uint8_t sessionBit(SessionId sessionId) noexcept
{
    return static_cast<std::uint8_t>(1u << sessionId);
}

constexpr const char* kRoomConfigFormat = "SP-LIGHTING-ROOM-CONFIG";
constexpr int kRoomConfigVersion = 1;

bool readInteger(const lighting::json::Value& object,
                 const char* key,
                 double minimum,
                 double maximum,
                 double& out)
{
    const lighting::json::Value* value = object.get(key);
    if (value == nullptr || value->type != lighting::json::Value::Type::Number) {
        return false;
    }
    if (value->number < minimum || value->number > maximum ||
        std::floor(value->number) != value->number) {
        return false;
    }
    out = value->number;
    return true;
}

bool parseRoomConfig(const lighting::json::Value& item,
                     RoomId& roomId,
                     protocol::LightingConfig& config,
                     std::string& error)
{
    if (item.type != lighting::json::Value::Type::Object) {
        error = "room entry must be an object";
        return false;
    }
    double room = 0.0;
    if (!readInteger(item, "roomId", 1.0, 4294967295.0, room)) {
        error = "roomId must be a positive integer";
        return false;
    }
    double epoch = 0.0;
    if (!readInteger(item, "epoch", 1.0, 4294967295.0, epoch)) {
        error = "epoch must be a positive integer";
        return false;
    }
    double defaultPort = 0.0;
    if (!readInteger(item, "defaultPort", 0.0, 65535.0, defaultPort)) {
        error = "defaultPort must be 0..65535";
        return false;
    }
    const lighting::json::Value* allowOverride = item.get("allowLocalOverride");
    if (allowOverride == nullptr ||
        allowOverride->type != lighting::json::Value::Type::Bool) {
        error = "allowLocalOverride must be a boolean";
        return false;
    }
    const lighting::json::Value* targets = item.get("targets");
    if (targets == nullptr || targets->type != lighting::json::Value::Type::Array) {
        error = "targets must be an array";
        return false;
    }

    protocol::LightingConfig parsed;
    parsed.epoch = static_cast<protocol::Epoch>(epoch);
    parsed.defaultPort = static_cast<std::uint16_t>(defaultPort);
    parsed.allowLocalOverride = allowOverride->boolean;
    for (const lighting::json::Value& targetValue : targets->array) {
        if (targetValue.type != lighting::json::Value::Type::Object) {
            error = "target must be an object";
            return false;
        }
        const lighting::json::Value* host = targetValue.get("host");
        if (host == nullptr || host->type != lighting::json::Value::Type::String ||
            host->text.empty()) {
            error = "target host must be a non-empty string";
            return false;
        }
        double port = 0.0;
        if (!readInteger(targetValue, "port", 0.0, 65535.0, port)) {
            error = "target port must be 0..65535";
            return false;
        }
        parsed.targets.push_back(protocol::LightingTarget{
            host->text, static_cast<std::uint16_t>(port)});
    }

    roomId = static_cast<RoomId>(room);
    config = std::move(parsed);
    return true;
}

protocol::RoomSnapshot toSnapshot(const RoomState& state)
{
    protocol::RoomSnapshot snapshot;
    snapshot.epoch = state.epoch;
    snapshot.playbackId = state.playbackId;
    snapshot.phase = state.phase;
    snapshot.controlRev = state.controlRev;
    snapshot.materialId = state.materialId;
    snapshot.materialHash = state.materialHash;
    snapshot.playlistRevision = state.playlistRevision;
    snapshot.positionUs = state.positionUs;
    snapshot.playing = state.playing;
    snapshot.muted = state.muted;
    snapshot.volume = state.volume;
    snapshot.expectedMask = state.expectedMask;
    snapshot.readyMask = state.readyMask;
    snapshot.stoppedMask = state.stoppedMask;
    return snapshot;
}

protocol::Prepare toPrepare(const RoomState& state)
{
    protocol::Prepare prepare;
    prepare.epoch = state.epoch;
    prepare.playbackId = state.playbackId;
    prepare.materialId = state.materialId;
    prepare.materialHash = state.materialHash;
    prepare.lightingHash = state.lightingHash;
    prepare.lightingId = state.lightingId;
    prepare.lightingSizeBytes = state.lightingSizeBytes;
    prepare.playlistRevision = state.playlistRevision;
    prepare.startPositionUs = state.startPositionUs;
    prepare.expectedMask = state.expectedMask;
    prepare.syncStrictness = state.syncStrictness;
    return prepare;
}

protocol::Scheduled toScheduled(const RoomState& state)
{
    protocol::Scheduled scheduled;
    scheduled.epoch = state.epoch;
    scheduled.playbackId = state.playbackId;
    scheduled.startAtHostMonoUs = state.startAtHostMonoUs;
    scheduled.startPositionUs = state.startPositionUs;
    return scheduled;
}

protocol::ErrorCode errorCodeFor(RoomError error) noexcept
{
    switch (error) {
    case RoomError::NotLeader:
    case RoomError::StorageConflict:
        return protocol::ErrorCode::NotLeader;
    case RoomError::StorageTimeout:
        return protocol::ErrorCode::Timeout;
    case RoomError::StorageUnavailable:
        return protocol::ErrorCode::Unavailable;
    case RoomError::InvalidCommand:
    case RoomError::SessionInvalid:
        return protocol::ErrorCode::BadRequest;
    case RoomError::StorageCorrupt:
        return protocol::ErrorCode::Internal;
    default:
        return protocol::ErrorCode::Conflict;
    }
}

} // namespace

RoomPlaybackService::RoomPlaybackService(storage::IRoomStateStore& store,
                                         std::size_t dedupCapacity,
                                         RoomClockFn clock)
    : store_(store)
    , dedupCapacity_(dedupCapacity == 0 ? 1 : dedupCapacity)
    , clock_(std::move(clock))
{
    if (!clock_) {
        clock_ = [] { return transport::steadyNowMonoUs(); };
    }
}

RoomPlaybackService::~RoomPlaybackService() = default;

void RoomPlaybackService::attachSessions(session::SessionService& sessions)
{
    sessions_ = &sessions;
}

RoomPlaybackService::RoomRuntime& RoomPlaybackService::ensureRoom(RoomId roomId) const
{
    const auto found = rooms_.find(roomId);
    if (found != rooms_.end()) {
        return *found->second;
    }

    // 懒加载只修改 mutable rooms_ 与指标，不改变可观测的服务身份。
    RoomPlaybackService& self = const_cast<RoomPlaybackService&>(*this);
    auto runtime = std::make_unique<RoomRuntime>(self, roomId);
    runtime->actor = std::make_unique<RoomActor>(
        roomId, store_, runtime->publisher, dedupCapacity_);

    const RoomStatus loaded = runtime->actor->load();
    if (loaded.ok()) {
        (void)runtime->actor->becomeLeader(runtime->actor->state().epoch + 1);
    }
    runtime->lastPublished = runtime->actor->state();
    runtime->hasPublished = true;

    RoomRuntime& reference = *runtime;
    rooms_.emplace(roomId, std::move(runtime));
    return reference;
}

RoomPlaybackService::RoomRuntime* RoomPlaybackService::findRoom(RoomId roomId) const
{
    const auto found = rooms_.find(roomId);
    return found == rooms_.end() ? nullptr : found->second.get();
}

protocol::Prepare RoomPlaybackService::resolveLightingBinding(
    protocol::Prepare prepare,
    const lighting::LightingBinding** outBinding) const
{
    if (outBinding != nullptr) {
        *outBinding = nullptr;
    }
    // 显式指定灯光的 Prepare 优先级最高（管理端/测试可直接覆盖绑定表）。
    if (lightingBindings_ == nullptr || !prepare.lightingId.empty() ||
        prepare.materialId.empty()) {
        return prepare;
    }
    const lighting::LightingBinding* binding =
        lightingBindings_->findForPrepare(prepare.materialId, prepare.materialHash);
    if (binding != nullptr) {
        prepare.lightingId = binding->lightingId;
        prepare.lightingHash = binding->lightingHash;
        if (outBinding != nullptr) {
            *outBinding = binding;
        }
    }
    return prepare;
}

RoomStatus RoomPlaybackService::validateLightingAsset(
    protocol::Prepare& prepare,
    const lighting::LightingBinding* binding) const
{
    if (prepare.lightingId.empty() || lightingAssets_ == nullptr) {
        return RoomStatus{};
    }
    const lighting::LightingAsset* asset = lightingAssets_->find(prepare.lightingId);
    if (asset == nullptr || !lightingAssets_->isAvailable(prepare.lightingId)) {
        return RoomStatus{RoomError::LightingNotFound,
                          "灯光文件不存在: " + prepare.lightingId};
    }
    if (!prepare.lightingHash.empty() && prepare.lightingHash != asset->sha256) {
        return RoomStatus{RoomError::LightingMismatch,
                          "Prepare 灯光哈希与仓库不一致: " + prepare.lightingId};
    }
    // 绑定兜底：视频素材必须与灯光帧率一致；纯音频按播放位置推进，不校验帧率。
    if (binding != nullptr && binding->mediaKind == lighting::MediaKind::Video) {
        if (binding->mediaFrameRateX100 == 0) {
            return RoomStatus{RoomError::LightingMismatch,
                              "绑定缺少视频素材帧率，无法校验灯光: " + binding->itemId};
        }
        if (asset->frameRateX100 != 0 &&
            asset->frameRateX100 != binding->mediaFrameRateX100) {
            return RoomStatus{RoomError::LightingMismatch,
                              "视频与灯光帧率不一致: video=" +
                                  std::to_string(binding->mediaFrameRateX100) +
                                  " lighting=" + std::to_string(asset->frameRateX100)};
        }
    }
    // 以仓库为准补全分发所需大小。
    prepare.lightingSizeBytes = asset->sizeBytes;
    return RoomStatus{};
}

bool RoomPlaybackService::isLeader(RoomId roomId) const
{
    return ensureRoom(roomId).actor->isLeader();
}

Epoch RoomPlaybackService::epoch(RoomId roomId) const
{
    return ensureRoom(roomId).actor->epoch();
}

protocol::RoomSnapshot RoomPlaybackService::snapshot(RoomId roomId) const
{
    return toSnapshot(ensureRoom(roomId).actor->state());
}

std::vector<RoomStatusView> RoomPlaybackService::roomStatusViews() const
{
    std::vector<RoomStatusView> views;
    for (const auto& entry : rooms_) {
        const RoomRuntime* runtime = entry.second.get();
        if (runtime == nullptr || runtime->actor == nullptr) {
            continue;
        }
        const RoomState& state = runtime->actor->state();
        RoomStatusView view;
        view.roomId = state.roomId;
        view.epoch = state.epoch;
        view.phase = state.phase;
        view.playbackId = state.playbackId;
        view.playing = state.playing;
        view.positionUs = state.positionUs;
        view.expectedMask = state.expectedMask;
        view.readyMask = state.readyMask;
        view.syncStrictness = state.syncStrictness;
        views.push_back(view);
    }
    return views;
}

bool RoomPlaybackService::addReplica(RoomId roomId, SessionId sessionId)
{
    RoomRuntime& runtime = ensureRoom(roomId);
    if (!runtime.actor->isLeader()) {
        return false;
    }
    const RoomStatus status = runtime.actor->addReplica(sessionId);
    if (!status.ok()) {
        return false;
    }
    runtime.memberMask = static_cast<std::uint8_t>(
        runtime.memberMask | sessionBit(sessionId));
    // Follow 准备阶段中途加入的分播同样受 10s Ready 回执超时约束。
    if (runtime.actor->state().phase == Phase::Preparing) {
        runtime.replicaPrepareDeadlineUs[sessionId] =
            clock_() + replicaPrepareTimeoutUs_;
    }
    return true;
}

bool RoomPlaybackService::removeReplica(RoomId roomId, SessionId sessionId)
{
    RoomRuntime& runtime = ensureRoom(roomId);
    if (!runtime.actor->isLeader()) {
        return false;
    }
    const RoomStatus status = runtime.actor->removeReplica(sessionId, clock_());
    if (!status.ok()) {
        return false;
    }
    runtime.memberMask = static_cast<std::uint8_t>(
        runtime.memberMask & static_cast<std::uint8_t>(~sessionBit(sessionId)));
    runtime.replicaPrepareDeadlineUs[sessionId] = 0;

    // 边界条件 2: 所有人都掉线了 → Server 清零房间快照。
    // 只在 Host 也不在时清零；否则踢掉最后一个分播（例如加载超时）不应取消本轮 Prepare。
    const bool hostPresent =
        sessions_ != nullptr && sessions_->hasSession(roomId, protocol::Role::Host, 0);
    if (runtime.memberMask == 0 && !hostPresent) {
        (void)runtime.actor->resetRoom();
        runtime.memberMask = 0;
        runtime.loadOnlyPlayback = false;
    }
    return true;
}

bool RoomPlaybackService::removeHost(RoomId roomId)
{
    RoomRuntime& runtime = ensureRoom(roomId);
    if (!runtime.actor->isLeader()) {
        return false;
    }
    RoomStatus status = runtime.actor->removeHost();
    if (!status.ok()) {
        return false;
    }
    runtime.hostReady = false;
    runtime.loadOnlyPlayback = false;
    // Host 离开：取消尚未到期的自动播放静默等待。
    runtime.hasPendingAutoPrepare = false;
    runtime.pendingAutoPrepare = protocol::Prepare{};
    // memberMask 只记录分播位（Host 不在其中），这里不能清 bit0——
    // 那是 Replica#0 的成员位。

    // 边界条件 3: Follow 模式单主播掉线
    // hostDisconnectAction=0 (StopAll, Follow 默认) → 走完整 HostCommand(Stop) 链路
    // hostDisconnectAction=1 (KeepPlaying) → 什么都不做，分播继续播
    if (runtime.actor->state().syncStrictness == 0 &&
        runtime.actor->state().hostDisconnectAction == 0 &&
        (runtime.actor->state().phase == Phase::Playing ||
         runtime.actor->state().phase == Phase::Paused ||
         runtime.actor->state().phase == Phase::Scheduled)) {
        const RoomState& state = runtime.actor->state();
        protocol::HostCommand stopCmd;
        stopCmd.auth.roomId = roomId;
        stopCmd.auth.role = protocol::Role::Host;
        stopCmd.auth.sessionId = 0;  // Host sessionId=0
        stopCmd.epoch = state.epoch;
        stopCmd.playbackId = state.playbackId;
        stopCmd.operationId = 0xFFFF0000 | static_cast<std::uint32_t>(state.controlRev + 1);  // 保证唯一
        stopCmd.hostSeq = state.maxHostSeq + 1;  // 保证递增
        stopCmd.command = protocol::CommandType::Stop;
        stopCmd.value = 0;
        (void)runtime.actor->hostCommand(stopCmd, clock_());
    }

    // 边界条件 2: 所有人都掉线了 → Server 清零房间快照
    if (runtime.memberMask == 0) {
        (void)runtime.actor->resetRoom();
    }
    return true;
}

RoomStatus RoomPlaybackService::prepareFollowAutoPlay(RoomId roomId,
                                                     protocol::Prepare request)
{
    RoomRuntime& runtime = ensureRoom(roomId);
    // 仅 Follow + Idle 才有静默等待语义；其余情况按立即提交处理（沿用既有校验结果）。
    if (request.syncStrictness != 0 || runtime.actor->state().phase != Phase::Idle) {
        return this->prepare(roomId, std::move(request));
    }

    // 静默等待窗口：房间保持 Idle，分播可继续加入，Host 不改变任何状态。
    // 在进入窗口前完成绑定解析与灯光文件校验，避免延迟到自动提交时才失败。
    const lighting::LightingBinding* binding = nullptr;
    request = resolveLightingBinding(std::move(request), &binding);
    const RoomStatus lightingStatus = validateLightingAsset(request, binding);
    if (!lightingStatus.ok()) {
        ++metrics_.prepareRejected;
        return lightingStatus;
    }
    runtime.pendingAutoPrepare = std::move(request);
    runtime.hasPendingAutoPrepare = true;
    runtime.autoPrepareDeadlineUs = clock_() + followAutoPlayJoinWindowUs_;
    ++metrics_.autoPlayWaits;
    return RoomStatus{};
}

RoomStatus RoomPlaybackService::prepareLoadOnly(RoomId roomId, protocol::Prepare request)
{
    const RoomStatus status = this->prepare(roomId, std::move(request));
    if (!status.ok()) {
        return status;
    }
    RoomRuntime* runtime = findRoom(roomId);
    if (runtime == nullptr) {
        return RoomStatus{RoomError::InvalidPhase, "room not found"};
    }
    // Ready 收齐后不自动起播：各端停在新素材第一帧。
    runtime->loadOnlyPlayback = true;
    ++metrics_.loadOnlyPrepares;
    return status;
}

RoomStatus RoomPlaybackService::startLoaded(RoomId roomId)
{
    RoomRuntime* runtime = findRoom(roomId);
    if (runtime == nullptr) {
        return RoomStatus{RoomError::InvalidPhase, "room not found"};
    }
    const RoomState& state = runtime->actor->state();
    if (!runtime->loadOnlyPlayback || state.phase != Phase::Preparing) {
        return RoomStatus{RoomError::InvalidPhase, "no loaded playback waiting"};
    }
    if (state.syncStrictness != 0) {
        return RoomStatus{RoomError::InvalidPhase, "sync-lock starts via host play"};
    }
    if (!runtime->hostReady || state.readyMask != state.expectedMask) {
        return RoomStatus{RoomError::BarrierIncomplete, "not all ready"};
    }

    protocol::Scheduled scheduled;
    scheduled.epoch = state.epoch;
    scheduled.playbackId = state.playbackId;
    scheduled.startAtHostMonoUs = clock_() + followStartLeadUs_;
    scheduled.startPositionUs = state.startPositionUs;
    return schedule(roomId, scheduled);
}

RoomStatus RoomPlaybackService::prepare(RoomId roomId, protocol::Prepare prepare)
{
    const lighting::LightingBinding* binding = nullptr;
    prepare = resolveLightingBinding(std::move(prepare), &binding);
    const RoomStatus lightingStatus = validateLightingAsset(prepare, binding);
    if (!lightingStatus.ok()) {
        ++metrics_.prepareRejected;
        return lightingStatus;
    }
    RoomRuntime& runtime = ensureRoom(roomId);
    // 立即 Prepare 覆盖尚未到期的自动播放静默窗口。
    runtime.hasPendingAutoPrepare = false;
    runtime.pendingAutoPrepare = protocol::Prepare{};
    // 默认恢复为「准备完成后按模式起播」；只加载模式由 prepareLoadOnly 在成功后置位。
    runtime.loadOnlyPlayback = false;
    // expectedMask 只覆盖分播；Host 由 hostReady 单独把关，不占掩码位（bit0 属于 Replica#0）。
    prepare.expectedMask = runtime.memberMask;
    runtime.hostReady = false;
    const protocol::MonoUs now = clock_();
    runtime.autoStartDeadlineUs = now + followJoinWindowUs_;
    // Follow：给当前每个待准备的分播设置 Ready 回执截止时刻。
    runtime.replicaPrepareDeadlineUs.fill(0);
    for (std::uint8_t i = 0; i <= protocol::kMaxReplicaSessionId; ++i) {
        if ((runtime.memberMask & sessionBit(i)) != 0) {
            runtime.replicaPrepareDeadlineUs[i] = now + replicaPrepareTimeoutUs_;
        }
    }

    const RoomStatus status = runtime.actor->prepare(prepare);
    if (status.ok()) {
        ++metrics_.prepares;
    } else {
        ++metrics_.prepareRejected;
    }
    return status;
}

RoomStatus RoomPlaybackService::schedule(RoomId roomId, protocol::Scheduled scheduled)
{
    RoomRuntime& runtime = ensureRoom(roomId);
    const RoomStatus status = runtime.actor->scheduled(scheduled);
    if (status.ok()) {
        runtime.loadOnlyPlayback = false;
        ++metrics_.schedules;
    } else {
        ++metrics_.scheduleRejected;
    }
    return status;
}

void RoomPlaybackService::onSessionMessage(RoomId roomId,
                                           protocol::Role role,
                                           SessionId sessionId,
                                           const protocol::Message& message)
{
    RoomRuntime* runtime = findRoom(roomId);
    if (runtime == nullptr || !runtime->actor->isLeader()) {
        return;
    }

    if (const auto* ready = std::get_if<protocol::Ready>(&message)) {
        if (role == protocol::Role::Host) {
            handleHostReady(roomId, *ready);
        } else if (role == protocol::Role::Replica) {
            handleReady(roomId, sessionId, *ready);
        }
        return;
    }
    if (const auto* stopped = std::get_if<protocol::Stopped>(&message)) {
        // Host 和 Replica 的 Stopped 都收——Host EOF 也进 Stop 屏障。
        // 这里用会话层认证过的 role，而不是消息体里的 auth.role，避免伪造。
        if (role == protocol::Role::Replica || role == protocol::Role::Host) {
            handleStopped(roomId, role, sessionId, *stopped);
        }
        return;
    }
    if (const auto* command = std::get_if<protocol::HostCommand>(&message)) {
        if (role == protocol::Role::Host) {
            handleHostCommand(roomId, *command);
        }
        return;
    }
    if (const auto* snapshot = std::get_if<protocol::HostPlaybackSnapshot>(&message)) {
        if (role == protocol::Role::Host) {
            handleHostSnapshot(roomId, *snapshot);
        }
        return;
    }
    if (const auto* timecode = std::get_if<protocol::Timecode>(&message)) {
        if (role == protocol::Role::Host) {
            handleTimecode(roomId, *timecode);
        }
        return;
    }
    if (std::holds_alternative<protocol::ResyncRequest>(message)) {
        handleResync(roomId, role, sessionId);
        return;
    }
}

void RoomPlaybackService::onSessionBound(RoomId roomId,
                                         protocol::Role role,
                                         SessionId sessionId)
{
    // 房间级灯光输出配置与 RoomState 解耦：加入成功即下发，客户端可先初始化输出。
    // 不依赖播放运行时是否已创建。
    sendLightingConfig(roomId, role, sessionId);
    RoomRuntime* runtime = findRoom(roomId);
    if (runtime == nullptr) {
        return;
    }
    if (runtime->actor->state().phase != Phase::Preparing) {
        return;
    }
    sendPrepare(roomId, role, sessionId);
}

void RoomPlaybackService::onTick(protocol::MonoUs nowMonoUs)
{
    for (auto& entry : rooms_) {
        RoomRuntime& runtime = *entry.second;
        // Follow 自动播放：静默等待窗口到期后才提交 Prepare（第一个动作=加载素材）。
        if (runtime.hasPendingAutoPrepare && nowMonoUs >= runtime.autoPrepareDeadlineUs) {
            protocol::Prepare pending = std::move(runtime.pendingAutoPrepare);
            runtime.hasPendingAutoPrepare = false;
            runtime.pendingAutoPrepare = protocol::Prepare{};
            (void)prepare(entry.first, std::move(pending));
        }
        (void)runtime.actor->pollTimeouts(nowMonoUs);
        // Follow：分播加载超时先踢人，再判定统一起播。
        checkPrepareTimeouts(entry.first, nowMonoUs);
        // 无分播时，加入窗口到期后主播自行起播。
        maybeAutoStart(entry.first, nowMonoUs);
    }
}

void RoomPlaybackService::onCommitted(RoomId roomId, const RoomState& state)
{
    RoomRuntime* runtime = findRoom(roomId);
    if (runtime == nullptr) {
        return;
    }

    if (state.phase == Phase::Idle) {
        runtime->loadOnlyPlayback = false;
    }
    const RoomState previous = runtime->lastPublished;
    const bool hadPublished = runtime->hasPublished;
    runtime->lastPublished = state;
    runtime->hasPublished = true;

    if (!hadPublished || sessions_ == nullptr) {
        return;
    }

    const bool preparing = state.phase == Phase::Preparing;
    const bool wasPreparing = previous.phase == Phase::Preparing;
    if (preparing &&
        (!wasPreparing || previous.playbackId != state.playbackId ||
         previous.expectedMask != state.expectedMask)) {
        const protocol::Message message = toPrepare(state);
        sessions_->broadcastToRoom(roomId, message, true);
        ++metrics_.prepareBroadcasts;
    }

    if (state.phase == Phase::Scheduled && previous.phase != Phase::Scheduled) {
        const protocol::Message message = toScheduled(state);
        sessions_->broadcastToRoom(roomId, message, true);
        ++metrics_.scheduledBroadcasts;
    }

    if (state.phase == Phase::Idle && previous.phase != Phase::Idle) {
        const protocol::Message message = toSnapshot(state);
        sessions_->broadcastToRoom(roomId, message, true);
    }
}

void RoomPlaybackService::onEvent(RoomId roomId, const RoomEvent& event)
{
    if (event.type == RoomEventType::AllReady) {
        if (sessions_ != nullptr) {
            protocol::AllReady allReady;
            allReady.epoch = event.epoch;
            allReady.playbackId = event.playbackId;
            allReady.readyMask = event.mask;
            const protocol::Message message = allReady;
            sessions_->broadcastToRoom(roomId, message, true);
            ++metrics_.allReadyBroadcasts;
        }

        // Follow 模式（syncStrictness=0）：分播 Ready 收齐后仍需 Host Ready 才统一起播；
        // 没有任何分播时，等 joinWindow 到期后主播单独起播。
        // Sync-Lock 模式保持 HEAD 行为——等 Host 显式 HostCommand(Play) 触发 Scheduled。
        maybeAutoStart(roomId, clock_());
        return;
    }
    if (event.type == RoomEventType::StopAborted) {
        ++metrics_.stopAborts;
    }
}

void RoomPlaybackService::onControl(RoomId roomId,
                                    const protocol::ControlEvent& control)
{
    if (sessions_ == nullptr) {
        return;
    }
    const protocol::Message message = control;
    sessions_->broadcastToRoom(roomId, message, false);
    ++metrics_.controlBroadcasts;
}

void RoomPlaybackService::sendPrepare(RoomId roomId,
                                      protocol::Role role,
                                      SessionId sessionId)
{
    RoomRuntime* runtime = findRoom(roomId);
    if (runtime == nullptr || sessions_ == nullptr) {
        return;
    }
    const protocol::Message message = toPrepare(runtime->actor->state());
    sessions_->sendToSession(roomId, role, sessionId, message);
}

void RoomPlaybackService::setLightingConfig(RoomId roomId, protocol::LightingConfig config)
{
    if (config.epoch == 0) {
        // 清除：epoch=0 只作进程内 API，不写到线上。
        const auto found = lightingConfigs_.find(roomId);
        if (found == lightingConfigs_.end()) {
            return;
        }
        // 以自增版本的空目标配置重下发，客户端据此回落到本地/默认广播。
        protocol::LightingConfig cleared;
        cleared.epoch = found->second.epoch + 1;
        cleared.defaultPort = 6454;
        cleared.allowLocalOverride = true;
        lightingConfigs_[roomId] = cleared;
        persistLightingConfigs();
        broadcastLightingConfig(roomId, cleared);
        return;
    }
    // 房间配置版本单调递增，避免调用方复用 epoch 导致客户端按旧版本丢弃。
    const auto existing = lightingConfigs_.find(roomId);
    if (existing != lightingConfigs_.end() && config.epoch <= existing->second.epoch) {
        config.epoch = existing->second.epoch + 1;
    }
    lightingConfigs_[roomId] = config;
    persistLightingConfigs();
    broadcastLightingConfig(roomId, config);
}

void RoomPlaybackService::broadcastLightingConfig(RoomId roomId,
                                                  const protocol::LightingConfig& config)
{
    if (sessions_ == nullptr) {
        return;
    }
    const protocol::Message message = config;
    sessions_->sendToSession(roomId, protocol::Role::Host, 0, message);
    RoomRuntime* runtime = findRoom(roomId);
    if (runtime == nullptr) {
        return;
    }
    for (std::uint8_t index = 0; index <= protocol::kMaxReplicaSessionId; ++index) {
        if ((runtime->memberMask & sessionBit(index)) != 0) {
            sessions_->sendToSession(roomId, protocol::Role::Replica, index, message);
        }
    }
}

bool RoomPlaybackService::loadLightingConfigs(std::string path, std::string* detail)
{
    lightingConfigPath_ = std::move(path);
    lightingConfigs_.clear();
    if (lightingConfigPath_.empty()) {
        return true;
    }

    std::string text;
    bool missing = false;
    std::string error;
    if (!lighting::readWholeFile(lightingConfigPath_, text, missing, error)) {
        if (missing) {
            return true;
        }
        if (detail != nullptr) {
            *detail = error;
        }
        return false;
    }

    lighting::json::Value root;
    if (!lighting::json::parse(text, root, error)) {
        if (detail != nullptr) {
            *detail = "invalid room-config JSON: " + error;
        }
        return false;
    }
    if (root.type != lighting::json::Value::Type::Object) {
        if (detail != nullptr) {
            *detail = "room-config root must be an object";
        }
        return false;
    }
    const lighting::json::Value* format = root.get("format");
    if (format == nullptr || format->type != lighting::json::Value::Type::String ||
        format->text != kRoomConfigFormat) {
        if (detail != nullptr) {
            *detail = "unsupported room-config format";
        }
        return false;
    }
    const lighting::json::Value* version = root.get("version");
    if (version == nullptr || version->type != lighting::json::Value::Type::Number ||
        version->number != static_cast<double>(kRoomConfigVersion)) {
        if (detail != nullptr) {
            *detail = "unsupported room-config version";
        }
        return false;
    }
    const lighting::json::Value* rooms = root.get("rooms");
    if (rooms == nullptr || rooms->type != lighting::json::Value::Type::Array) {
        if (detail != nullptr) {
            *detail = "room-config rooms must be an array";
        }
        return false;
    }

    std::map<RoomId, protocol::LightingConfig> parsed;
    for (const lighting::json::Value& item : rooms->array) {
        RoomId roomId = 0;
        protocol::LightingConfig config;
        if (!parseRoomConfig(item, roomId, config, error)) {
            if (detail != nullptr) {
                *detail = error;
            }
            return false;
        }
        if (parsed.find(roomId) != parsed.end()) {
            if (detail != nullptr) {
                *detail = "duplicate roomId in room-config: " + std::to_string(roomId);
            }
            return false;
        }
        parsed.emplace(roomId, std::move(config));
    }
    lightingConfigs_.swap(parsed);
    return true;
}

void RoomPlaybackService::persistLightingConfigs() const
{
    if (lightingConfigPath_.empty()) {
        return;
    }
    lighting::ensureDirectories(lighting::parentDirectory(lightingConfigPath_));

    std::string text = "{\n  \"format\": \"";
    text += kRoomConfigFormat;
    text += "\",\n  \"version\": ";
    text += std::to_string(kRoomConfigVersion);
    text += ",\n  \"rooms\": [";
    bool first = true;
    for (const auto& entry : lightingConfigs_) {
        text += first ? "\n" : ",\n";
        first = false;
        text += "    {\"roomId\": " + std::to_string(entry.first);
        text += ", \"epoch\": " + std::to_string(entry.second.epoch);
        text += ", \"defaultPort\": " + std::to_string(entry.second.defaultPort);
        text += ", \"allowLocalOverride\": ";
        text += entry.second.allowLocalOverride ? "true" : "false";
        text += ", \"targets\": [";
        for (std::size_t index = 0; index < entry.second.targets.size(); ++index) {
            if (index != 0) {
                text += ", ";
            }
            const protocol::LightingTarget& target = entry.second.targets[index];
            text += "{\"host\": \"" + lighting::json::escape(target.host) +
                    "\", \"port\": " + std::to_string(target.port) + "}";
        }
        text += "]}";
    }
    if (!first) {
        text += "\n  ";
    }
    text += "]}\n";

    std::string error;
    if (!lighting::writeWholeFile(lightingConfigPath_, text, error)) {
        std::fprintf(stderr, "[lighting] persist room-config failed: %s\n", error.c_str());
    }
}

void RoomPlaybackService::sendLightingConfig(RoomId roomId,
                                             protocol::Role role,
                                             SessionId sessionId)
{
    if (sessions_ == nullptr) {
        return;
    }
    const auto entry = lightingConfigs_.find(roomId);
    if (entry == lightingConfigs_.end()) {
        return;
    }
    const protocol::Message message = entry->second;
    sessions_->sendToSession(roomId, role, sessionId, message);
}

void RoomPlaybackService::handleReady(RoomId roomId,
                                      SessionId sessionId,
                                      const protocol::Ready& ready)
{
    RoomRuntime* runtime = findRoom(roomId);
    if (runtime == nullptr) {
        return;
    }
    const RoomStatus status = runtime->actor->ready(ready);
    if (status.ok()) {
        ++metrics_.readyAccepted;
        // Ready=true → 解除该分播的超时；Ready=false → 重新计时。
        runtime->replicaPrepareDeadlineUs[sessionId] =
            ready.ready ? 0 : clock_() + replicaPrepareTimeoutUs_;
        return;
    }
    ++metrics_.readyRejected;
    sendError(roomId, protocol::Role::Replica, sessionId, errorCodeFor(status.code),
              "ready rejected");
}

void RoomPlaybackService::handleHostReady(RoomId roomId, const protocol::Ready& ready)
{
    RoomRuntime* runtime = findRoom(roomId);
    if (runtime == nullptr) {
        return;
    }
    const RoomState& state = runtime->actor->state();
    if (state.phase != Phase::Preparing || ready.epoch != state.epoch ||
        ready.playbackId != state.playbackId) {
        ++metrics_.readyRejected;
        return;
    }
    if (!ready.ready) {
        // Host 撤回 Ready（例如重新预热失败）。
        runtime->hostReady = false;
        return;
    }
    if (ready.materialHash != state.materialHash) {
        ++metrics_.readyRejected;
        return;
    }
    // 灯光：双方都有哈希才比对，空值视为未启用（兼容旧客户端/未接灯光）。
    if (!ready.lightingHash.empty() && !state.lightingHash.empty() &&
        ready.lightingHash != state.lightingHash) {
        ++metrics_.readyRejected;
        return;
    }
    if (!ready.lightingId.empty() && !state.lightingId.empty() &&
        ready.lightingId != state.lightingId) {
        ++metrics_.readyRejected;
        return;
    }
    runtime->hostReady = true;
    ++metrics_.readyAccepted;
    maybeAutoStart(roomId, clock_());
}

void RoomPlaybackService::checkPrepareTimeouts(RoomId roomId, protocol::MonoUs nowMonoUs)
{
    RoomRuntime* runtime = findRoom(roomId);
    if (runtime == nullptr || sessions_ == nullptr) {
        return;
    }
    const RoomState& state = runtime->actor->state();
    if (state.syncStrictness != 0 || state.phase != Phase::Preparing) {
        return;
    }

    for (std::uint8_t i = 0; i <= protocol::kMaxReplicaSessionId; ++i) {
        const protocol::MonoUs deadline = runtime->replicaPrepareDeadlineUs[i];
        if (deadline == 0 || nowMonoUs < deadline) {
            continue;
        }
        runtime->replicaPrepareDeadlineUs[i] = 0;
        if ((runtime->memberMask & sessionBit(i)) == 0) {
            continue;
        }
        ++metrics_.prepareTimeouts;
        // 关闭连接 → SessionService::onClosed → 解绑 → removeReplica → 收缩 expectedMask，
        // 从而解除对统一起播的阻塞（解码卡死的分播不会拖垮全房间）。
        if (!sessions_->kickSession(roomId, protocol::Role::Replica, i,
                                    transport::CloseReason::LocalClose)) {
            (void)removeReplica(roomId, i);
        }
    }
}

void RoomPlaybackService::maybeAutoStart(RoomId roomId, protocol::MonoUs nowMonoUs)
{
    RoomRuntime* runtime = findRoom(roomId);
    if (runtime == nullptr || sessions_ == nullptr) {
        return;
    }

    if (runtime->loadOnlyPlayback) {
        // 只加载不起播：停在 Preparing 显示首帧，等待显式起播。
        return;
    }
    const RoomState& state = runtime->actor->state();
    if (state.syncStrictness != 0 || state.phase != Phase::Preparing) {
        return;
    }
    // 必须等 Host 素材也准备好；只等服务端 Ready 屏障（分播）不够。
    if (!runtime->hostReady) {
        return;
    }
    if (state.readyMask != state.expectedMask) {
        return;
    }
    // 没有任何分播：先给 joinWindowUs 的机会让分播加入，超时才允许主播单独起播。
    if (runtime->memberMask == 0 && nowMonoUs < runtime->autoStartDeadlineUs) {
        return;
    }

    protocol::Scheduled scheduled;
    scheduled.epoch = state.epoch;
    scheduled.playbackId = state.playbackId;
    scheduled.startAtHostMonoUs = nowMonoUs + followStartLeadUs_;
    scheduled.startPositionUs = state.startPositionUs;
    (void)schedule(roomId, scheduled);
}

void RoomPlaybackService::handleStopped(RoomId roomId,
                                        protocol::Role role,
                                        SessionId sessionId,
                                        const protocol::Stopped& stopped)
{
    RoomRuntime* runtime = findRoom(roomId);
    if (runtime == nullptr) {
        return;
    }
    const RoomStatus status = runtime->actor->stopped(stopped, role, clock_());
    if (status.ok()) {
        ++metrics_.stoppedAccepted;
        return;
    }
    ++metrics_.stoppedRejected;
    sendError(roomId, protocol::Role::Replica, sessionId, errorCodeFor(status.code),
              "stopped rejected");
}

void RoomPlaybackService::handleHostCommand(RoomId roomId,
                                            const protocol::HostCommand& command)
{
    RoomRuntime* runtime = findRoom(roomId);
    if (runtime == nullptr) {
        return;
    }

    const HostCommandOutcome outcome = runtime->actor->hostCommand(command, clock_());

    protocol::HostCommandResult result;
    result.operationId = command.operationId;
    result.hostSeq = command.hostSeq;
    result.result = outcome.result;
    result.controlRev = outcome.controlRev;
    result.epoch = outcome.epoch;
    result.playbackId = outcome.playbackId;
    if (sessions_ != nullptr) {
        const protocol::Message message = result;
        sessions_->sendToSession(roomId, protocol::Role::Host, 0, message);
    }

    if (outcome.result == protocol::CommitResult::Committed ||
        outcome.result == protocol::CommitResult::DuplicateCommitted) {
        ++metrics_.hostCommands;
    } else {
        ++metrics_.hostCommandRejected;
    }
}

void RoomPlaybackService::handleHostSnapshot(
    RoomId roomId,
    const protocol::HostPlaybackSnapshot& snapshot)
{
    RoomRuntime* runtime = findRoom(roomId);
    if (runtime == nullptr) {
        return;
    }
    const RoomStatus status = runtime->actor->hostSnapshot(snapshot);
    if (!status.ok()) {
        sendError(roomId, protocol::Role::Host, 0, errorCodeFor(status.code),
                  "host snapshot rejected");
    }
}

void RoomPlaybackService::handleTimecode(RoomId roomId,
                                         const protocol::Timecode& timecode)
{
    RoomRuntime* runtime = findRoom(roomId);
    if (runtime == nullptr) {
        return;
    }

    const RoomState& state = runtime->actor->state();
    if (timecode.epoch != state.epoch || timecode.playbackId != state.playbackId ||
        state.playbackId == 0) {
        return;
    }
    if (state.phase != Phase::Playing && state.phase != Phase::Paused) {
        return;
    }

    const bool samePlayback = runtime->timecodeEpoch == timecode.epoch &&
        runtime->timecodePlaybackId == timecode.playbackId;
    if (samePlayback && timecode.sampleSeq <= runtime->timecodeSeq) {
        ++metrics_.staleTimecodes;
        return;
    }

    runtime->timecodeEpoch = timecode.epoch;
    runtime->timecodePlaybackId = timecode.playbackId;
    runtime->timecodeSeq = timecode.sampleSeq;
    ++metrics_.timecodesForwarded;

    if (sessions_ != nullptr) {
        (void)sessions_->broadcastTimecode(roomId, timecode);
    }
}

void RoomPlaybackService::handleResync(RoomId roomId,
                                       protocol::Role role,
                                       SessionId sessionId)
{
    if (sessions_ == nullptr) {
        return;
    }
    const protocol::RoomSnapshot current = snapshot(roomId);
    if (current.epoch == 0) {
        return;
    }
    if (sessions_->sendSnapshotToSession(roomId, role, sessionId, current, true)) {
        ++metrics_.resyncs;
    }
}

void RoomPlaybackService::sendError(RoomId roomId,
                                    protocol::Role role,
                                    SessionId sessionId,
                                    protocol::ErrorCode code,
                                    const char* detail)
{
    if (sessions_ == nullptr) {
        return;
    }
    protocol::ErrorReply reply;
    reply.code = code;
    reply.retryable = false;
    reply.message = detail == nullptr ? "rejected" : detail;
    const protocol::Message message = reply;
    sessions_->sendToSession(roomId, role, sessionId, message);
}

} // namespace syncplayer::room
