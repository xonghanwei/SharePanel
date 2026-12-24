#include "syncplayer/servercatalog/ServerRoomManager.h"

#include <set>
#include <variant>
#include <vector>

#include <utility>

#include "syncplayer/protocol/MessageValidator.h"
#include "syncplayer/servercatalog/RoomRuntime.h"
#include "syncplayer/servercatalog/role/HostRole.h"
#include "syncplayer/servercatalog/role/ReplicaRole.h"
#include "syncplayer/transport/MonoClock.h"

namespace syncplayer::servercatalog {

ServerRoomManager::ServerRoomManager(protocol::RoomId roomId, RoomManagerMode mode)
    : roomId_(roomId)
    , mode_(mode)
{
    roleHandlers_.emplace(protocol::Role::Host, std::make_unique<HostRole>(this));
    roleHandlers_.emplace(protocol::Role::Replica, std::make_unique<ReplicaRole>(this));
    setTakeover(protocol::Role::Host, mode_ == RoomManagerMode::Takeover);
}

ServerRoomManager::~ServerRoomManager() = default;

void ServerRoomManager::onBytes(const SessionRef& session, protocol::ByteView bytes)
{
    if (session.roomId != roomId_ || bytes.data == nullptr || bytes.size == 0) {
        return;
    }

    observed_.bytesReceived += bytes.size;
    ConnectionState& state = connections_[session.connectionId];
    state.decoder.append(bytes);

    for (;;) {
        protocol::FrameDecodeResult result = state.decoder.nextFrame();
        if (result.status.needMoreData()) {
            break;
        }
        if (!result.status.ok()) {
            ++observed_.decodeErrors;
            logEvent("decode_error", result.status.detail);
            state.decoder.reset();
            break;
        }
        const protocol::Frame& frame = result.frame;
        deliver(session,
                frame.header,
                protocol::ByteView{frame.payload.data(), frame.payload.size()});
    }
}

void ServerRoomManager::deliver(const SessionRef& session,
                          const protocol::FrameHeader& header,
                          protocol::ByteView payload,
                          bool allowExecution)
{
    if (session.roomId != roomId_) {
        return;
    }
    // 已被本房踢出的会话：不再执行其后续消息；新绑定会清除退役标记。
    if (isLocallyRetired(session.role, session.sessionId, session.generation) &&
        !isSessionBound(session)) {
        ++observed_.roleRejectedMessages;
        return;
    }

    protocol::MessageDecodeResult decoded = protocol::decodeFramePayload(header, payload);
    if (!decoded.status.ok() || !decoded.message.has_value()) {
        ++observed_.decodeErrors;
        logEvent("decode_error", decoded.status.detail);
        return;
    }
    ++observed_.framesDecoded;

    const protocol::WireStatus valid = protocol::validateMessage(*decoded.message);
    if (!valid.ok()) {
        ++observed_.validateErrors;
        logEvent("validate_error", valid.detail);
        return;
    }
    ++observed_.messagesValidated;
    ++observed_.byType[header.type];
    ++observed_.expectations;

    lastExpectation_ = RoomExpectation{};
    lastExpectation_.roomId = roomId_;
    lastExpectation_.connectionId = session.connectionId;
    lastExpectation_.type = header.type;
    lastExpectation_.role = session.role;

    switch (classifyMessage(header.type)) {
    case MessageClass::Routing:
        lastExpectation_.handler = "router";
        lastExpectation_.action = ExpectedAction::Route;
        lastExpectation_.accepted = true;
        ++observed_.routingMessages;
        return;
    case MessageClass::Connection:
        lastExpectation_.handler = "transport";
        lastExpectation_.action = ExpectedAction::Connection;
        lastExpectation_.accepted = true;
        ++observed_.connectionLevelMessages;
        return;
    case MessageClass::RoomLevel:
        lastExpectation_.handler = "room-domain";
        lastExpectation_.action = ExpectedAction::RoomLevel;
        lastExpectation_.accepted = true;
        lastExpectation_.mayChangeState = true;
        ++observed_.roomLevelMessages;
        // PlaybackFinished 归类为房间级消息，但同样是主播状态上报，需刷新副本。
        if (session.role == protocol::Role::Host && decoded.message
            && std::holds_alternative<protocol::PlaybackFinished>(*decoded.message)) {
            noteHostMessage(*decoded.message, transport::steadyNowMonoUs());
        }
        return;
    case MessageClass::RoleBound: {
        ++observed_.roleBoundMessages;
        IRoomRoleHandler* handler = roleHandler(session.role);
        const bool accepts = handler != nullptr && handler->accepts(*decoded.message);
        lastExpectation_.handler = handler != nullptr ? handler->handlerName() : "none";
        lastExpectation_.roleAction = handler != nullptr ? handler->plan(*decoded.message)
                                                         : RoleAction::None;
        lastExpectation_.action = handler != nullptr ? handler->businessAction()
                                                     : ExpectedAction::None;
        lastExpectation_.accepted = accepts;
        // Resync 只回快照，不改房间状态；其余业务消息可能改状态但无法确定。
        lastExpectation_.mayChangeState = accepts
            && header.type != protocol::MessageType::ResyncRequest;
        if (!accepts) {
            ++observed_.roleRejectedMessages;
            return;
        }
        handler->onMessage(session, *decoded.message);
        // R-28：主播上报即刷新管家持有的全量状态副本；不改执行路径。
        if (session.role == protocol::Role::Host) {
            noteHostMessage(*decoded.message, transport::steadyNowMonoUs());
        }
        lastExpectation_.roleAction = handler->lastAction();
        // 接管：角色实现通过 IRoomContext 执行；是否执行只看该角色自己的接管标记。
        // allowExecution=false 时只观察不执行，由校验后入口 routeValidated 执行。
        if (allowExecution && handler->takeoverActive()) {
            handler->execute(session, *decoded.message, *this);
        }
        // 角色计数直接取角色实现自己的记录，房间层不出现角色判断。
        if (IRoomRoleHandler* host = roleHandler(protocol::Role::Host)) {
            observed_.hostMessages = host->handledMessages();
        }
        if (IRoomRoleHandler* replica = roleHandler(protocol::Role::Replica)) {
            observed_.replicaMessages = replica->handledMessages();
        }
        return;
    }
    case MessageClass::Unknown:
        lastExpectation_.handler = "none";
        lastExpectation_.action = ExpectedAction::None;
        lastExpectation_.accepted = false;
        ++observed_.unclassifiedMessages;
        return;
    }
}

void ServerRoomManager::onBound(const SessionRef& session)
{
    (void)bindSession(session);
}

void ServerRoomManager::onClosed(const SessionRef& session, TeardownReason reason)
{
    // 生命周期入口与显式释放同口径：成员摘除、角色收尾、镜像复位都在本房内部完成。
    (void)releaseSession(session, reason);
}

bool ServerRoomManager::bindSession(const SessionRef& session)
{
    return bindSession(session, nullptr);
}

bool ServerRoomManager::bindSession(const SessionRef& session, std::uint8_t* outSlot)
{
    if (session.roomId != roomId_) {
        return false;
    }
    // 同一连接改绑到不同会话：先丢掉旧解码残余，避免半帧跨会话污染。
    const auto existing = boundSessions_.find(session.connectionId);
    if (existing != boundSessions_.end() &&
        (existing->second.role != session.role ||
         existing->second.sessionId != session.sessionId)) {
        boundSessions_.erase(existing);
        resetConnection(session.connectionId);
    }

    // 容量校验（v5.6）：同一会话已在房内则视为重绑，不计新增。
    bool sameSessionBound = false;
    for (const auto& entry : boundSessions_) {
        if (entry.second.role == session.role &&
            entry.second.sessionId == session.sessionId) {
            sameSessionBound = true;
            break;
        }
    }
    // v5.9：同端（endpointGuid 相同）或同角色主播的旧绑定先摘除，不占名额。
    // 主播必须全房唯一：客户端重试/重连会新建会话，旧主播绑定若残留，
    // 会把 6 个名额占满，导致后续分播全部 bind=failed。
    if (!sameSessionBound) {
        SessionRef stale;
        bool found = false;
        for (const auto& entry : boundSessions_) {
            if (entry.second.role != session.role ||
                entry.second.sessionId == session.sessionId ||
                entry.second.connectionId == session.connectionId) {
                continue;
            }
            const bool sameHost = session.role == protocol::Role::Host;
            const bool sameEndpoint = !protocol::isNullGuid(session.endpointGuid) &&
                entry.second.endpointGuid == session.endpointGuid;
            if (sameHost || sameEndpoint) {
                stale = entry.second;
                found = true;
                break;
            }
        }
        if (found) {
            enqueueKick(stale, transport::steadyNowMonoUs());
            boundSessions_.erase(stale.connectionId);
        }
    }
    if (!sameSessionBound && boundSessions_.size() >= maxMembers_) {
        return false;
    }
    // Follow 首窗：主播加入即开窗；每个新分播加入把窗口重置为满时长。
    // 分播离开不重置（用户口径未要求，保持不补规则）。
    if (!sameSessionBound && followJoinWindowUs_ > 0) {
        const protocol::MonoUs nowMonoUs = transport::steadyNowMonoUs();
        if (session.role == protocol::Role::Host) {
            hostBound_ = true;
            followJoinWindowArmed_ = true;
            followJoinWindowDeadlineMonoUs_ = nowMonoUs + followJoinWindowUs_;
        } else if (hostBound_ && followJoinWindowArmed_ &&
                   nowMonoUs < followJoinWindowDeadlineMonoUs_) {
            followJoinWindowDeadlineMonoUs_ = nowMonoUs + followJoinWindowUs_;
        }
    } else if (session.role == protocol::Role::Host) {
        hostBound_ = true;
    }

    // 占位冲突：同一会话仍绑在旧连接上，踢旧的，新绑定接替。
    {
        SessionRef stale;
        for (const auto& entry : boundSessions_) {
            if (entry.second.connectionId != session.connectionId &&
                entry.second.role == session.role &&
                entry.second.sessionId == session.sessionId) {
                stale = entry.second;
                break;
            }
        }
        if (stale.connectionId != 0) {
            enqueueKick(stale, transport::steadyNowMonoUs());
        }
    }

    SessionRef bound = session;
    // 分配最小空闲槽位：主播优先 0，其余按 0..maxMembers-1 取空。
    if (bound.slot == protocol::kUnassignedSlot) {
        std::set<std::uint8_t> used;
        for (const auto& entry : boundSessions_) {
            if (entry.second.role == session.role &&
                entry.second.sessionId == session.sessionId) {
                continue;
            }
            used.insert(entry.second.slot);
        }
        for (std::size_t slot = 0; slot < maxMembers_; ++slot) {
            const auto candidate = static_cast<std::uint8_t>(slot);
            if (used.find(candidate) == used.end()) {
                bound.slot = candidate;
                break;
            }
        }
        if (bound.slot == protocol::kUnassignedSlot) {
            bound.slot = 0;
        }
    }
    boundSessions_[session.connectionId] = bound;
    if (outSlot != nullptr) {
        *outSlot = bound.slot;
    }
    // 新绑定生效即清除本地退役标记，重连可正常进房。
    locallyRetired_.erase(std::make_pair(session.role, session.sessionId));
    // 收尾中不接受新成员：直接入本层踢人队列（旧 hostContext_ 直发已封闭，仅保留代码）。
    if (teardownState_ == RoomTeardownState::Draining) {
        enqueueKick(bound, transport::steadyNowMonoUs());
        return false;
    }
    if (IRoomRoleHandler* handler = roleHandler(session.role)) {
        handler->onBound(bound);
    }
    return true;
}

std::uint8_t ServerRoomManager::slotOf(protocol::Role role,
                                       protocol::Guid sessionId) const
{
    for (const auto& entry : boundSessions_) {
        if (entry.second.role == role && entry.second.sessionId == sessionId) {
            return entry.second.slot;
        }
    }
    return protocol::kUnassignedSlot;
}

bool ServerRoomManager::releaseSession(const SessionRef& session, TeardownReason reason)
{
    if (session.roomId != roomId_) {
        return false;
    }
    const bool hadMembers = !boundSessions_.empty();
    const bool wasBound = boundSessions_.erase(session.connectionId) > 0;
    // 主播离开即解散房间（Follow 与 Sync-Lock 一致）：踢出全部分播，
    // 成员清零后由下方“房间转空”统一重置房间状态与镜像。
    if (wasBound && session.role == protocol::Role::Host) {
        const protocol::MonoUs now = transport::steadyNowMonoUs();
        for (auto it = boundSessions_.begin(); it != boundSessions_.end();) {
            if (it->second.role == protocol::Role::Replica) {
                enqueueKick(it->second, now);
                it = boundSessions_.erase(it);
            } else {
                ++it;
            }
        }
        hostBound_ = false;
        followJoinWindowArmed_ = false;
        followJoinWindowDeadlineMonoUs_ = 0;
        followHostLoadDeadlineUs_ = 0;
        followHostPrepareSentUs_ = 0;
        followHostReadyUs_ = 0;
        followPlayingAckArmed_ = false;
        followHostPlayingAckAtUs_ = 0;
        followPlayingExpected_.clear();
        followPlayingAcked_.clear();
        followAwaitingLoad_.clear();
        currentFollowPrepare_.reset();
        hostStateCopy_ = HostStateCopy{};
    }
    if (wasBound && session.role == protocol::Role::Replica) {
        followLoadDeadlines_.erase(session.sessionId);
        followAwaitingLoad_.erase(session.sessionId);
        followPlayingExpected_.erase(session.sessionId);
        followPlayingAcked_.erase(session.sessionId);
    }
    // 释放即丢弃该连接的解码状态：切房/重进复用连接时不再残留旧半帧。
    memberPlaying_.erase(session.sessionId);
    resetConnection(session.connectionId);
    if (wasBound) {
        if (IRoomRoleHandler* handler = roleHandler(session.role)) {
            handler->onClosed(session, reason);
            // 是否复位镜像由角色实现声明：主播离房即镜像失效，分播关闭不影响。
            if (handler->resetsRoomMirrorOnClose()) {
                resetMirrorForDeparture();
            }
        }
    }
    // 切房释放只解绑该会话：房间保留，镜像/轮次/在途通知不继承也不清零。
    // 房间转空：统一走一次全量初始化，播放列表指针/镜像/全部计时器/屏障/成员清零，
    // 下一个进入者从干净状态开始；与主播离开解散共用本入口，不重复执行。
    if (hadMembers && wasBound && boundSessions_.empty()) {
        hostBound_ = false;
        followJoinWindowArmed_ = false;
        followJoinWindowDeadlineMonoUs_ = 0;
        followLoadDeadlines_.clear();
        followHostLoadDeadlineUs_ = 0;
        followHostPrepareSentUs_ = 0;
        followHostReadyUs_ = 0;
        followAwaitingLoad_.clear();
        currentFollowPrepare_.reset();
        hostStateCopy_ = HostStateCopy{};
        followPlayingAckArmed_ = false;
        followPlayingAckPlaybackId_ = 0;
        followHostPlayingAckAtUs_ = 0;
        followPlayingExpected_.clear();
        followPlayingAcked_.clear();
        if (runtime_ != nullptr) {
            runtime_->memberSlots.clear();
            if (runtime_->actor != nullptr) {
                (void)runtime_->actor->resetRoom();
            }
        }
    }
    return true;
}

void ServerRoomManager::armFollowLoadDeadline(protocol::Role role,
                                              protocol::Guid sessionId,
                                              protocol::MonoUs nowMonoUs)
{
    if (!followMode_ || followLoadAckTimeoutUs_ == 0) {
        return;
    }
    if (role == protocol::Role::Host) {
        followHostLoadDeadlineUs_ = nowMonoUs + followLoadAckTimeoutUs_;
    } else {
        followLoadDeadlines_[sessionId] = nowMonoUs + followLoadAckTimeoutUs_;
    }
}

void ServerRoomManager::noteFollowPrepareSent(protocol::MonoUs nowMonoUs)
{
    if (!followMode_) {
        return;
    }
    followHostPrepareSentUs_ = nowMonoUs;
    followHostReadyUs_ = 0;
    // 为随后 Ready 的 loadPending 判定提供窗口；Host 分支忽略 sessionId。
    armFollowLoadDeadline(protocol::Role::Host, protocol::kNullGuid, nowMonoUs);
}

void ServerRoomManager::armFollowLoadDeadlines(protocol::MonoUs nowMonoUs)
{
    for (const auto& entry : boundSessions_) {
        armFollowLoadDeadline(entry.second.role, entry.second.sessionId, nowMonoUs);
    }
}

void ServerRoomManager::noteFollowAwaitingLoad(protocol::Guid sessionId)
{
    if (!followMode_ || followLoadAckTimeoutUs_ == 0) {
        return;
    }
    followAwaitingLoad_.insert(sessionId);
}

void ServerRoomManager::armFollowLoadForAwaiting(protocol::MonoUs nowMonoUs)
{
    if (!followMode_ || followLoadAckTimeoutUs_ == 0) {
        followAwaitingLoad_.clear();
        return;
    }
    for (const protocol::Guid sessionId : followAwaitingLoad_) {
        followLoadDeadlines_[sessionId] = nowMonoUs + followLoadAckTimeoutUs_;
    }
    followAwaitingLoad_.clear();
}

void ServerRoomManager::noteFollowLoaded(protocol::Role role, protocol::Guid sessionId)
{
    if (!followMode_) {
        return;
    }
    if (role == protocol::Role::Host) {
        followHostReadyUs_ = transport::steadyNowMonoUs();
        followHostLoadDeadlineUs_ = 0;
        // 动态轮间证据：加载耗时与最终间隔（load + 1s）。
        if (followHostPrepareSentUs_ != 0 &&
            followHostReadyUs_ >= followHostPrepareSentUs_) {
            const protocol::MonoUs loadUs = followHostReadyUs_ - followHostPrepareSentUs_;
            diagnose("inter-round-load room=" + std::to_string(roomId_) +
                     " loadUs=" + std::to_string(loadUs) +
                     " intervalUs=" + std::to_string(loadUs + kDynamicInterRoundBufferUs));
        }
    } else {
        followLoadDeadlines_.erase(sessionId);
    }
}

protocol::MonoUs ServerRoomManager::followDynamicStartDeadlineUs() const noexcept
{
    if (!followMode_) {
        return 0;
    }
    // 未下发 Prepare 或尚未 Ready：无测量，由调用方回退固定配置。
    if (followHostPrepareSentUs_ == 0 || followHostReadyUs_ < followHostPrepareSentUs_) {
        return 0;
    }
    return followHostReadyUs_ + kDynamicInterRoundBufferUs;
}

bool ServerRoomManager::followHostLoadPending(protocol::MonoUs nowMonoUs) const noexcept
{
    return followMode_ && followHostLoadDeadlineUs_ != 0 &&
           nowMonoUs < followHostLoadDeadlineUs_;
}

void ServerRoomManager::noteHostMessage(const protocol::Message& message,
                                        protocol::MonoUs nowMonoUs)
{
    HostStateCopy& copy = hostStateCopy_;
    if (const auto* snapshot = std::get_if<protocol::HostPlaybackSnapshot>(&message)) {
        copy.valid = true;
        copy.playbackId = snapshot->playbackId;
        copy.controlRev = snapshot->controlRev;
        copy.playing = snapshot->playing;
        copy.positionUs = snapshot->positionUs;
        copy.volume = snapshot->volume;
        copy.muted = snapshot->muted;
        copy.loopMode = snapshot->playlistLoop;
        copy.autoPlay = snapshot->autoPlay;
        if (runtime_ != nullptr) {
            const bool autoPlayChanged = runtime_->autoPlay != snapshot->autoPlay;
            runtime_->autoPlay = snapshot->autoPlay;
            // 轮间固定值统一由配置项约定（默认 10s）；自动播放同样使用该值。
            if (autoPlayChanged && runtime_->actor != nullptr) {
                runtime_->actor->setInterRoundWindowUs(interRoundWindowUs_);
            }
        }
        copy.playbackMode = snapshot->playbackMode;
        copy.playbackState = snapshot->playbackState;
        copy.speedPermille = snapshot->speedPermille;
        copy.playlistIndex = snapshot->playlistIndex;
        copy.frameSeq = snapshot->frameSeq;
        copy.lastFramePtsUs = snapshot->lastFramePtsUs;
        copy.sampledServerMonoUs = nowMonoUs;
        copy.phase = snapshot->playing ? protocol::Phase::Playing
                                       : (copy.phase == protocol::Phase::Playing
                                              ? protocol::Phase::Paused
                                              : copy.phase);
        return;
    }
    if (const auto* timecode = std::get_if<protocol::Timecode>(&message)) {
        copy.valid = true;
        copy.playbackId = timecode->playbackId;
        copy.playing = timecode->playing;
        copy.positionUs = timecode->positionUs;
        copy.lastFramePtsUs = timecode->lastFramePtsUs;
        copy.frameSeq = timecode->presentedFrames;
        copy.sampledServerMonoUs = timecode->serverMonoUs;
        copy.phase = timecode->playing ? protocol::Phase::Playing
                                       : (copy.phase == protocol::Phase::Playing
                                              ? protocol::Phase::Paused
                                              : copy.phase);
        return;
    }
    if (const auto* control = std::get_if<protocol::ControlEvent>(&message)) {
        copy.valid = true;
        copy.playbackId = control->playbackId;
        copy.controlRev = control->controlRev;
        copy.sampledServerMonoUs = nowMonoUs;
        switch (control->command) {
        case protocol::CommandType::Play:
            copy.phase = protocol::Phase::Playing;
            copy.playing = true;
            break;
        case protocol::CommandType::Pause:
            copy.phase = protocol::Phase::Paused;
            copy.playing = false;
            break;
        case protocol::CommandType::Stop:
            copy.phase = protocol::Phase::Stopping;
            copy.playing = false;
            break;
        case protocol::CommandType::Mute:
            copy.muted = control->value != 0;
            break;
        case protocol::CommandType::Volume:
            copy.volume = static_cast<std::uint8_t>(control->value);
            break;
        case protocol::CommandType::PlaylistLoop:
            copy.loopMode = static_cast<std::uint8_t>(control->value);
            break;
        default:
            break;
        }
        return;
    }
    if (const auto* command = std::get_if<protocol::HostCommand>(&message)) {
        copy.valid = true;
        copy.playbackId = command->playbackId;
        copy.sampledServerMonoUs = nowMonoUs;
        switch (command->command) {
        case protocol::CommandType::Play:
            copy.phase = protocol::Phase::Playing;
            copy.playing = true;
            break;
        case protocol::CommandType::Pause:
            copy.phase = protocol::Phase::Paused;
            copy.playing = false;
            break;
        case protocol::CommandType::Stop:
            copy.phase = protocol::Phase::Stopping;
            copy.playing = false;
            break;
        case protocol::CommandType::Mute:
            copy.muted = command->value != 0;
            break;
        case protocol::CommandType::Volume:
            copy.volume = static_cast<std::uint8_t>(command->value);
            break;
        case protocol::CommandType::PlaylistLoop:
            copy.loopMode = static_cast<std::uint8_t>(command->value);
            break;
        default:
            break;
        }
        return;
    }
    if (const auto* finished = std::get_if<protocol::PlaybackFinished>(&message)) {
        copy.valid = true;
        copy.playing = false;
        copy.phase = protocol::Phase::Stopping;
        copy.playbackId = finished->playbackId;
        copy.positionUs = finished->finishPositionUs;
        copy.sampledServerMonoUs = nowMonoUs;
        return;
    }
}

bool ServerRoomManager::hasFollowLoadPending(protocol::Role role,
                                             protocol::Guid sessionId) const
{
    if (!followMode_) {
        return false;
    }
    return role == protocol::Role::Host ? followHostLoadDeadlineUs_ != 0
                                        : followLoadDeadlines_.count(sessionId) != 0;
}

void ServerRoomManager::closeFollowJoinWindow() noexcept
{
    followJoinWindowArmed_ = false;
    followJoinWindowDeadlineMonoUs_ = 0;
}

bool ServerRoomManager::finalizeFollowStartGate(protocol::MonoUs nowMonoUs)
{
    if (!followMode_ || runtime_ == nullptr || runtime_->actor == nullptr) {
        return false;
    }
    const RoomState& state = runtime_->actor->state();
    if (state.phase != protocol::Phase::Preparing) {
        return state.hostReady;
    }

    // 主播未回执：房内除名主播并解散，随后不存在起播。
    if (!state.hostReady) {
        SessionRef host;
        bool hasHost = false;
        for (const auto& entry : boundSessions_) {
            if (entry.second.role == protocol::Role::Host) {
                host = entry.second;
                hasHost = true;
                break;
            }
        }
        if (hasHost) {
            enqueueKick(host, nowMonoUs);
        }
        closeFollowJoinWindow();
        processKickQueue();
        return false;
    }

    // 首窗只关闭进房通道；未 Ready 分播仍由会话层 +3s/+6s 重问、+9s 裁定。
    // 此处提前摘除会绕过加载重问，并让 Ready 屏障在同一拍被人为满足。
    closeFollowJoinWindow();
    processKickQueue();
    return runtime_->actor->state().hostReady;
}

void ServerRoomManager::setCurrentFollowPrepare(const protocol::Prepare& prepare)
{
    if (!followMode_) {
        return;
    }
    currentFollowPrepare_ = prepare;
}

void ServerRoomManager::onSessionBound(const SessionRef& session)
{
    if (!followMode_ || followLoadAckTimeoutUs_ == 0 || session.connectionId == 0) {
        return;
    }
    const protocol::MonoUs now = transport::steadyNowMonoUs();
    // R-33/R-36：轮间新人绑定后必须等下一项素材，不能拿当前（旧）素材。
    // 正常轮间通道只在主播播完回执并原子生成下一项后打开；此分支是防御性收紧。
    if (runtime_ != nullptr && runtime_->actor != nullptr) {
        if (runtime_->actor->state().phase == protocol::Phase::Stopping &&
            runtime_->actor->isGapNewcomer(session.sessionId)) {
            noteFollowAwaitingLoad(session.sessionId);
            return;
        }
    }
    // 本房原成员（首次/重连/切房）重新下发当前素材并重新计时。
    if (currentFollowPrepare_.has_value() && sessionSender_) {
        // 素材准备统一由管家编排：下发当前素材并开始同一套回执超时。
        (void)sessionSender_(roomId_, session.role, session.sessionId, *currentFollowPrepare_);
        armFollowLoadDeadline(session.role, session.sessionId, now);
        diagnose("follow-load room=" + std::to_string(roomId_) +
                 " role=" + std::to_string(static_cast<int>(session.role)) +
                 " sid=" + protocol::guidToHex(session.sessionId) +
                 " playbackId=" + std::to_string(currentFollowPrepare_->playbackId) +
                 " timeoutUs=" + std::to_string(followLoadAckTimeoutUs_));
    } else if (session.role == protocol::Role::Replica) {
        // 当前素材尚未生成：等自动首项/下一轮 Prepare 广播时再武装同一套超时。
        noteFollowAwaitingLoad(session.sessionId);
    }
}

void ServerRoomManager::armFollowPlayingAck(protocol::PlaybackId playbackId,
                                            const std::vector<protocol::Guid>& expectedReplicas,
                                            protocol::MonoUs nowMonoUs)
{
    (void)nowMonoUs;
    if (!followMode_ || followPlayingAckTimeoutUs_ == 0) {
        return;
    }
    followPlayingAckArmed_ = true;
    followPlayingAckPlaybackId_ = playbackId;
    followHostPlayingAckAtUs_ = 0;
    followPlayingAcked_.clear();
    followPlayingExpected_.clear();
    // 只把分播纳入超时集合；主播只提供基准，不参与播放回执踢出。
    followPlayingExpected_.insert(expectedReplicas.begin(), expectedReplicas.end());
}

std::vector<SessionRef> ServerRoomManager::boundSessionRefs() const
{
    std::vector<SessionRef> sessions;
    sessions.reserve(boundSessions_.size());
    for (const auto& entry : boundSessions_) {
        sessions.push_back(entry.second);
    }
    return sessions;
}

std::vector<SessionRef> ServerRoomManager::beginTeardownDeferred(protocol::MonoUs nowMonoUs,
                                                           bool* started)
{
    if (started != nullptr) {
        *started = false;
    }
    // 已完成/已超时：没有可再通知或解绑的会话。
    if (teardownState_ == RoomTeardownState::Complete ||
        teardownState_ == RoomTeardownState::TimedOut) {
        return {};
    }
    if (teardownState_ == RoomTeardownState::Idle) {
        teardownState_ = RoomTeardownState::Draining;
        // 默认 2s 收尾窗口；超时不强行销毁，交由 Catalog 保留原状。
        constexpr protocol::MonoUs kTeardownTimeoutUs = 2'000'000;
        teardownDeadlineUs_ = nowMonoUs + kTeardownTimeoutUs;
        if (started != nullptr) {
            *started = true;
        }
    }
    // 踢人由本层队列直接执行；不再按开关在旧通知与本层队列之间二选一。
    for (const auto& entry : boundSessions_) {
        enqueueKick(entry.second, nowMonoUs);
    }
    return {};
}

void ServerRoomManager::beginTeardown(protocol::MonoUs nowMonoUs)
{
    // 旧接口保留：由调用线程同步发踢人通知（仅限事件线程；工作线程请用 deferred）。
    bool started = false;
    const std::vector<SessionRef> sessions = beginTeardownDeferred(nowMonoUs, &started);
    if (!started || hostContext_ == nullptr) {
        return;
    }
    for (const SessionRef& session : sessions) {
        hostContext_->requestTeardown(session, TeardownReason::Kicked);
    }
}

void ServerRoomManager::pollTeardown(protocol::MonoUs nowMonoUs)
{
    if (teardownState_ != RoomTeardownState::Draining) {
        return;
    }
    if (boundSessions_.empty()) {
        clearRoomData();
        teardownState_ = RoomTeardownState::Complete;
        return;
    }
    if (nowMonoUs >= teardownDeadlineUs_) {
        // 逾时：由本层对残余成员发起踢人（仍只摘本房绑定），再标记超时。
        for (const auto& entry : boundSessions_) {
            enqueueKick(entry.second, nowMonoUs);
        }
        // 未收干净：不强制销毁，标记超时由上层决定后续处置。
        teardownState_ = RoomTeardownState::TimedOut;
    }
}

void ServerRoomManager::clearRoomData()
{
    // 镜像引擎持有运行时引用：必须先销毁引擎再释放运行时，避免留下悬空引用。
    mirrorEngine_.reset();
    // 已收尾房间不再保留任何成员、连接解码状态与会话去重记录。
    boundSessions_.clear();
    connections_.clear();
    finalizedGeneration_.clear();
    sessionEndedQueue_.clear();
    sessionEndedDropped_ = 0;
    {
        std::lock_guard<std::mutex> lock(kickMutex_);
        kickRequests_.clear();
        kickOutcomes_.clear();
        kickDropped_ = 0;
    }
    locallyRetired_.clear();
    interRoomReceived_ = 0;
    teardownDeadlineUs_ = 0;
    runtime_.reset();
}

void ServerRoomManager::onTick(protocol::MonoUs nowMonoUs)
{
    // 先执行本层踢人队列：只摘本房成员、清本地状态，不外发。
    processKickQueue();
    // 再按序消费“会话已结束”异常队列：释放本房绑定、复位镜像，
    // 然后推进角色节拍与收尾，保证下发看到的成员状态是本拍已处理的。
    processSessionEndedQueue();
    for (auto& entry : roleHandlers_) {
        entry.second->onTick(nowMonoUs);
    }
    // v5.6/E2E：房间状态机的轮间/停止/暂停超时必须由本层推进。
    // 旧栈在 RoomPlaybackService::onTick 调用 pollTimeouts；新栈此前遗漏，
    // 导致 EOS 之后停在 Stopping，下一首 Prepare 被拒。
    if (runtime_ != nullptr && runtime_->actor != nullptr) {
        const std::vector<protocol::Guid> missingStop =
            runtime_->actor->stopBarrierMissingSessions();
        const RoomStatus status = runtime_->actor->pollTimeouts(nowMonoUs);
        if (!status.ok() && status.code == RoomError::StopAborted && !missingStop.empty()) {
            // 停止屏障超时：未回 Stopped 的分播与旧栈同口径请出房间。
            for (const protocol::Guid sessionId : missingStop) {
                SessionRef ref;
                if (sessionRef(protocol::Role::Replica, sessionId, &ref)) {
                    enqueueKick(ref, nowMonoUs);
                }
            }
        }
    }
    if (followMode_) {
        // R-24/D1：加载重问的次数与截止点由会话层统一计数裁定，管家不自己数；
        // 这里只保留“是否在等回执”的登记，供 Ready/Stopped 清除。
        // 开播后播放回执：以主播首条 playing 时间码起算，超时未回的分播请出房间。
        // 主播未回执时 followHostPlayingAckAtUs_ 为 0，不启动计时；主播存活由心跳兜底。
        if (followPlayingAckArmed_ && followHostPlayingAckAtUs_ != 0 &&
            nowMonoUs >= followHostPlayingAckAtUs_ + followPlayingAckTimeoutUs_) {
            for (const protocol::Guid sessionId : followPlayingExpected_) {
                if (followPlayingAcked_.count(sessionId) != 0) {
                    continue;
                }
                SessionRef ref;
                if (sessionRef(protocol::Role::Replica, sessionId, &ref)) {
                    enqueueKick(ref, nowMonoUs);
                }
            }
            followPlayingAckArmed_ = false;
        }
    }
    // tick 驱动本房收尾推进：超时判定与清零完成不依赖外部再来一次 poll。
    if (teardownState_ == RoomTeardownState::Draining) {
        pollTeardown(nowMonoUs);
    }
}

void ServerRoomManager::driveMirrorTick(protocol::MonoUs nowMonoUs)
{
    // 只驱动已接管镜像的房间；未接管时返回，让编排层旧路径继续承接。
    if (!mirrorEnabled_ || mirrorEngine_ == nullptr) {
        return;
    }
    (void)mirrorEngine_->broadcast(roomId_, nowMonoUs, false);
}

void ServerRoomManager::pullMirrorTick(protocol::MonoUs nowMonoUs,
                                 const session::IRoomLivenessQuery& liveness)
{
    if (!mirrorEnabled_ || mirrorEngine_ == nullptr || runtime_ == nullptr) {
        return;
    }
    const RoomState& state = runtime_->actor->state();
    if (state.phase != Phase::Playing && state.phase != Phase::Paused) {
        return;
    }
    // 事件优先：主播已离线时不再下发旧位置，避免与推送收尾打架；查询只用于对时/在线判定。
    session::SessionLiveness host;
    if (liveness.querySession(roomId_, protocol::Role::Host, protocol::kNullGuid, host) &&
        !host.online) {
        return;
    }
    (void)mirrorEngine_->broadcast(roomId_, nowMonoUs, false);
}

void ServerRoomManager::applySessionEvent(const session::RoomSessionEvent& event)
{
    if (event.roomId != roomId_) {
        return;
    }
    const auto key = std::make_pair(event.role, event.sessionId);
    const auto done = finalizedGeneration_.find(key);
    if (done != finalizedGeneration_.end()) {
        // 同代际重复事件（断线后又超时）：只收尾一次。
        if (event.generation != 0 && done->second == event.generation) {
            return;
        }
        // 旧代际事件（该会话已重建）：不能误伤新绑定。
        if (event.generation != 0 && event.generation < done->second) {
            return;
        }
    }
    // 成员收口：事件到达即释放本房绑定；代际不符的旧事件直接丢弃，不误伤新绑定。
    SessionRef bound;
    if (findBoundSession(event.role, event.sessionId, &bound)) {
        if (event.generation != 0 && bound.generation != 0 &&
            event.generation != bound.generation) {
            return;
        }
        const TeardownReason reason =
            event.reason == session::RoomSessionEventReason::HeartbeatTimeout
                ? TeardownReason::HeartbeatTimeout
                : TeardownReason::NormalClose;
        (void)releaseSession(bound, reason);
    } else if (IRoomRoleHandler* handler = roleHandler(event.role)) {
        // 未跟踪到绑定也要按角色声明复位镜像，避免事件路径漏掉主播离房。
        if (handler->resetsRoomMirrorOnClose()) {
            resetMirrorForDeparture();
        }
    }
    finalizedGeneration_[key] = event.generation;
    // 交接台账登记释放：后续查询/推送都以事件为先。
    if (handoffLedger_ != nullptr) {
        (void)handoffLedger_->onRelease(roomId_, event.role, event.sessionId, event.atMonoUs);
    }
}

void ServerRoomManager::onRoomSessionEnded(const RoomSessionEnded& event)
{
    if (event.roomId != roomId_) {
        return;
    }
    // 推送回调只入队：不在回调里改房内状态，顺序由 onTick 统一消费。
    if (sessionEndedQueue_.size() >= kSessionEndedQueueCapacity) {
        sessionEndedQueue_.pop_front();
        ++sessionEndedDropped_;
    }
    sessionEndedQueue_.push_back(event);
}

void ServerRoomManager::processSessionEndedQueue()
{
    // 按到达顺序逐条处理：先释放本房绑定，再按角色声明复位镜像。
    // 处理过程中新来的事件继续排队，不会打乱当前顺序。
    while (!sessionEndedQueue_.empty()) {
        const RoomSessionEnded event = sessionEndedQueue_.front();
        sessionEndedQueue_.pop_front();
        applySessionEnded(event);
    }
}

void ServerRoomManager::applySessionEnded(const RoomSessionEnded& event)
{
    // 只看身份代际，不看断开原因：心跳/超时语义属于会话层。
    const auto key = std::make_pair(event.role, event.sessionId);
    const auto done = finalizedGeneration_.find(key);
    if (done != finalizedGeneration_.end() && event.generation != 0) {
        if (done->second == event.generation) {
            return;
        }
        if (event.generation < done->second) {
            return;
        }
    }
    SessionRef bound;
    if (findBoundSession(event.role, event.sessionId, &bound)) {
        if (event.generation != 0 && bound.generation != 0 &&
            event.generation != bound.generation) {
            return;
        }
        // 会话已结束：释放本房绑定；镜像是否复位由角色实现声明。
        (void)releaseSession(bound, TeardownReason::NormalClose);
    } else if (IRoomRoleHandler* handler = roleHandler(event.role)) {
        if (handler->resetsRoomMirrorOnClose()) {
            resetMirrorForDeparture();
        }
    }
    finalizedGeneration_[key] = event.generation;
    if (handoffLedger_ != nullptr) {
        (void)handoffLedger_->onRelease(roomId_, event.role, event.sessionId, event.atMonoUs);
    }
}

void ServerRoomManager::dropConnection(std::uint64_t connectionId)
{
    connections_.erase(connectionId);
}

bool ServerRoomManager::send(const SessionRef& target, const protocol::Message& message)
{
    (void)target;
    (void)message;
    ++observed_.blockedActions;
    logEvent("blocked_send", "observe mode does not send");
    return false;
}

std::size_t ServerRoomManager::broadcast(const protocol::Message& message, bool includeHost)
{
    (void)message;
    (void)includeHost;
    ++observed_.blockedActions;
    logEvent("blocked_broadcast", "observe mode does not broadcast");
    return 0;
}

void ServerRoomManager::requestTeardown(const SessionRef& target, TeardownReason reason)
{
    (void)target;
    (void)reason;
    ++observed_.blockedActions;
    logEvent("blocked_teardown", "observe mode does not tear down");
}

void ServerRoomManager::recordComparison(ComparisonOutcome outcome, const RoomMismatch& mismatch)
{
    switch (outcome) {
    case ComparisonOutcome::Agree:
        ++observed_.compareAgree;
        return;
    case ComparisonOutcome::Undecided:
        ++observed_.compareUndecided;
        return;
    case ComparisonOutcome::Mismatch:
        ++observed_.compareMismatch;
        observed_.lastMismatch = std::string(expectedActionName(lastExpectation_.action))
            + " expected=" + mismatch.expected + " actual=" + mismatch.actual;
        return;
    }
}

void ServerRoomManager::logEvent(const char* event, const std::string& detail)
{
    lastEvent_.assign(event != nullptr ? event : "event");
    if (!detail.empty()) {
        lastEvent_.append(": ");
        lastEvent_.append(detail);
    }
}

bool ServerRoomManager::executeHostMessage(const SessionRef& session,
                                     const protocol::Message& message)
{
    IRoomRoleHandler* host = roleHandler(protocol::Role::Host);
    if (host == nullptr || !host->takeoverActive()) {
        return false;
    }
    if (session.roomId != roomId_) {
        return false;
    }
    // v5.5 四段链路：优先经中间层中继回到连接层；未注入时保持旧直连。
    if (uplinkRelay_ != nullptr) {
        return uplinkRelay_->relayExecute(roomId_, session, message);
    }
    if (hostContext_ != nullptr) {
        return hostContext_->executeHostMessage(session, message);
    }
    // 新栈：没有旧上下文可转交时，入站消息落到本房 RoomActor。
    if (runtime_ == nullptr || runtime_->actor == nullptr) {
        return false;
    }
    return dispatchToRoomMachine(session, message);
}

bool ServerRoomManager::executeReplicaMessage(const SessionRef& session,
                                        const protocol::Message& message)
{
    IRoomRoleHandler* replica = roleHandler(protocol::Role::Replica);
    if (replica == nullptr || !replica->takeoverActive()) {
        return false;
    }
    if (session.roomId != roomId_) {
        return false;
    }
    // v5.5 四段链路：优先经中间层中继回到连接层；未注入时保持旧直连。
    if (uplinkRelay_ != nullptr) {
        return uplinkRelay_->relayExecute(roomId_, session, message);
    }
    if (hostContext_ != nullptr) {
        return hostContext_->executeReplicaMessage(session, message);
    }
    if (runtime_ == nullptr || runtime_->actor == nullptr) {
        return false;
    }
    return dispatchToRoomMachine(session, message);
}

bool ServerRoomManager::dispatchToRoomMachine(const SessionRef& session,
                                               const protocol::Message& message)
{
    if (runtime_ == nullptr || runtime_->actor == nullptr) {
        return false;
    }
    RoomActor& actor = *runtime_->actor;
    const std::string prefix = "inbound room=" + std::to_string(roomId_) +
        " role=" + std::to_string(static_cast<int>(session.role)) +
        " sid=" + protocol::guidToHex(session.sessionId) +
        " type=" + messageTypeLabel(roomMessageTypeOf(message));

    if (const auto* ready = std::get_if<protocol::Ready>(&message)) {
        // 任何进入的端都按当前素材回执；非 Preparing 阶段 RoomActor 可能拒绝，
        // 但加载回执本身仍成立，先解除该成员的加载超时。
        const bool loadPending =
            hasFollowLoadPending(ready->auth.role, ready->auth.sessionId);
        const RoomStatus status = actor.ready(*ready);
        if (loadPending) {
            noteFollowLoaded(ready->auth.role, ready->auth.sessionId);
        }
        diagnose(prefix + " result=" + std::to_string(static_cast<int>(status.code)) +
                 (status.ok() ? "" : " detail=" + status.detail));
        return status.ok();
    }
    if (const auto* stopped = std::get_if<protocol::Stopped>(&message)) {
        const RoomStatus status =
            actor.stopped(*stopped, session.role, transport::steadyNowMonoUs());
        diagnose(prefix + " result=" + std::to_string(static_cast<int>(status.code)));
        return status.ok();
    }
    if (const auto* command = std::get_if<protocol::HostCommand>(&message)) {
        const HostCommandOutcome outcome =
            actor.hostCommand(*command, transport::steadyNowMonoUs());
        if (sessionSender_) {
            protocol::HostCommandResult result;
            result.operationId = command->operationId;
            result.hostSeq = command->hostSeq;
            result.result = outcome.result;
            result.controlRev = outcome.controlRev;
            result.epoch = outcome.epoch;
            result.playbackId = outcome.playbackId;
            (void)sessionSender_(session.roomId, protocol::Role::Host, session.sessionId,
                                 result);
        }
        // 上一个/下一个状态机只提交命令；游标推进与新 Prepare 由编排层完成。
        if (outcome.error == RoomError::Ok && adjacentCommandSink_ != nullptr &&
            (command->command == protocol::CommandType::Previous ||
             command->command == protocol::CommandType::Next)) {
            adjacentCommandSink_(roomId_, command->command);
        }
        diagnose(prefix + " result=" + std::to_string(static_cast<int>(outcome.error)) +
                 " commit=" + std::to_string(static_cast<int>(outcome.result)));
        return outcome.error == RoomError::Ok;
    }
    if (const auto* timecode = std::get_if<protocol::Timecode>(&message)) {
        // R-50：按成员记录最近在播状态，供目录层做全服换素材判据。
        memberPlaying_[session.sessionId] = timecode->playing;
        // Follow 开播后播放回执：主播首条 playing 时间码为基准，分播按同轮时间码回执。
        if (followMode_ && followPlayingAckArmed_ &&
            timecode->playbackId == followPlayingAckPlaybackId_ && timecode->playing) {
            if (session.role == protocol::Role::Host) {
                if (followHostPlayingAckAtUs_ == 0) {
                    followHostPlayingAckAtUs_ = transport::steadyNowMonoUs();
                }
            } else {
                followPlayingAcked_.insert(session.sessionId);
            }
        }
        // 主播时间码必须中继给分播：分播靠它做 50ms 级纠偏。
        // 同时喂给服务端镜像：镜像跨轮必须跟随主播真实位置/帧身份，否则会从首轮
        // 锚点一路外推出几十秒的假位置，分播纠偏会被拉到片尾。
        if (session.role == protocol::Role::Host) {
            if (mirrorEngine_ != nullptr) {
                (void)mirrorEngine_->applyTimecode(roomId_, *timecode,
                                                   transport::steadyNowMonoUs());
            }
            if (timecodeSink_ != nullptr) {
                timecodeSink_(roomId_, *timecode);
            }
        }
        return true;
    }
    if (const auto* snapshot = std::get_if<protocol::HostPlaybackSnapshot>(&message)) {
        memberPlaying_[session.sessionId] = snapshot->playing;
        const RoomStatus status = actor.hostSnapshot(*snapshot);
        if (status.ok() && mirrorEngine_ != nullptr) {
            (void)mirrorEngine_->applySnapshot(roomId_, *snapshot,
                                               transport::steadyNowMonoUs());
        }
        diagnose(prefix + " result=" + std::to_string(static_cast<int>(status.code)));
        return status.ok();
    }
    if (const auto* finished = std::get_if<protocol::PlaybackFinished>(&message)) {
        diagnose(prefix + " forwarded=finished");
        if (playbackFinishedSink_) {
            playbackFinishedSink_(roomId_, *finished);
        }
        return true;
    }
    if (const auto* ack = std::get_if<protocol::HostAck>(&message)) {
        if (session.role != protocol::Role::Host) {
            diagnose(prefix + " host-ack rejected=role");
            return false;
        }
        if (hostAckSink_) {
            hostAckSink_(roomId_, *ack);
        }
        return true;
    }
    // 其余（ResyncRequest、Timecode 等）保持原样：接收但不改状态。
    // Timecode 每 500ms 一条，不写决策日志，避免淹没编排记录。
    if (roomMessageTypeOf(message) != protocol::MessageType::Timecode) {
        diagnose(prefix + " result=ignored");
    }
    return true;
}

void ServerRoomManager::diagnose(const std::string& line) const
{
    if (diagnosticSink_) {
        diagnosticSink_(line);
    }
}


bool ServerRoomManager::deliverToRoom(const protocol::Message& message)
{
    // 下行：管家处理后经中继下发给本房播放者；未注入中继时沿用旧广播上下文。
    if (uplinkRelay_ != nullptr) {
        return uplinkRelay_->relayBroadcast(roomId_, message, false) > 0;
    }
    if (hostContext_ == nullptr) {
        return false;
    }
    return hostContext_->broadcast(message, false) > 0;
}

RoomInterRoomResult ServerRoomManager::sendToRoom(protocol::RoomId targetRoomId,
                                            protocol::Role sourceRole,
                                            protocol::Guid sourceSessionId,
                                            const protocol::Message& payload)
{
    if (interRoomChannel_ == nullptr) {
        // 未接入跨房通道时明确失败，不静默丢弃。
        return RoomInterRoomResult::Rejected;
    }
    if (targetRoomId == 0) {
        return RoomInterRoomResult::TargetNotFound;
    }
    RoomInterRoomMessage message;
    message.sourceRoomId = roomId_;
    message.sourceRole = sourceRole;
    message.sourceSessionId = sourceSessionId;
    message.targetRoomId = targetRoomId;
    message.payload = payload;
    message.sentAtMonoUs = transport::steadyNowMonoUs();
    return interRoomChannel_->sendToRoom(message);
}

RoomInterRoomResult ServerRoomManager::sendToRoom(protocol::RoomId targetRoomId,
                                            const protocol::Message& payload)
{
    return sendToRoom(targetRoomId, protocol::Role::Host, protocol::kNullGuid, payload);
}

RoomInterRoomResult ServerRoomManager::onInterRoomMessage(const RoomInterRoomMessage& message)
{
    if (message.targetRoomId != roomId_) {
        // 转发错房：拒绝，不猜测归属。
        return RoomInterRoomResult::Rejected;
    }
    if (teardownState_ != RoomTeardownState::Idle) {
        // 收尾中不再接收跨房消息。
        return RoomInterRoomResult::TargetNotOwned;
    }
    // 预留：跨房业务尚未接入，这里只做入口接收与计数；房内后续处理仍归属本管家。
    ++interRoomReceived_;
    return RoomInterRoomResult::Delivered;
}

void ServerRoomManager::setMode(RoomManagerMode mode) noexcept
{
    mode_ = mode;
    // P3a 兼容：旧的总开关只表达主播侧接管，分播侧由 setTakeover(Replica, ...) 独立控制。
    setTakeover(protocol::Role::Host, mode == RoomManagerMode::Takeover);
}

void ServerRoomManager::setTakeover(protocol::Role role, bool active) noexcept
{
    if (IRoomRoleHandler* handler = roleHandler(role)) {
        handler->setTakeover(active);
    }
}

void ServerRoomManager::setRuntimeContext(storage::IRoomStateStore* store,
                                    IRoomRuntimeHost* host,
                                    std::size_t dedupCapacity) noexcept
{
    runtimeStore_ = store;
    runtimeHost_ = host;
    runtimeDedupCapacity_ = dedupCapacity == 0 ? 1 : dedupCapacity;
}

bool ServerRoomManager::hasRuntimeContext() const noexcept
{
    return runtimeStore_ != nullptr && runtimeHost_ != nullptr;
}

RoomRuntime* ServerRoomManager::ensureRuntime(protocol::RoomId roomId, bool* created)
{
    if (created != nullptr) {
        *created = false;
    }
    if (roomId != roomId_ || !hasRuntimeContext()) {
        return nullptr;
    }
    if (!runtime_) {
        runtime_ = std::make_unique<RoomRuntime>(
            roomId_, *runtimeStore_, *runtimeHost_, runtimeDedupCapacity_);
        // 镜像写入者随运行时一起创建：同一房间只有这一个实例。
        mirrorEngine_ = std::make_unique<RoomMirrorEngine>(*runtime_);
        mirrorEngine_->setPublisher(mirrorPublisher_);
        // v5.9：房态恢复只继承 epoch/controlRev；上一进程的活会话绑定与轮次
        // 一律清零，否则重启后旧成员会占满名额、旧轮次会阻塞新起播。
        boundSessions_.clear();
        hostBound_ = false;
        followJoinWindowArmed_ = false;
        followJoinWindowDeadlineMonoUs_ = 0;
        followLoadDeadlines_.clear();
        followHostLoadDeadlineUs_ = 0;
        followHostPrepareSentUs_ = 0;
        followHostReadyUs_ = 0;
        followAwaitingLoad_.clear();
        currentFollowPrepare_.reset();
        hostStateCopy_ = HostStateCopy{};
        if (runtime_->memberSlots.size() != 0) {
            runtime_->memberSlots.clear();
        }
        // RoomRuntime 构造时已完成 load + becomeLeader；这里只清理内存态，
        // 轮次复位由 catalog 在 leader 建立后执行，避免在 leader 就绪前写存储。
        if (created != nullptr) {
            *created = true;
        }
    }
    return runtime_.get();
}

const RoomState* ServerRoomManager::committedState() const noexcept
{
    return runtime_ == nullptr ? nullptr : &runtime_->actor->state();
}

IRoomMirrorWriter* ServerRoomManager::mirrorWriter(protocol::RoomId roomId)
{
    if (!mirrorEnabled_ || roomId != roomId_ || mirrorEngine_ == nullptr) {
        return nullptr;
    }
    return mirrorEngine_.get();
}

void ServerRoomManager::setMirrorPublisher(IRoomMirrorPublisher* publisher)
{
    mirrorPublisher_ = publisher;
    if (mirrorEngine_ != nullptr) {
        mirrorEngine_->setPublisher(publisher);
    }
}

bool ServerRoomManager::routeValidated(const SessionRef& session,
                                 const protocol::Message& message)
{
    if (!session.authenticated) {
        return false;
    }
    // 新栈消息不再走 deliver()，主播状态副本需在此刷新，否则自动播放判定永远为假。
    if (session.role == protocol::Role::Host &&
        (std::holds_alternative<protocol::HostPlaybackSnapshot>(message) ||
         std::holds_alternative<protocol::PlaybackFinished>(message))) {
        noteHostMessage(message, transport::steadyNowMonoUs());
    }
    // 只接管 P3a/P3b 定义的 (角色, 消息) 集合；其余消息交回旧路径。
    if (!isRoleTakeoverMessage(session.role, roomMessageTypeOf(message))) {
        return false;
    }
    IRoomRoleHandler* handler = roleHandler(session.role);
    if (handler == nullptr || !handler->accepts(message) || !handler->takeoverActive()) {
        return false;
    }
    // tee 已用 allowExecution=false 做过观察；这里只执行，不重复计数。
    handler->execute(session, message, *this);
    return true;
}

RoomStatus ServerRoomManager::ensureMode(std::uint8_t syncStrictness)
{
    if (runtime_ == nullptr) {
        return {RoomError::InvalidPhase, "运行时未创建"};
    }
    return runtime_->actor->ensureMode(syncStrictness);
}

RoomStatus ServerRoomManager::advancePlaylistIndex(std::uint32_t index)
{
    if (runtime_ == nullptr) {
        return {RoomError::InvalidPhase, "运行时未创建"};
    }
    const RoomStatus status = runtime_->actor->advancePlaylistIndex(index);
    if (status.ok()) {
        // R-28：素材索引以管家指针为准，副本随之前移。
        hostStateCopy_.playlistIndex = index;
    }
    return status;
}

RoomStatus ServerRoomManager::prepare(const protocol::Prepare& prepare)
{
    if (runtime_ == nullptr) {
        return {RoomError::InvalidPhase, "运行时未创建"};
    }
    const RoomStatus status = runtime_->actor->prepare(prepare);
    if (status.ok()) {
        // R-28：新一轮的素材索引/轮次同步进主播状态副本。
        hostStateCopy_.playlistIndex = prepare.playlistIndex;
        hostStateCopy_.materialId = prepare.materialId;
        hostStateCopy_.playbackId = prepare.playbackId;
    }
    return status;
}

RoomStatus ServerRoomManager::scheduled(const protocol::Scheduled& scheduled)
{
    if (runtime_ == nullptr) {
        return {RoomError::InvalidPhase, "运行时未创建"};
    }
    return runtime_->actor->scheduled(scheduled);
}

const RoomState& ServerRoomManager::state() const
{
    // 调用方必须先 ensureRuntime；service 在取 writer 前已保证运行时存在。
    return runtime_->actor->state();
}

bool ServerRoomManager::hasPlayingMaterial(std::uint32_t* playlistIndex,
                                           std::string* materialId) const
{
    if (runtime_ == nullptr || runtime_->actor == nullptr) {
        return false;
    }
    const RoomState& state = runtime_->actor->state();
    const bool playing = state.phase == protocol::Phase::Playing ||
                         state.phase == protocol::Phase::Paused;
    if (!playing) {
        return false;
    }
    if (playlistIndex != nullptr) {
        *playlistIndex = state.playlistIndex;
    }
    if (materialId != nullptr) {
        *materialId = state.materialId;
    }
    return true;
}

bool ServerRoomManager::anyMemberPlaying() const
{
    if (!memberPlaying_.empty()) {
        for (const auto& entry : memberPlaying_) {
            if (entry.second) {
                return true;
            }
        }
    }
    if (runtime_ == nullptr || runtime_->actor == nullptr) {
        return false;
    }
    // 主播以房间态为准：播放或暂停都算在播；已排定/加载中不算。
    const protocol::Phase phase = runtime_->actor->state().phase;
    return phase == protocol::Phase::Playing || phase == protocol::Phase::Paused;
}

bool ServerRoomManager::takeoverActive(protocol::Role role) const noexcept
{
    const IRoomRoleHandler* handler = roleHandler(role);
    return handler != nullptr && handler->takeoverActive();
}

IRoomRoleHandler* ServerRoomManager::roleHandler(protocol::Role role) const
{
    const auto it = roleHandlers_.find(role);
    return it == roleHandlers_.end() ? nullptr : it->second.get();
}

void ServerRoomManager::legacyKickViaHostContext(const SessionRef& target)
{
    // 旧实现原样保留：直接向旧业务上下文请求踢出。当前不参与任何路径选择。
    if (hostContext_ != nullptr) {
        hostContext_->requestTeardown(target, TeardownReason::Kicked);
    }
}

void ServerRoomManager::setKickOwnership(bool enabled) noexcept
{
    // 仅保留配置记录：本层踢人路径已无条件生效，不再参与选择。
    kickOwnership_ = enabled;
}

std::size_t ServerRoomManager::pendingKickRequests() const
{
    std::lock_guard<std::mutex> lock(kickMutex_);
    return kickRequests_.size();
}

std::size_t ServerRoomManager::pendingKickOutcomes() const
{
    std::lock_guard<std::mutex> lock(kickMutex_);
    return kickOutcomes_.size();
}

std::size_t ServerRoomManager::droppedKicks() const
{
    std::lock_guard<std::mutex> lock(kickMutex_);
    return kickDropped_;
}

void ServerRoomManager::requestKick(const SessionRef& target, protocol::MonoUs atMonoUs)
{
    if (target.roomId != roomId_) {
        return;
    }
    enqueueKick(target, atMonoUs);
}

void ServerRoomManager::enqueueKick(const SessionRef& target, protocol::MonoUs atMonoUs)
{
    if (target.roomId != roomId_) {
        return;
    }
    RoomKickRequest request;
    request.roomId = roomId_;
    request.role = target.role;
    request.sessionId = target.sessionId;
    request.connectionId = target.connectionId;
    request.generation = target.generation;
    request.atMonoUs = atMonoUs;
    std::lock_guard<std::mutex> lock(kickMutex_);
    if (kickRequests_.size() >= kKickQueueCapacity) {
        kickRequests_.pop_front();
        ++kickDropped_;
    }
    kickRequests_.push_back(request);
}

void ServerRoomManager::processKickQueue()
{
    std::deque<RoomKickRequest> requests;
    {
        std::lock_guard<std::mutex> lock(kickMutex_);
        requests.swap(kickRequests_);
    }
    for (const RoomKickRequest& request : requests) {
        SessionRef target;
        bool found = false;
        if (request.connectionId != 0) {
            const auto it = boundSessions_.find(request.connectionId);
            if (it != boundSessions_.end() &&
                it->second.role == request.role &&
                it->second.sessionId == request.sessionId &&
                (request.generation == 0 || it->second.generation == 0 ||
                 request.generation == it->second.generation)) {
                target = it->second;
                found = true;
            }
        } else {
            found = findBoundSession(request.role, request.sessionId, &target);
            if (found && request.generation != 0 && target.generation != 0 &&
                request.generation != target.generation) {
                found = false;
            }
        }
        if (found) {
            // 本层收口：摘本房成员、角色收尾、复位镜像、清该连接解码与去重记录。
            (void)releaseSession(target, TeardownReason::Kicked);
            markLocallyRetired(target.role, target.sessionId, target.generation);
            finalizedGeneration_[std::make_pair(target.role, target.sessionId)] =
                target.generation;
        }
        RoomKickOutcome outcome;
        outcome.role = request.role;
        outcome.sessionId = request.sessionId;
        outcome.connectionId = found ? target.connectionId : request.connectionId;
        outcome.generation = found ? target.generation : request.generation;
        outcome.bound = found;
        outcome.atMonoUs = request.atMonoUs;
        // 结果只留在本层观测，不外发、不触发关连接。
        std::lock_guard<std::mutex> lock(kickMutex_);
        if (kickOutcomes_.size() >= kKickQueueCapacity) {
            kickOutcomes_.pop_front();
        }
        kickOutcomes_.push_back(outcome);
    }
}

bool ServerRoomManager::isSessionBound(const SessionRef& session) const
{
    const auto it = boundSessions_.find(session.connectionId);
    if (it == boundSessions_.end()) {
        return false;
    }
    return it->second.role == session.role && it->second.sessionId == session.sessionId;
}

void ServerRoomManager::markLocallyRetired(protocol::Role role,
                                     protocol::Guid sessionId,
                                     std::uint64_t generation)
{
    std::uint64_t& slot = locallyRetired_[std::make_pair(role, sessionId)];
    if (generation > slot) {
        slot = generation;
    }
}

bool ServerRoomManager::isLocallyRetired(protocol::Role role,
                                   protocol::Guid sessionId,
                                   std::uint64_t generation) const
{
    const auto it = locallyRetired_.find(std::make_pair(role, sessionId));
    if (it == locallyRetired_.end()) {
        return false;
    }
    // 无代际消息一律视为退役会话，避免踢完仍被路由；新绑定会清除标记。
    return generation == 0 || generation <= it->second;
}

void ServerRoomManager::resetConnection(std::uint64_t connectionId)
{
    connections_.erase(connectionId);
}

bool ServerRoomManager::findBoundSession(protocol::Role role,
                                   protocol::Guid sessionId,
                                   SessionRef* out) const
{
    for (const auto& entry : boundSessions_) {
        if (entry.second.role == role && entry.second.sessionId == sessionId) {
            if (out != nullptr) {
                *out = entry.second;
            }
            return true;
        }
    }
    return false;
}

bool ServerRoomManager::hasBoundSession(protocol::Role role,
                                  protocol::Guid sessionId) const noexcept
{
    return findBoundSession(role, sessionId, nullptr);
}

bool ServerRoomManager::sessionRef(protocol::Role role,
                                   protocol::Guid sessionId,
                                   SessionRef* out) const
{
    return findBoundSession(role, sessionId, out);
}

void ServerRoomManager::resetMirrorForDeparture()
{
    if (mirrorEnabled_ && mirrorEngine_ != nullptr) {
        mirrorEngine_->resetForHostDeparture(roomId_);
    }
}

} // namespace syncplayer::servercatalog
