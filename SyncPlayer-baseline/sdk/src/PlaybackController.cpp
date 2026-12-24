#include "syncplayer/sdk/PlaybackController.h"

#include <string>
#include <utility>

#include "syncplayer/sdk/MonoClock.h"
#include "syncplayer/sdk/follow/FollowPlaybackSession.h"
#include "syncplayer/sdk/synclock/SyncLockPlaybackSession.h"

namespace syncplayer::sdk {
namespace {

ClockFn resolveClock(ClockFn clock)
{
    if (!clock) {
        return [] { return steadyNowMonoUs(); };
    }
    return clock;
}

// 播完通知（v5.5）：首次立即发送，之后 300ms 重发一次，最多 8 次（约 2.1s）。
constexpr protocol::MonoUs kPlaybackFinishRetryIntervalUs = 300'000;
constexpr std::uint8_t kPlaybackFinishMaxAttempts = 8;

} // namespace

PlaybackController::PlaybackController(PlayerClientConfig clientConfig,
                                       IPlayerPort& player,
                                       IMaterialPort& material,
                                       PlaybackControllerConfig controllerConfig,
                                       ClockFn clock)
    : controllerConfig_(controllerConfig)
    , player_(player)
    , material_(material)
    , clock_(resolveClock(std::move(clock)))
    , client_(std::move(clientConfig), *this, clock_)
    , syncLock_(std::make_unique<SyncLockPlaybackSession>(
          client_, player_, material_, controllerConfig_, clock_, shared_))
    , follow_(std::make_unique<FollowPlaybackSession>(
          client_, player_, material_, controllerConfig_, clock_, shared_))
{
    // 默认 Sync-Lock：首个 Prepare 按锁定模式决定是否切换。
    active_ = syncLock_.get();
    player_.setListener(this);
    material_.setListener(this);
}

PlaybackController::~PlaybackController()
{
    material_.setListener(nullptr);
    player_.setListener(nullptr);
}

void PlaybackController::attachTransport(IClientTransport& transport)
{
    client_.attachTransport(transport);
}

bool PlaybackController::connect(bool join)
{
    return client_.connect(join);
}

bool PlaybackController::joinNow()
{
    return client_.joinNow();
}

void PlaybackController::disconnect()
{
    client_.disconnect();
}

void PlaybackController::bindLighting(ILightingPort* port, ILightingPlayerPort* player)
{
    controllerConfig_.lightingPort = port;
    controllerConfig_.lightingPlayer = player;
    // 只有 Follow 会话参与灯光；Sync-Lock 会话构造时即拿到空端口且不再更新。
    if (follow_) {
        follow_->setLightingPorts(port, player);
    }
}

void PlaybackController::tick()
{
    active_->tick();
    // 播完通知的唯一发送/重发驱动点；其它钩子只允许改状态，不允许发送。
    pumpPlaybackFinished();
}

void PlaybackController::onJoined(const protocol::JoinReply& reply)
{
    lastJoin_ = reply;
    // 入房成功即清掉此前的拒绝提示，否则状态栏会一直挂着开盘前的旧错误。
    if (shared_.lastError == "加入房间被拒绝" || shared_.lastError == "恢复房间被拒绝") {
        shared_.lastError.clear();
    }
    // 新连接不继承上一轮的在途播完通知：服务端可能已重启或丢失该轮状态。
    cancelPlaybackFinished("joined");
    // 新连接不继承上一次的恢复结果，避免切换会话时回放陈旧状态。
    lastResume_.reset();
    if (auto* sink = material_.librarySink()) {
        sink->onClientReady();
    }
    active_->onJoined(reply);
}

void PlaybackController::onResumed(const protocol::ResumeReply& reply)
{
    lastResume_ = reply;
    if (shared_.lastError == "加入房间被拒绝" || shared_.lastError == "恢复房间被拒绝") {
        shared_.lastError.clear();
    }
    // 断线期间保留轮次身份与在途状态，恢复后回到 Pending 并重置重发预算。
    if (finishState_ == FinishState::Suspended) {
        finishAttempt_ = 0;
        finishNextAttemptUs_ = 0;
        setFinishState(FinishState::Pending, "resumed");
    }
    if (auto* sink = material_.librarySink()) {
        sink->onClientReady();
    }
    active_->onResumed(reply);
}

void PlaybackController::onSnapshot(const protocol::RoomSnapshot& snapshot)
{
    // 轮次已变（换轮/回 Idle/停止）时先取消旧状态，禁止旧轮通知影响新轮。
    if ((finishState_ == FinishState::Pending || finishState_ == FinishState::AwaitingAck ||
         finishState_ == FinishState::Suspended) &&
        (snapshot.playbackId != finishPlaybackId_ || snapshot.phase == protocol::Phase::Idle ||
         snapshot.phase == protocol::Phase::Stopping)) {
        cancelPlaybackFinished("snapshot");
    }
    active_->onSnapshot(snapshot);
}

void PlaybackController::onPrepare(const protocol::Prepare& prepare)
{
    // 起始状态未通过：文件同步期间挂起 Prepare，准入打开后重放最新一轮。
    if (!admissionOpen_) {
        deferredPrepare_ = prepare;
        return;
    }
    // 新一轮开始：先取消上一轮可能仍在途的播完通知。
    if (finishState_ == FinishState::Pending || finishState_ == FinishState::AwaitingAck ||
        finishState_ == FinishState::Suspended) {
        cancelPlaybackFinished("prepare");
    }
    // 首句钩子：上层据此按 strictness 惰性注入灯光端口（Follow 才构造）。
    if (controllerConfig_.prepareHook) {
        controllerConfig_.prepareHook(prepare);
    }
    // 首句分派：服务端已按首个 Prepare 锁定模式，这里只做一次会话选择。
    IPlaybackSession* desired = prepare.syncStrictness == 0
        ? static_cast<IPlaybackSession*>(follow_.get())
        : static_cast<IPlaybackSession*>(syncLock_.get());
    if (desired != active_) {
        active_->resetForSessionSwitch();
        active_ = desired;
        // 会话在加入时未被选中，切换后补发最近一次加入/恢复结果以初始化 epoch。
        if (lastJoin_) {
            active_->onJoined(*lastJoin_);
        }
        if (lastResume_) {
            active_->onResumed(*lastResume_);
        }
    }
    active_->onPrepare(prepare);
}

void PlaybackController::onScheduled(const protocol::Scheduled& scheduled)
{
    active_->onScheduled(scheduled);
}

void PlaybackController::onLightingConfig(const protocol::LightingConfig& config)
{
    active_->onLightingConfig(config);
}

void PlaybackController::onPlaylistUpdate(const protocol::PlaylistUpdate& update)
{
    active_->onPlaylistUpdate(update);
}

void PlaybackController::onTimecode(const protocol::Timecode& timecode)
{
    active_->onTimecode(timecode);
}

void PlaybackController::onControl(const protocol::ControlEvent& control)
{
    // 控制指令意味着本轮语义已前进（播放/暂停/定位/停止），取消尚未确认的播完通知。
    if (finishState_ == FinishState::Pending || finishState_ == FinishState::AwaitingAck ||
        finishState_ == FinishState::Suspended) {
        cancelPlaybackFinished("control");
    }
    active_->onControl(control);
}

void PlaybackController::onHostCommandResult(const protocol::HostCommandResult& result)
{
    // 已提交的新轮命令：轮次身份不同则取消旧轮通知。
    if (result.result == protocol::CommitResult::Committed &&
        (finishState_ == FinishState::Pending || finishState_ == FinishState::AwaitingAck ||
         finishState_ == FinishState::Suspended) &&
        (result.epoch != finishEpoch_ || result.playbackId != finishPlaybackId_)) {
        cancelPlaybackFinished("host command committed");
    }
    active_->onHostCommandResult(result);
}

void PlaybackController::onMaterialData(const protocol::MaterialData& data)
{
    if (auto* sink = material_.dataSink()) {
        sink->onMaterialData(data.materialHash, data.offset, data.last, data.data);
    }
}

void PlaybackController::onMaterialList(const protocol::MaterialList& list)
{
    if (auto* sink = material_.librarySink()) {
        sink->onMaterialList(list);
    }
}

void PlaybackController::onMaterialListChanged(const protocol::MaterialListChanged& changed)
{
    if (auto* sink = material_.librarySink()) {
        sink->onMaterialListChanged(changed);
    }
}

void PlaybackController::onMaterialOperationResult(
    const protocol::MaterialOperationResult& result)
{
    if (auto* sink = material_.librarySink()) {
        sink->onMaterialOperationResult(result);
    }
}

void PlaybackController::onSetPortVolume(const protocol::SetPortVolume& volume)
{
    if (shared_.portVolumeHandler) {
        shared_.portVolumeHandler(static_cast<int>(volume.volume), volume.muted);
    }
}

void PlaybackController::onLightingResetToInitialState()
{
    if (shared_.lightingResetHandler) {
        shared_.lightingResetHandler();
    }
}

void PlaybackController::onLightingLibrary(const protocol::LightingLibrary& library)
{
    if (shared_.lightingLibraryHandler) {
        shared_.lightingLibraryHandler(library);
    }
}

void PlaybackController::onKicked(std::uint8_t reason)
{
    cancelPlaybackFinished("kicked");
    if (shared_.kickedHandler) {
        shared_.kickedHandler(reason);
        return;
    }
    // 未注入处理器时也要让会话感知断开，避免停在旧播放状态。
    active_->onDisconnected();
}

void PlaybackController::setAdmissionOpen(bool open)
{
    if (admissionOpen_ == open) {
        return;
    }
    admissionOpen_ = open;
    if (!open || !deferredPrepare_) {
        return;
    }
    const protocol::Prepare prepare = *deferredPrepare_;
    deferredPrepare_.reset();
    onPrepare(prepare);
}

void PlaybackController::onDisconnected(bool peerClosed)
{
    (void)peerClosed;
    // 重连后服务端会重发 Prepare；旧的挂起轮次不能沿用。
    deferredPrepare_.reset();
    // 断线不丢轮次身份：暂停在途通知，重连后继续重发。
    if (finishState_ == FinishState::Pending || finishState_ == FinishState::AwaitingAck) {
        setFinishState(FinishState::Suspended, "disconnected");
    }
    active_->onDisconnected();
    if (auto* sink = material_.librarySink()) {
        sink->onClientDisconnected();
    }
}

void PlaybackController::onJoinRejected(protocol::JoinResultCode code)
{
    shared_.lastError = "加入房间被拒绝";
    if (shared_.joinRejectedHandler) {
        shared_.joinRejectedHandler(code);
    }
}

void PlaybackController::onResumeRejected(protocol::JoinResultCode code)
{
    shared_.lastError = "恢复房间被拒绝";
    if (shared_.joinRejectedHandler) {
        shared_.joinRejectedHandler(code);
    }
}

void PlaybackController::onError(protocol::ErrorCode code, const std::string& message)
{
    (void)code;
    shared_.lastError = message;
    if (auto* sink = material_.dataSink()) {
        sink->onMaterialDataError(message);
    }
}

void PlaybackController::onPlayerStateChanged(PlayerPortState state,
                                              protocol::PositionUs positionUs)
{
    const PlayerPortState previous = lastPlayerState_;
    lastPlayerState_ = state;
    // 只认 Playing -> Stopped/Idle 的自然播完；Paused（暂停）不触发。
    maybeStartPlaybackFinished(previous, state, positionUs);
    active_->onPlayerStateChanged(state, positionUs);
}

void PlaybackController::maybeStartPlaybackFinished(PlayerPortState previous,
                                                    PlayerPortState current,
                                                    protocol::PositionUs positionUs)
{
    if (client_.config().role != protocol::Role::Host) {
        return;
    }
    if (previous != PlayerPortState::Playing) {
        return;
    }
    if (current != PlayerPortState::Stopped && current != PlayerPortState::Idle) {
        return;
    }
    // 旧服务端不认识 0x002F/0x0030，必须完全不发，否则会被判协议错误断链。
    if (client_.peerVersionMinor() < protocol::kPlaybackFinishedMinMinor) {
        return;
    }
    const protocol::Epoch epoch = active_->epoch();
    const protocol::PlaybackId playbackId = active_->playbackId();
    if (epoch == 0 || playbackId == 0) {
        return;
    }
    const protocol::Phase phase = active_->phase();
    if (phase != protocol::Phase::Playing && phase != protocol::Phase::Paused) {
        return;
    }
    // 同一轮只允许一条在途通知：同轮重复 EOS 直接忽略，绝不并发第二条。
    if (finishEpoch_ == epoch && finishPlaybackId_ == playbackId &&
        (finishState_ == FinishState::Pending || finishState_ == FinishState::AwaitingAck ||
         finishState_ == FinishState::Suspended)) {
        return;
    }
    // 轮次变化/上一轮终态：先取消旧状态，再置新状态。
    if (finishState_ != FinishState::Idle) {
        cancelPlaybackFinished("new eos");
    }
    finishEpoch_ = epoch;
    finishPlaybackId_ = playbackId;
    finishControlRev_ = active_->appliedControlRev();
    finishPositionUs_ = positionUs;
    finishAttempt_ = 0;
    finishCause_ = 0;
    finishNextAttemptUs_ = 0;
    setFinishState(FinishState::Pending, "eos");
    pumpPlaybackFinished();
}

void PlaybackController::pumpPlaybackFinished()
{
    // 唯一发送入口：只有 Pending/AwaitingAck 允许发送。
    if (finishState_ != FinishState::Pending && finishState_ != FinishState::AwaitingAck) {
        return;
    }
    if (client_.config().role != protocol::Role::Host) {
        cancelPlaybackFinished("role changed");
        return;
    }
    // 轮次已变：必须先取消，禁止把旧轮通知发到新轮。
    if (active_->epoch() != finishEpoch_ || active_->playbackId() != finishPlaybackId_) {
        cancelPlaybackFinished("round changed");
        return;
    }
    if (finishAttempt_ >= kPlaybackFinishMaxAttempts) {
        setFinishState(FinishState::TimedOut, "no ack");
        return;
    }
    if (!client_.isReady()) {
        setFinishState(FinishState::Suspended, "client not ready");
        return;
    }
    const protocol::MonoUs now = clock_();
    if (finishNextAttemptUs_ != 0 && now < finishNextAttemptUs_) {
        return;
    }
    protocol::PlaybackFinished message;
    message.epoch = finishEpoch_;
    message.playbackId = finishPlaybackId_;
    message.controlRev = finishControlRev_;
    message.finishPositionUs = finishPositionUs_;
    message.hostMonoUs = now;
    message.attempt = finishAttempt_;
    message.cause = finishCause_;
    if (!client_.sendPlaybackFinished(message)) {
        // 未真正入队：不消耗重发次数，转入 Suspended 等下次 tick/重连。
        setFinishState(FinishState::Suspended, "send failed");
        return;
    }
    ++finishAttempt_;
    finishNextAttemptUs_ = now + kPlaybackFinishRetryIntervalUs;
    setFinishState(FinishState::AwaitingAck, "sent");
}

void PlaybackController::onPlaybackFinishedAck(const protocol::PlaybackFinishedAck& ack)
{
    if (finishState_ != FinishState::Pending && finishState_ != FinishState::AwaitingAck &&
        finishState_ != FinishState::Suspended) {
        return;
    }
    // 轮次不一致的回执属于旧轮，绝不影响当前在途通知。
    if (ack.epoch != finishEpoch_ || ack.playbackId != finishPlaybackId_) {
        return;
    }
    if (shared_.logHandler) {
        const char* result = "cleared";
        switch (ack.result) {
        case protocol::PlaybackFinishResult::Cleared:
            result = "cleared";
            break;
        case protocol::PlaybackFinishResult::AlreadyCleared:
            result = "already-cleared";
            break;
        case protocol::PlaybackFinishResult::StaleRound:
            result = "stale-round";
            break;
        case protocol::PlaybackFinishResult::Rejected:
            result = "rejected";
            break;
        }
        shared_.logHandler("playback-finished: ack result=" + std::string(result) +
                           " attempt=" + std::to_string(ack.attemptEcho) +
                           " mirror=" + std::to_string(ack.mirrorPositionUs) + "us");
    }
    setFinishState(FinishState::Acked, "ack");
}

void PlaybackController::cancelPlaybackFinished(const char* reason)
{
    if (finishState_ == FinishState::Idle || finishState_ == FinishState::Cancelled ||
        finishState_ == FinishState::Acked || finishState_ == FinishState::TimedOut) {
        return;
    }
    if (shared_.logHandler) {
        shared_.logHandler(std::string("playback-finished: cancel (") + reason + ")");
    }
    setFinishState(FinishState::Cancelled, reason);
    finishAttempt_ = 0;
    finishNextAttemptUs_ = 0;
}

void PlaybackController::setFinishState(FinishState next, const char* reason)
{
    if (finishState_ == next) {
        return;
    }
    const char* name = "idle";
    switch (next) {
    case FinishState::Idle:
        name = "idle";
        break;
    case FinishState::Pending:
        name = "pending";
        break;
    case FinishState::AwaitingAck:
        name = "awaiting-ack";
        break;
    case FinishState::Suspended:
        name = "suspended";
        break;
    case FinishState::Acked:
        name = "acked";
        break;
    case FinishState::Cancelled:
        name = "cancelled";
        break;
    case FinishState::TimedOut:
        name = "timed-out";
        break;
    }
    if (shared_.logHandler && next != FinishState::AwaitingAck) {
        shared_.logHandler(std::string("playback-finished: state=") + name + " (" + reason +
                           ") epoch=" + std::to_string(finishEpoch_) +
                           " playbackId=" + std::to_string(finishPlaybackId_) +
                           " attempt=" + std::to_string(finishAttempt_));
    }
    finishState_ = next;
}

void PlaybackController::onPlayerError(const std::string& message)
{
    active_->onPlayerError(message);
}

void PlaybackController::onMaterialAcquired(const MaterialAcquireResult& result)
{
    active_->onMaterialAcquired(result);
}

} // namespace syncplayer::sdk
