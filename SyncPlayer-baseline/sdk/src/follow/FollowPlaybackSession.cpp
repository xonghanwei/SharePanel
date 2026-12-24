#include "syncplayer/sdk/follow/FollowPlaybackSession.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <utility>

#include "syncplayer/sdk/MonoClock.h"
#include "syncplayer/sdk/SdkLog.h"

namespace syncplayer::sdk {
namespace {

ClockFn resolveClock(ClockFn clock)
{
    if (!clock) {
        return [] { return steadyNowMonoUs(); };
    }
    return clock;
}

} // namespace

FollowPlaybackSession::FollowPlaybackSession(PlayerClient& client,
                                             IPlayerPort& player,
                                             IMaterialPort& material,
                                             PlaybackControllerConfig controllerConfig,
                                             ClockFn clock,
                                             PlaybackSharedState& shared)
    : controllerConfig_(controllerConfig)
    , player_(player)
    , material_(material)
    , clock_(resolveClock(std::move(clock)))
    , client_(client)
    , shared_(shared)
{
}

FollowPlaybackSession::~FollowPlaybackSession() = default;

void FollowPlaybackSession::setLightingPorts(ILightingPort* port, ILightingPlayerPort* player)
{
    controllerConfig_.lightingPort = port;
    controllerConfig_.lightingPlayer = player;
}

void FollowPlaybackSession::onJoined(const protocol::JoinReply& reply)
{
    epoch_ = reply.epoch;
    appliedRev_ = 0;
    client_.setLastControlRev(0);
    // 房间配置与会话 epoch 无关；换房间/重连后等待服务端重新下发。
    lightingConfigEpoch_ = 0;
    lightingConfig_ = protocol::LightingConfig{};
    resetPlaybackTracking();
    playbackId_ = 0;
}

void FollowPlaybackSession::onResumed(const protocol::ResumeReply& reply)
{
    epoch_ = reply.epoch;
    if (reply.playbackId != playbackId_) {
        resetPlaybackTracking();
    }
    playbackId_ = reply.playbackId;
    appliedRev_ = reply.controlRev;
    client_.setLastControlRev(appliedRev_);
    playing_ = reply.phase == protocol::Phase::Playing;
    phase_ = reply.phase;
}

void FollowPlaybackSession::onSnapshot(const protocol::RoomSnapshot& snapshot)
{
    if (epoch_ != 0 && snapshot.epoch < epoch_) {
        return;
    }
    epoch_ = snapshot.epoch;
    phase_ = snapshot.phase;
    if (snapshot.playbackId != playbackId_) {
        resetPlaybackTracking();
    }
    playbackId_ = snapshot.playbackId;
    if (snapshot.controlRev >= appliedRev_) {
        appliedRev_ = snapshot.controlRev;
        client_.setLastControlRev(appliedRev_);
    }
    mirrorPlaylistLoop_ = snapshot.playlistLoop > 2 ? 1 : snapshot.playlistLoop;
    mirrorAutoPlay_ = snapshot.autoPlay;
    // 房间已回到 Idle：立即停住本端，等待下一轮 Prepare。
    if (snapshot.phase == protocol::Phase::Idle && playbackId_ != 0) {
        stoppedReportPending_ = false;
        player_.stop();
        stopLighting();
        resetPlaybackTracking();
        return;
    }
    playing_ = snapshot.playing;
}

void FollowPlaybackSession::onPrepare(const protocol::Prepare& prepare)
{
    if (epoch_ != 0 && prepare.epoch < epoch_) {
        return;
    }
    if (prepare.playbackId == 0 || prepare.materialHash.empty()) {
        return;
    }

    if (epoch_ != prepare.epoch) {
        epoch_ = prepare.epoch;
        resetPlaybackTracking();
        playbackId_ = 0;
    }

    if (prepare.playbackId == playbackId_ && prepared_ &&
        prepare.materialHash == preparedHash_) {
        // 同轮 Prepare 是服务端加载重问：首包 Ready 可能已丢失，必须允许补发。
        readySent_ = false;
        maybeSendReady();
        return;
    }

    resetPlaybackTracking();
    playbackId_ = prepare.playbackId;
    phase_ = protocol::Phase::Preparing;
    preparedHash_ = prepare.materialHash;
    pendingReadyPlayback_ = prepare.playbackId;
    pendingReadyHash_ = prepare.materialHash;
    pendingMaterialId_ = prepare.materialId;
    pendingStartPositionUs_ = prepare.startPositionUs;
    shared_.lastError.clear();

    requestMaterial();
}

void FollowPlaybackSession::requestMaterial()
{
    if (pendingMaterialId_.empty() || preparedHash_.empty()) {
        return;
    }
    MaterialSpec spec;
    spec.materialId = pendingMaterialId_;
    spec.sha256 = preparedHash_;
    materialPending_ = true;
    materialPlayback_ = playbackId_;
    materialToken_ = nextMaterialToken_++;
    (void)material_.acquireAsync(materialToken_, spec);
}

void FollowPlaybackSession::onMaterialAcquired(const MaterialAcquireResult& result)
{
    if (!materialPending_ || result.token != materialToken_) {
        return;
    }
    materialPending_ = false;
    if (!result.ok) {
        shared_.lastError = result.error.empty() ? "material acquire failed" : result.error;
        return;
    }
    if (playbackId_ == 0 || materialPlayback_ != playbackId_) {
        return;
    }
    if (!player_.prepare(result.localPath, pendingStartPositionUs_)) {
        shared_.lastError = "player prepare failed";
        return;
    }
    if (lightingActive() && controllerConfig_.lightingPlayer != nullptr &&
        !pendingMaterialId_.empty()) {
        // 灯光库已整体预加载：按素材名激活 SDK 播放列表，失败不影响视频播放。
        lightingPrepared_ =
            controllerConfig_.lightingPlayer->selectByName(pendingMaterialId_);
        if (lightingPrepared_) {
            logMessage(LogLevel::Info, "lighting",
                       "selectByName ok: " + pendingMaterialId_);
        } else {
            const std::string detail = controllerConfig_.lightingPlayer->lastError();
            logMessage(LogLevel::Warning, "lighting",
                       "selectByName failed: " + pendingMaterialId_ + ": "
                           + (detail.empty() ? "unknown error" : detail));
        }
    }
    prepared_ = true;
    maybeSendReady();
}

void FollowPlaybackSession::onLightingConfig(const protocol::LightingConfig& config)
{
    // 房间配置自带独立版本号，与播放会话 epoch 无关；只接受更新版本。
    if (config.epoch <= lightingConfigEpoch_) {
        return;
    }
    lightingConfigEpoch_ = config.epoch;
    lightingConfig_ = config;
    if (!lightingActive() || controllerConfig_.lightingPlayer == nullptr) {
        return;
    }
    if (!controllerConfig_.lightingPlayer->configure(config)) {
        const std::string detail = controllerConfig_.lightingPlayer->lastError();
        shared_.lastError = detail.empty() ? "灯光输出配置失败"
                                           : "灯光输出配置失败：" + detail;
    }
}

void FollowPlaybackSession::onScheduled(const protocol::Scheduled& scheduled)
{
    if (scheduled.epoch != epoch_ || scheduled.playbackId != playbackId_ ||
        playbackId_ == 0) {
        return;
    }
    if (!prepared_) {
        shared_.lastError = "scheduled before prepare";
        return;
    }
    if (!player_.start(scheduled.startPositionUs, scheduled.startAtHostMonoUs)) {
        shared_.lastError = "player start failed";
        return;
    }
    if (lightingActive() && lightingPrepared_ && controllerConfig_.lightingPlayer != nullptr) {
        // 灯光与音视频同一时刻起播：先挂起，由 tick 等到 startAtHostMonoUs。
        pendingLightingStart_ = PendingLightingStart{scheduled.startPositionUs,
                                                    scheduled.startAtHostMonoUs};
    }
    playing_ = true;
    phase_ = protocol::Phase::Playing;
    // 播完后自动回执 Stopped，服务端据此收齐停止屏障。
    stoppedReportPending_ = true;
}

void FollowPlaybackSession::onTimecode(const protocol::Timecode& timecode)
{
    // 音视频与灯光共用同一个派生位置；Follow 不做任何漂移补偿。
    if (timecode.epoch == epoch_ && timecode.playbackId == playbackId_) {
        syncLighting(expectedPositionUs(timecode), timecode.playing);
    }
}

void FollowPlaybackSession::onControl(const protocol::ControlEvent& control)
{
    if (epoch_ == 0 || control.epoch != epoch_ || playbackId_ == 0 ||
        control.playbackId != playbackId_ || control.controlRev <= appliedRev_) {
        client_.setLastControlRev(appliedRev_);
        return;
    }
    applyControl(control);
    appliedRev_ = control.controlRev;
    client_.setLastControlRev(appliedRev_);
}

void FollowPlaybackSession::onHostCommandResult(const protocol::HostCommandResult& result)
{
    if (result.hostSeq >= nextHostSeq_) {
        nextHostSeq_ = result.hostSeq + 1;
    }
    if (result.result == protocol::CommitResult::Committed ||
        result.result == protocol::CommitResult::DuplicateCommitted) {
        if (result.controlRev > appliedRev_) {
            appliedRev_ = result.controlRev;
            client_.setLastControlRev(appliedRev_);
        }
    }
}

void FollowPlaybackSession::onPlayerStateChanged(PlayerPortState state,
                                                 protocol::PositionUs positionUs)
{
    (void)positionUs;
    if (state == PlayerPortState::Stopped) {
        stopLighting();
        playing_ = false;
        if (stoppedReportPending_) {
            stoppedReportPending_ = false;
            protocol::Stopped stopped;
            stopped.epoch = epoch_;
            stopped.playbackId = playbackId_;
            stopped.reason = protocol::StopReason::Normal;
            (void)client_.sendStopped(stopped);
        }
        return;
    }
    if (state == PlayerPortState::Ready) {
        maybeSendReady();
    } else if (state == PlayerPortState::Playing) {
        playing_ = true;
    } else {
        playing_ = false;
    }
}

void FollowPlaybackSession::onPlayerError(const std::string& message)
{
    shared_.lastError = message;
    playing_ = false;
}

void FollowPlaybackSession::onPlaylistUpdate(const protocol::PlaylistUpdate& update)
{
    playlist_ = update;
    if (isReplica()) {
        mirrorPlaylistLoop_ = update.loopMode > 2 ? 1 : update.loopMode;
    }
}

void FollowPlaybackSession::onDisconnected()
{
    // 断开后立即停止本地播放，避免继续播放而与房间失步。
    resetPlaybackTracking();
    player_.stop();
}

void FollowPlaybackSession::resetForSessionSwitch()
{
    resetPlaybackTracking();
    player_.stop();
}

void FollowPlaybackSession::tick()
{
    // 灯光起播先于时间码上报：即使本端不是主播也要按统一起播时刻启动。
    tryStartPendingLighting();
    if (lightingActive() && lightingPrepared_ && controllerConfig_.lightingPlayer != nullptr) {
        controllerConfig_.lightingPlayer->pollDiagnostics(clock_());
    }
    if (!client_.isReady() || epoch_ == 0 || playbackId_ == 0) {
        return;
    }
    const PlayerPortStatus status = player_.status();
    if (status.state != PlayerPortState::Playing && status.state != PlayerPortState::Paused) {
        return;
    }

    const protocol::MonoUs now = clock_();
    if (lastTimecodeUs_ != 0 && now >= lastTimecodeUs_ &&
        now - lastTimecodeUs_ < controllerConfig_.timecodeIntervalUs) {
        return;
    }
    lastTimecodeUs_ = now;

    protocol::Timecode timecode;
    timecode.epoch = epoch_;
    timecode.playbackId = playbackId_;
    timecode.sampleSeq = ++timecodeSeq_;
    timecode.serverMonoUs = toServerUs(now);
    timecode.positionUs = status.positionUs;
    timecode.playing = status.state == PlayerPortState::Playing;
    timecode.nextKeyframeUs = player_.nextKeyframeUs(status.positionUs);
    timecode.lastFramePtsUs = status.lastFramePtsUs;
    timecode.lastFramePresentServerUs =
        status.lastFramePresentUs == 0 ? 0 : toServerUs(status.lastFramePresentUs);
    timecode.presentedFrames = status.presentedFrames;
    timecode.droppedFrames = status.droppedFrames;
    (void)client_.sendTimecode(timecode);
    // Host 没有时间码回环：用与上报相同的位置驱动灯光；分播仍只跟随主播时间码。
    if (isHost()) {
        syncLighting(timecode.positionUs, timecode.playing);
    }
}

bool FollowPlaybackSession::isReplica() const noexcept
{
    return client_.config().role == protocol::Role::Replica;
}

bool FollowPlaybackSession::isHost() const noexcept
{
    return client_.config().role == protocol::Role::Host;
}

bool FollowPlaybackSession::lightingActive() const noexcept
{
    return controllerConfig_.lightingPlayer != nullptr;
}

protocol::PositionUs FollowPlaybackSession::expectedPositionUs(
    const protocol::Timecode& timecode) const
{
    if (!client_.clockSynced()) {
        return timecode.positionUs;
    }
    const std::int64_t localNow = static_cast<std::int64_t>(clock_());
    const std::int64_t serverNow = localNow + client_.clockOffsetUs();
    std::int64_t elapsed = serverNow - static_cast<std::int64_t>(timecode.serverMonoUs);
    if (elapsed < 0) {
        elapsed = 0;
    }

    protocol::PositionUs expected = timecode.positionUs;
    if (timecode.playing) {
        const auto advance = static_cast<protocol::PositionUs>(elapsed);
        const auto maximum = std::numeric_limits<protocol::PositionUs>::max();
        expected = advance > maximum - expected ? maximum : expected + advance;
    }
    return expected;
}

protocol::MonoUs FollowPlaybackSession::toServerUs(protocol::MonoUs localUs) const
{
    if (!client_.clockSynced()) {
        return localUs;
    }
    const std::int64_t offset = client_.clockOffsetUs();
    if (offset >= 0) {
        return localUs + static_cast<protocol::MonoUs>(offset);
    }
    const auto magnitude = static_cast<protocol::MonoUs>(-(offset + 1)) + 1;
    return localUs > magnitude ? localUs - magnitude : 0;
}

protocol::MonoUs FollowPlaybackSession::serverNowUs() const
{
    return toServerUs(clock_());
}

void FollowPlaybackSession::stopLighting()
{
    // 未起播的挂起请求随之取消，避免停止后又被 tick 拉起。
    pendingLightingStart_.reset();
    if (lightingPrepared_ && controllerConfig_.lightingPlayer != nullptr) {
        (void)controllerConfig_.lightingPlayer->stop();
    }
}

void FollowPlaybackSession::syncLighting(protocol::PositionUs positionUs, bool playing)
{
    if (!lightingActive() || !lightingPrepared_ || controllerConfig_.lightingPlayer == nullptr ||
        pendingLightingStart_.has_value()) {
        return;
    }
    if (playing) {
        // 播放中的位置由素材时间码逐帧直接推给灯光 SDK，这里不再重复下发。
        (void)positionUs;
        return;
    }
    // 暂停只透传一次状态，不携带位置。
    (void)controllerConfig_.lightingPlayer->sync(positionUs, false);
}

void FollowPlaybackSession::tryStartPendingLighting()
{
    if (!pendingLightingStart_.has_value()) {
        return;
    }
    if (!lightingActive() || !lightingPrepared_ || controllerConfig_.lightingPlayer == nullptr) {
        pendingLightingStart_.reset();
        return;
    }
    const PendingLightingStart pending = *pendingLightingStart_;
    const protocol::MonoUs now = serverNowUs();
    if (now < pending.startAtHostMonoUs) {
        return;
    }
    pendingLightingStart_.reset();
    // 起播位置保持原定值：灯光时间码线程从该位置开始按素材帧率逐帧输出。
    // 把服务端起播时刻换算到本端单调时钟；若本端 tick 已晚于该时刻，
    // 线程会按帧号顺序补齐落后帧，而不是跳过开头几帧。
    const protocol::MonoUs localNow = clock_();
    const auto offset = static_cast<std::int64_t>(pending.startAtHostMonoUs) -
                        static_cast<std::int64_t>(now);
    const protocol::MonoUs startLocalUs = offset >= 0
        ? localNow + static_cast<protocol::MonoUs>(offset)
        : (localNow > static_cast<protocol::MonoUs>(-offset)
               ? localNow - static_cast<protocol::MonoUs>(-offset)
               : 0);
    if (!controllerConfig_.lightingPlayer->start(pending.positionUs, startLocalUs)) {
        shared_.lastError = "lighting start failed";
    }
}

void FollowPlaybackSession::resetPlaybackTracking()
{
    // 先停灯光（此时 lightingPrepared_ 仍有效），再清空本轮跟踪。
    stopLighting();
    if (materialToken_ != 0) {
        material_.cancel(materialToken_);
    }
    materialToken_ = 0;
    materialPending_ = false;
    pendingMaterialId_.clear();
    pendingStartPositionUs_ = 0;
    prepared_ = false;
    preparedHash_.clear();
    lightingPrepared_ = false;
    pendingReadyPlayback_ = 0;
    pendingReadyHash_.clear();
    readySent_ = false;
    stoppedReportPending_ = false;
    playing_ = false;
    phase_ = protocol::Phase::Idle;
}

void FollowPlaybackSession::maybeSendReady()
{
    // Host 与 Replica 都要上报真实 Ready：服务端据此确认全部端已准备好。
    if (!prepared_ || readySent_ || !client_.isReady()) {
        return;
    }
    if (pendingReadyPlayback_ == 0 || pendingReadyPlayback_ != playbackId_) {
        return;
    }
    const PlayerPortStatus status = player_.status();
    // [2026-11-30 Ready 口径] 端口 Ready 即素材加载完成，各端只上报加载完成回执，
    // 不再等待首帧/音频/时钟齐备；房间就绪由房间管理者判定并下发。
    // [备份前原文] if (status.state != PlayerPortState::Ready || !status.firstFrameReady ||
    // [备份前原文]     !status.audioAvailable || !status.clockQualityOk) {
    if (status.state != PlayerPortState::Ready) {
        return;
    }

    protocol::Ready ready;
    ready.epoch = epoch_;
    ready.playbackId = pendingReadyPlayback_;
    ready.materialHash = pendingReadyHash_;
    ready.ready = true;
    if (client_.sendReady(ready)) {
        readySent_ = true;
    }
}

void FollowPlaybackSession::applyControl(const protocol::ControlEvent& control)
{
    switch (control.command) {
    case protocol::CommandType::Play:
        player_.resume();
        if (lightingPrepared_ && controllerConfig_.lightingPlayer != nullptr) {
            (void)controllerConfig_.lightingPlayer->resume();
        }
        playing_ = true;
        phase_ = protocol::Phase::Playing;
        break;
    case protocol::CommandType::Pause:
        player_.pause();
        if (lightingPrepared_ && controllerConfig_.lightingPlayer != nullptr) {
            (void)controllerConfig_.lightingPlayer->pause();
        }
        playing_ = false;
        phase_ = protocol::Phase::Paused;
        break;
    case protocol::CommandType::Stop:
        stoppedReportPending_ = true;
        player_.stop();
        playing_ = false;
        phase_ = protocol::Phase::Stopping;
        break;
    case protocol::CommandType::Mute:
        player_.setMuted(control.value != 0);
        break;
    case protocol::CommandType::Volume:
        player_.setVolume(static_cast<std::uint8_t>(
            std::min<std::uint64_t>(control.value, protocol::kMaxVolume)));
        break;
    case protocol::CommandType::PlaylistLoop:
        mirrorPlaylistLoop_ = static_cast<std::uint8_t>(
            std::min<std::uint64_t>(control.value, 2));
        break;
    case protocol::CommandType::Previous:
    case protocol::CommandType::Next:
        break;
    default:
        // Follow 模式不处理中途跳转指令：所有分播只按统一时间基准单向推进。
        break;
    }
}

bool FollowPlaybackSession::sendHostControl(protocol::CommandType command,
                                            bool applyLocally,
                                            std::uint64_t value)
{
    if (!isHost() || !client_.isReady() || epoch_ == 0 || playbackId_ == 0) {
        return false;
    }
    protocol::HostCommand message;
    message.epoch = epoch_;
    message.playbackId = playbackId_;
    message.operationId = nextHostOperationId_++;
    message.hostSeq = nextHostSeq_++;
    message.command = command;
    if (command == protocol::CommandType::Play) {
        message.value = player_.status().positionUs;
    } else {
        message.value = value;
    }
    if (!client_.sendHostCommand(message)) {
        return false;
    }
    if (!applyLocally) {
        return true;
    }
    protocol::ControlEvent local;
    local.epoch = epoch_;
    local.playbackId = playbackId_;
    local.controlRev = appliedRev_;
    local.command = command;
    local.value = message.value;
    applyControl(local);
    return true;
}

bool FollowPlaybackSession::play()
{
    // Follow 首轮只能由服务端 Scheduled 起播；Preparing 中本地 Play 会绕过 Ready 屏障。
    if (phase_ != protocol::Phase::Scheduled && phase_ != protocol::Phase::Playing &&
        phase_ != protocol::Phase::Paused) {
        return false;
    }
    return sendHostControl(protocol::CommandType::Play, true);
}

bool FollowPlaybackSession::pause()
{
    return sendHostControl(protocol::CommandType::Pause, true);
}

bool FollowPlaybackSession::stop()
{
    return sendHostControl(protocol::CommandType::Stop, true);
}

bool FollowPlaybackSession::next()
{
    return sendHostControl(protocol::CommandType::Next, false);
}

bool FollowPlaybackSession::previous()
{
    return sendHostControl(protocol::CommandType::Previous, false);
}

bool FollowPlaybackSession::setPlaylistLoop(std::uint8_t loopMode)
{
    if (loopMode > 2) {
        return false;
    }
    if (!sendHostControl(protocol::CommandType::PlaylistLoop, true, loopMode)) {
        return false;
    }
    mirrorPlaylistLoop_ = loopMode;
    return true;
}

void FollowPlaybackSession::logSync(const std::string& message) const
{
    if (!shared_.logHandler) {
        return;
    }
    shared_.logHandler(std::string(isHost() ? "host " : "replica ") + message);
}

} // namespace syncplayer::sdk
