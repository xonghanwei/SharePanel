#include "syncplayer/sdk/synclock/SyncLockPlaybackSession.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <limits>
#include <utility>

#include "syncplayer/sdk/FeatureGates.h"
#include "syncplayer/sdk/MonoClock.h"
#include "syncplayer/sdk/PlaylistOrder.h"

namespace syncplayer::sdk {
namespace {

// 素材下载与预热存在时间差：获取失败后按 500ms 重试，最多等待约 60s。
constexpr int kMaterialMaxRetries = 120;
constexpr protocol::MonoUs kMaterialRetryIntervalUs = 500'000;

// 服务端镜像位置允许的误差：超过才重定位。
constexpr protocol::PositionUs kMirrorDriftThresholdUs = 150'000;

// 首轮起播等待校时的上限：迟迟拿不到校时结果就按旧行为立即起播。
constexpr protocol::MonoUs kPlayClockSyncWaitUs = 600'000;

// 已排程到点却迟迟未进入播放时的兜底：清掉排程后由 retryJoinPlayback 重新起播。
constexpr protocol::MonoUs kScheduledStartTimeoutUs = 2'000'000;

// 刚进入播放就停止的判定窗口：用于识别“补偿越过片尾导致的立即 EOS”。
constexpr protocol::MonoUs kQuickStopWindowUs = 1'500'000;

// EOS 重加入请求可能丢失：空闲时按该间隔补发，直到快照重新触发加入。
constexpr protocol::MonoUs kEndResyncRetryUs = 2'000'000;

// 轮播切换保留末帧的上限：播完后迟迟没有下一项 Prepare（列表播到末尾）时
// 释放冻结并恢复清黑待机，避免结束时画面永久停住。
constexpr protocol::MonoUs kHoldLastFrameTimeoutUs = 2'500'000;

// 单帧纠偏粒度与帧外推上限：约 1 帧 @25fps（40ms）。
// 追赶/回拉每次只跳或停一帧，避免 250ms 级阶跃瞬间跨越 6 帧。
constexpr std::int64_t kFrameStepUs = 40'000;
constexpr std::int64_t kFrameNudgeIntervalUs = 200'000;
// 帧数对齐：一次时钟微调最多平移的帧数（播放器按 1.0±0.25 速率在 300ms 内兑现）。
constexpr std::int64_t kFrameNudgeMaxFrames = 3;
// 超过该帧数才用精确 seek 重定位。Android MediaCodec 单次精确 seek 需 0.4s 以上，
// 频繁 seek 会把呈现帧率打到个位数，因此小偏差一律用时钟微调收敛。
constexpr std::int64_t kFrameSeekThresholdFrames = 15;
// 两次精确 seek 的最小间隔：给解码管线留出恢复时间。
constexpr protocol::MonoUs kFrameSeekIntervalUs = 2'000'000;
// 呈现停滞救援：画面超过该时长没有新帧时，nudge 只会把时钟越推越远（内容追不上，
// 分播进入“只掉帧不呈现”的死循环，5 秒后才由解码器重开兜底）。此时直接按应播位置 seek。
constexpr protocol::MonoUs kPresentStallRescueUs = 1'000'000;
// 主播呈现卡顿时冻结在外推上限，防止分播按墙钟继续超前后续画面。
// 语义是“收到样本后最多再补一帧”，样本内已发生的帧年龄不受此上限影响。
constexpr std::int64_t kMaxHostFrameExtrapolationUs = kFrameStepUs;
// 服务端镜像广播会重新打戳 serverMonoUs，样本年龄随之持续增长；单独夹断样本年龄，
// 否则卡顿时外推上限会跟着长大、钳制永不生效。
constexpr std::int64_t kMaxSampleAgeUs = 100'000;
// 纠偏 seek 后的稳定期与到位容差：精确 seek 落点即目标，按半帧判定到位，
// 稳定期从 1.5s 收到 300ms，避免一次 seek 后长时间停止纠偏。
constexpr std::int64_t kSeekSettleUs = 300'000;
constexpr std::int64_t kSeekSettleToleranceUs = 20'000;
// seek 是异步的：发出后至少等这么久再判定到位，避免读到落在旧位置的 status。
constexpr std::int64_t kSeekSettleMinWaitUs = 100'000;
constexpr std::int64_t kSeekSettleTimeoutUs = 3'000'000;
// 实测 seek 耗时的合理区间：超出视为异常样本，不参与均值。
constexpr std::int64_t kSeekLeadMinUs = 10'000;
constexpr std::int64_t kSeekLeadMaxUs = 500'000;
// 主播 Seek 控制后的纠偏冻结窗口：避免两个 seek 叠加冲刷解码器。
constexpr std::int64_t kControlSeekFreezeUs = 500'000;

// 快照先到时仍必须执行一次的幂等命令：重复执行不会破坏画面/声音状态。
bool applyAfterSnapshot(protocol::CommandType command)
{
    switch (command) {
    case protocol::CommandType::Pause:
    case protocol::CommandType::Seek:
    case protocol::CommandType::Mute:
    case protocol::CommandType::Volume:
    case protocol::CommandType::PlaylistLoop:
        return true;
    default:
        return false;
    }
}

// 纠偏 seek 目标按素材时长钳位：片尾目标不可达会让 pendingSeek_ 挂满超时，
// 期间纠偏完全停摆。与引擎内部的 end-guard（50ms）保持一致。
protocol::PositionUs clampSeekTarget(protocol::PositionUs target,
                                     protocol::PositionUs durationUs)
{
    constexpr protocol::PositionUs kEndGuardUs = 50'000;
    if (durationUs == 0 || durationUs <= kEndGuardUs) {
        return target;
    }
    const protocol::PositionUs limit = durationUs - kEndGuardUs;
    return target > limit ? limit : target;
}

// 快照位置是“服务端发出那一刻”的位置；按服务器时钟投影到本地此刻。
protocol::PositionUs projectSnapshotPosition(const protocol::RoomSnapshot& snapshot,
                                             protocol::MonoUs localNowUs,
                                             std::int64_t clockOffsetUs,
                                             bool clockSynced)
{
    protocol::PositionUs base = snapshot.positionUs;
    if (!snapshot.playing || !clockSynced || snapshot.serverMonoUs == 0) {
        return base;
    }
    const std::int64_t serverNow =
        static_cast<std::int64_t>(localNowUs) + clockOffsetUs;
    const std::int64_t elapsed =
        serverNow - static_cast<std::int64_t>(snapshot.serverMonoUs);
    if (elapsed <= 0) {
        return base;
    }
    const auto advance = static_cast<protocol::PositionUs>(elapsed);
    const auto maximum = std::numeric_limits<protocol::PositionUs>::max();
    return advance > maximum - base ? maximum : base + advance;
}

protocol::PositionUs projectedControlPosition(const protocol::ControlEvent& control,
                                              protocol::MonoUs localNowUs,
                                              std::int64_t clockOffsetUs,
                                              bool clockSynced)
{
    protocol::PositionUs base = static_cast<protocol::PositionUs>(control.value);
    if (!clockSynced || control.serverMonoUs == 0) {
        return base;
    }
    const std::int64_t serverNow =
        static_cast<std::int64_t>(localNowUs) + clockOffsetUs;
    const std::int64_t elapsed =
        serverNow - static_cast<std::int64_t>(control.serverMonoUs);
    if (elapsed <= 0) {
        return base;
    }
    const auto advance = static_cast<protocol::PositionUs>(elapsed);
    const auto maximum = std::numeric_limits<protocol::PositionUs>::max();
    return advance > maximum - base ? maximum : base + advance;
}

ClockFn resolveClock(ClockFn clock)
{
    if (!clock) {
        return [] { return steadyNowMonoUs(); };
    }
    return clock;
}

// 回退开关：与 PlayerRuntime 各自读取一次，避免跨模块共享状态。
bool readLegacyClockDomain()
{
    const char* value = std::getenv("SYNC_LEGACY_CLOCK_DOMAIN");
    return value != nullptr && std::string(value) == "1";
}

} // namespace

const char* playerPortStateName(PlayerPortState state) noexcept
{
    switch (state) {
    case PlayerPortState::Idle:
        return "Idle";
    case PlayerPortState::Preparing:
        return "Preparing";
    case PlayerPortState::Ready:
        return "Ready";
    case PlayerPortState::Playing:
        return "Playing";
    case PlayerPortState::Paused:
        return "Paused";
    case PlayerPortState::Stopped:
        return "Stopped";
    case PlayerPortState::Error:
        return "Error";
    }
    return "Unknown";
}

SyncLockPlaybackSession::SyncLockPlaybackSession(PlayerClient& client,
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
    , legacyClockDomain_(readLegacyClockDomain())
{
    // 操作号用于服务端去重。主播进程重启后若从 1 重新开始，会与房间快照里持久化的
    // 历史操作号"同号不同负载"，被服务端判为 DuplicatePayloadConflict，导致所有按键
    // 都被拒绝；用时间戳作为起始值保证跨进程唯一。
    nextHostOperationId_ = static_cast<protocol::OperationId>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
}

SyncLockPlaybackSession::~SyncLockPlaybackSession() = default;

void SyncLockPlaybackSession::resetForSessionSwitch()
{
    // 切换会话前清空本轮跟踪并停住播放器，避免旧会话的排程/纠偏残留。
    resetPlaybackTracking();
    player_.stop();
    // 会话切换属于真正停止：释放末帧保留，画面回到黑色待机。
    releaseHoldLastFrame();
}

void SyncLockPlaybackSession::tick()
{
    // 到点起播兜底不依赖时间码：主播暂停/停播或时间码中断时也必须能自愈。
    // 超时只清排程与绝对时刻，保留 target/startIntent，交给 retryJoinPlayback 重排。
    if (pendingStart_ && pendingStart_->scheduled && pendingStart_->startAtLocalUs != 0 &&
        clock_() > pendingStart_->startAtLocalUs + kScheduledStartTimeoutUs &&
        player_.status().state != PlayerPortState::Playing) {
        pendingStart_->scheduled = false;
        pendingStart_->startAtLocalUs = 0;
        pendingStart_->startAtServerUs = 0;
        phase_ = prepared_ ? RoundPhase::Ready : RoundPhase::Loading;
        logSync("scheduled start timeout, retry");
    }
    // EOS 重加入的兜底：请求可能丢失或被同一轮闸门拦下，空闲等待时低频补发。
    if (isReplica() && endResyncPending_ && playbackId_ != 0 && !prepared_ &&
        !pendingStart_ && phase_ == RoundPhase::Idle && client_.isReady()) {
        const protocol::MonoUs now = clock_();
        if (lastEndResyncUs_ == 0 || now >= lastEndResyncUs_ + kEndResyncRetryUs) {
            lastEndResyncUs_ = now;
            requestResync();
            logSync("idle resync retry");
        }
    }
    maybeRetryMaterial();
    retryJoinPlayback();
    clearSettledSeek();
    // 保留末帧超时：播完后服务端没有再下发下一项（列表播到末尾），恢复清黑待机。
    if (holdLastFrameActive_ && phase_ == RoundPhase::Idle &&
        playbackId_ == holdLastFramePlaybackId_ && clock_() >= holdLastFrameReleaseUs_) {
        releaseHoldLastFrame();
    }
    // 等待校时/分播 Ready 结束后补发被推迟的首轮 Play；超时则按旧行为立即起播。
    if (playDeferred_ && !client_.isReady()) {
        playDeferred_ = false;
    }
    if (playDeferred_ &&
        ((client_.clockSynced() && replicasReady()) ||
         clock_() >= playDeferredUntilUs_)) {
        playDeferred_ = false;
        if (!client_.clockSynced()) {
            logSync("play clock sync timeout, start immediately");
        } else if (!replicasReady()) {
            logSync("play wait-ready timeout, start immediately ready=" +
                    std::to_string(static_cast<int>(readySessions_.size())) + " expected=" +
                    std::to_string(static_cast<int>(expectedSessions_.size())));
        }
        if (sdk::gates::allow(sdk::gates::Gate::DeferredPlayResend,
                              "tick 补发被推迟的 Play",
                              "playbackId=" + std::to_string(playbackId_))) {
            (void)sendHostControl(protocol::CommandType::Play, true);
        }
    }
    if (!isHost() || !client_.isReady() || epoch_ == 0 || playbackId_ == 0) {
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
    // 上报“当前位置之后最近的关键帧”，服务端镜像后供分播定位参考。
    timecode.nextKeyframeUs = player_.nextKeyframeUs(status.positionUs);
    // 实际呈现帧身份：让分播能对齐“画面”而不是“时钟”。
    timecode.lastFramePtsUs = status.lastFramePtsUs;
    timecode.lastFramePresentServerUs =
        status.lastFramePresentUs == 0 ? 0 : toServerUs(status.lastFramePresentUs);
    timecode.presentedFrames = status.presentedFrames;
    timecode.droppedFrames = status.droppedFrames;
    client_.sendTimecode(timecode);
}

void SyncLockPlaybackSession::onJoined(const protocol::JoinReply& reply)
{
    if (serverEpoch_ != 0 && reply.serverEpoch != serverEpoch_) {
        // 服务端进程已变化：旧到点排程全部失效，清除后按新会话重新同步。
        pendingStart_.reset();
        phase_ = RoundPhase::Idle;
        driftStreak_ = 0;
    }
    serverEpoch_ = reply.serverEpoch;
    epoch_ = reply.epoch;
    appliedRev_ = 0;
    client_.setLastControlRev(0);
    resyncing_ = false;
    // 新会话：成员集合随首个快照重建，避免沿用旧房间的等待条件。
    expectedSessions_.clear();
    readySessions_.clear();
    snapshotPlaybackId_ = 0;
    resetPlaybackTracking();
    playbackId_ = 0;
    endResyncPlaybackId_ = 0;
    endResyncPending_ = false;
    lastEndResyncUs_ = 0;
}

void SyncLockPlaybackSession::onResumed(const protocol::ResumeReply& reply)
{
    epoch_ = reply.epoch;
    if (reply.playbackId != playbackId_) {
        resetPlaybackTracking();
    }
    playbackId_ = reply.playbackId;
    appliedRev_ = reply.controlRev;
    client_.setLastControlRev(appliedRev_);
    resyncing_ = false;
    endResyncPlaybackId_ = 0;
    endResyncPending_ = false;
    lastEndResyncUs_ = 0;
    phase_ = reply.phase == protocol::Phase::Playing
        ? RoundPhase::Playing
        : (reply.phase == protocol::Phase::Paused ? RoundPhase::Paused : RoundPhase::Ready);
    pendingSeek_.reset();
    // 重连恢复时清掉可能残留的到点排程，避免旧时刻继续生效。
    pendingStart_.reset();
    driftStreak_ = 0;
}

protocol::Phase SyncLockPlaybackSession::phase() const noexcept
{
    switch (phase_) {
    case RoundPhase::Idle:
        return protocol::Phase::Idle;
    case RoundPhase::Loading:
        return protocol::Phase::Loaded;
    case RoundPhase::Ready:
        return protocol::Phase::Loaded;
    case RoundPhase::Playing:
        return protocol::Phase::Playing;
    case RoundPhase::Paused:
        return protocol::Phase::Paused;
    case RoundPhase::Recovering:
        return protocol::Phase::Loaded;
    }
    return protocol::Phase::Idle;
}

void SyncLockPlaybackSession::onSnapshot(const protocol::RoomSnapshot& snapshot)
{
    if (epoch_ != 0 && snapshot.epoch < epoch_) {
        return;
    }
    epoch_ = snapshot.epoch;
    // 分播就绪状态：主播发 Play 前据此等待两端同时起播。
    expectedSessions_.clear();
    readySessions_.clear();
    for (const protocol::RoomMemberInfo& member : snapshot.members) {
        if (member.role != protocol::Role::Replica) {
            continue;
        }
        expectedSessions_.insert(member.sessionId);
        if (member.ready) {
            readySessions_.insert(member.sessionId);
        }
    }
    snapshotPlaybackId_ = snapshot.playbackId;
    // 服务端镜像的主播工具栏状态：加入/恢复时一次拿到。
    mirrorPlaylistLoop_ = snapshot.playlistLoop > 2 ? 1 : snapshot.playlistLoop;
    mirrorAutoPlay_ = snapshot.autoPlay;

    const bool activePhase = snapshot.phase == protocol::Phase::Loaded ||
                             snapshot.phase == protocol::Phase::Playing ||
                             snapshot.phase == protocol::Phase::Paused;
    const bool needsJoin = activePhase && snapshot.playbackId != 0 &&
                           !snapshot.materialHash.empty() &&
                           (snapshot.playbackId != playbackId_ || !prepared_ ||
                            snapshot.materialHash != preparedHash_);
    if (needsJoin) {
        const bool sameJoin = pendingStart_.has_value() &&
                              snapshot.playbackId == playbackId_ &&
                              snapshot.materialHash == preparedHash_;
        if (sameJoin) {
            // 素材还在加载：只更新追赶目标，避免重复取消/重启素材获取。
            pendingStart_->targetUs = projectSnapshotPosition(
                snapshot, clock_(), client_.clockOffsetUs(), client_.clockSynced());
            pendingStart_->computedUs = clock_();
            if (snapshot.nextKeyframeUs > 0) {
                pendingStart_->joinKeyframeUs = snapshot.nextKeyframeUs;
            }
            pendingStart_->advance = snapshot.playing;
            pendingStart_->pauseAfter = snapshot.phase == protocol::Phase::Paused;
            // Loaded 表示“已就绪但主播还没起播”：只预热，等到 Play 再起播。
            pendingStart_->startIntent =
                snapshot.playing || snapshot.phase == protocol::Phase::Paused;
            if (!prepared_) {
                phase_ = RoundPhase::Loading;
            }
            return;
        }
        if (snapshot.controlRev >= appliedRev_) {
            appliedRev_ = snapshot.controlRev;
            client_.setLastControlRev(appliedRev_);
        }
        resyncing_ = false;
        pendingSeek_.reset();
        beginJoinPlayback(snapshot);
        return;
    }

    // 主播停止：服务端先广播 phase=Idle 的快照、随后才广播 Stop 控制事件，快照会把
    // appliedRev_ 抬到该控制事件的修订号，导致 Stop 在 onControl 被判为“已应用”而
    // 丢弃；且主播停止后不再发时间码，纠偏也不会触发。这里按快照权威停机。
    if (snapshot.phase == protocol::Phase::Idle && playbackId_ != 0) {
        const PlayerPortStatus status = player_.status();
        const bool localActive =
            phase_ != RoundPhase::Idle ||
            status.state == PlayerPortState::Playing ||
            status.state == PlayerPortState::Paused ||
            status.state == PlayerPortState::Ready ||
            status.state == PlayerPortState::Preparing;
        if (localActive) {
            // 快照 Idle 先于 Stop 控制事件到达，此时无法立刻区分“换下一项”还是“用户停止”：
            // 先保留末帧冻结画面（停止但不清屏），随后由 Stop 事件的来源字段决定是否解除。
            beginHoldLastFrame();
            // 停机语义统一：快照 Idle 与控制事件 Stop 共用一个幂等入口。
            stopRound();
            if (isReplica()) {
                // 清掉“已准备/已就绪”跟踪：即使下次播放复用同一 playbackId，
                // needsJoin 也会因 prepared_ 为 false 重新加入并预热。
                resetPlaybackTracking();
            }
        }
    }

    // 分播的暂停/静音/音量以快照兜底：服务端先发快照再发同修订号控制事件，
    // 控制事件可能被 appliedRev_ 判定吞掉，快照这里必须真正落到播放器。
    if (isReplica() && playbackId_ != 0 && snapshot.playbackId == playbackId_) {
        const PlayerPortStatus status = player_.status();
        if (snapshot.phase == protocol::Phase::Paused &&
            status.state == PlayerPortState::Playing) {
            player_.pause();
            phase_ = RoundPhase::Paused;
        }
        if (snapshot.muted != appliedMuted_) {
            appliedMuted_ = snapshot.muted;
            player_.setMuted(appliedMuted_);
        }
        if (snapshot.volume != appliedVolume_) {
            appliedVolume_ = snapshot.volume;
            player_.setVolume(appliedVolume_);
        }
    }

    if (snapshot.playbackId != playbackId_) {
        resetPlaybackTracking();
    }
    playbackId_ = snapshot.playbackId;
    if (snapshot.controlRev >= appliedRev_) {
        appliedRev_ = snapshot.controlRev;
        client_.setLastControlRev(appliedRev_);
    }
    resyncing_ = false;
    pendingSeek_.reset();
    if (snapshot.phase == protocol::Phase::Idle) {
        phase_ = RoundPhase::Idle;
    } else if (snapshot.phase == protocol::Phase::Paused) {
        phase_ = RoundPhase::Paused;
    } else if (snapshot.phase == protocol::Phase::Playing) {
        // 仍在等待到点起播时，快照不能把阶段提前改成 Playing（实际尚未出画）。
        if (!isWaitingStart()) {
            phase_ = RoundPhase::Playing;
        }
    } else {
        phase_ = prepared_ ? RoundPhase::Ready : RoundPhase::Loading;
    }
}

void SyncLockPlaybackSession::beginJoinPlayback(const protocol::RoomSnapshot& snapshot)
{
    resetPlaybackTracking();
    playerErrorRetries_ = 0;
    playbackId_ = snapshot.playbackId;
    preparedHash_ = snapshot.materialHash;
    // 快照位置已按服务器时钟投影到此刻；加载耗时会再由 projectStartPosition 补偿。
    PendingStart pending;
    pending.targetUs = projectSnapshotPosition(
        snapshot, clock_(), client_.clockOffsetUs(), client_.clockSynced());
    pending.computedUs = clock_();
    pending.advance = snapshot.playing;
    pending.pauseAfter = snapshot.phase == protocol::Phase::Paused;
    pending.joinKeyframeUs = snapshot.nextKeyframeUs > 0 ? snapshot.nextKeyframeUs : 0;
    pending.source = PendingStart::Source::Snapshot;
    // Loaded（主播已加载未起播）只预热，等 Play 控制事件再起播。
    pending.startIntent = snapshot.playing || snapshot.phase == protocol::Phase::Paused;
    pendingStart_ = pending;
    phase_ = RoundPhase::Loading;
    // 中途加入不参与 Ready 屏障，不设置 pendingReadyPlayback_。
    pendingReadyPlayback_ = 0;
    pendingReadyHash_.clear();

    pendingMaterialId_ = snapshot.materialId;
    preparedHash_ = snapshot.materialHash;
    // 中途加入时把房间当前音量/静音带到本端，避免加入后听感与主播不一致。
    if (isReplica()) {
        appliedMuted_ = snapshot.muted;
        appliedVolume_ = snapshot.volume;
        player_.setMuted(appliedMuted_);
        player_.setVolume(appliedVolume_);
    }
    requestMaterial();
}

void SyncLockPlaybackSession::onPrepare(const protocol::Prepare& prepare)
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
        resyncing_ = false;
    }

    if (prepare.playbackId == playbackId_ && prepared_ &&
        prepare.materialHash == preparedHash_) {
        playlistIndex_ = prepare.playlistIndex;
        maybeSendReady();
        return;
    }

    // 晚加入：快照已经算出追赶目标并开始加载，随后到达的同轮 Prepare
    // 不能把目标重置为 startPositionUs（通常是 0），否则会整整落后一个加载时长。
    if (pendingStart_ && prepare.playbackId == playbackId_ &&
        prepare.materialHash == preparedHash_) {
        playlistIndex_ = prepare.playlistIndex;
        pendingReadyPlayback_ = prepare.playbackId;
        pendingReadyHash_ = prepare.materialHash;
        pendingMaterialId_ = prepare.materialId;
        return;
    }

    resetPlaybackTracking();
    playerErrorRetries_ = 0;
    playbackId_ = prepare.playbackId;
    endResyncPlaybackId_ = 0;
    endResyncPending_ = false;
    lastEndResyncUs_ = 0;
    // 新素材的 seek 耗时可能完全不同（4K → 1080p）：清零实测值，本轮重新学习。
    measuredSeekLatencyUs_ = 0;
    playlistIndex_ = prepare.playlistIndex;
    preparedHash_ = prepare.materialHash;
    pendingReadyPlayback_ = prepare.playbackId;
    pendingReadyHash_ = prepare.materialHash;
    PendingStart pending;
    pending.targetUs = prepare.startPositionUs;
    pending.computedUs = clock_();
    // 新一轮起播位置是固定的起点，不随流逝时间前推。
    pending.advance = false;
    pending.source = PendingStart::Source::Control;
    pendingStart_ = pending;
    phase_ = RoundPhase::Loading;
    shared_.lastError.clear();

    pendingMaterialId_ = prepare.materialId;
    requestMaterial();
}

void SyncLockPlaybackSession::requestMaterial()
{
    if (pendingMaterialId_.empty()) {
        return;
    }
    MaterialSpec spec;
    spec.materialId = pendingMaterialId_;
    spec.sha256 = pendingReadyHash_.empty() ? preparedHash_ : pendingReadyHash_;
    if (spec.sha256.empty()) {
        return;
    }
    materialPending_ = true;
    materialPlayback_ = playbackId_;
    const std::uint64_t token = nextMaterialToken_++;
    materialToken_ = token;
    // acquireAsync 同步回调 onMaterialAcquired；成功/失败都在那里统一处理。
    (void)material_.acquireAsync(token, spec);
}

void SyncLockPlaybackSession::maybeRetryMaterial()
{
    if (materialRetryAtUs_ == 0 || materialPending_) {
        return;
    }
    const protocol::MonoUs now = clock_();
    if (now < materialRetryAtUs_) {
        return;
    }
    materialRetryAtUs_ = 0;
    if (playbackId_ == 0 || prepared_ || pendingMaterialId_.empty()) {
        return;
    }
    if (pendingReadyPlayback_ != playbackId_ && !pendingStart_) {
        return;
    }
    requestMaterial();
}

void SyncLockPlaybackSession::retryJoinPlayback()
{
    if (!pendingStart_ || playbackId_ == 0 || !prepared_ || pendingStart_->scheduled ||
        !pendingStart_->startIntent) {
        return;
    }
    const PlayerPortStatus status = player_.status();
    if (status.state == PlayerPortState::Error || status.state == PlayerPortState::Stopped) {
        // 预热后起播失败（引擎进入错误/停止）：重新预热，必要时删缓存重下。
        (void)restartJoinPrepare();
        return;
    }
    if (status.state != PlayerPortState::Ready && status.state != PlayerPortState::Paused) {
        return;
    }
    if (sdk::gates::locked(sdk::gates::Gate::RetryJoinPlayback)) {
        // tick 每轮都会走到这里，锁住时按 2 秒节流记录，避免刷屏。
        static protocol::PlaybackId lastLoggedPlaybackId = 0;
        static protocol::MonoUs lastLoggedUs = 0;
        const protocol::MonoUs now = clock_();
        if (lastLoggedPlaybackId != playbackId_ || lastLoggedUs == 0 ||
            now - lastLoggedUs >= 2'000'000) {
            lastLoggedPlaybackId = playbackId_;
            lastLoggedUs = now;
            (void)sdk::gates::allow(sdk::gates::Gate::RetryJoinPlayback,
                                    "tick 重试加入/起播",
                                    "playbackId=" + std::to_string(playbackId_) +
                                        " target=" + std::to_string(pendingStart_->targetUs));
        }
        return;
    }
    if (!startPendingAtTarget(0)) {
        shared_.lastError = "player start failed";
        return;
    }
    driftSeekBlockedUntilUs_ = clock_() + 2'000'000;
}

void SyncLockPlaybackSession::onPlaylistUpdate(const protocol::PlaylistUpdate& update)
{
    playlist_ = update;
    if (isReplica()) {
        mirrorPlaylistLoop_ = update.loopMode > 2 ? 1 : update.loopMode;
    }
    // 列表整表替换后保持游标：当前素材仍在则由后续 Prepare 校正；
    // 这里只做越界钳制（空列表归 0，越界取最后一项）。
    if (playlist_.entries.empty()) {
        playlistIndex_ = 0;
    } else if (playlistIndex_ >= playlist_.entries.size()) {
        playlistIndex_ = static_cast<std::uint32_t>(playlist_.entries.size() - 1);
    }
    preloadNextMaterial();
}

void SyncLockPlaybackSession::preloadNextMaterial()
{
    // 单实例解码器无法在播放当前素材时打开下一条，这里提前把下一条的文件
    // 读入系统页缓存：切换时打开容器/读首个 GOP 不再等磁盘冷读。
    if (!prepared_ || preparedHash_.empty() || playlist_.entries.empty()) {
        return;
    }
    std::vector<std::string> hashes;
    hashes.reserve(playlist_.entries.size());
    for (const protocol::PlaylistEntry& entry : playlist_.entries) {
        hashes.push_back(entry.materialHash);
    }
    const int current = playlistIndexOf(hashes, preparedHash_);
    if (current < 0) {
        return;
    }
    const std::uint8_t loopMode = isReplica() ? mirrorPlaylistLoop_ : playlist_.loopMode;
    if (loopMode == 2) {
        return;   // 单曲循环不会切素材
    }
    const int next = playlistAdvanceIndex(static_cast<int>(hashes.size()), current, loopMode, {});
    if (next < 0) {
        return;
    }
    const protocol::PlaylistEntry& entry = playlist_.entries[static_cast<std::size_t>(next)];
    if (entry.materialHash.empty() || entry.materialHash == preparedHash_ ||
        entry.materialHash == preloadedHash_) {
        return;
    }
    MaterialSpec spec;
    spec.materialId = entry.materialId;
    spec.sha256 = entry.materialHash;
    std::string path;
    if (!material_.lookup(spec, path) || path.empty()) {
        return;   // 尚未下载到本地：后台下载完成后的下一次状态变化再预热
    }
    preloadedHash_ = entry.materialHash;
    if (player_.preload(path, 0)) {
        logSync("preload next=" + entry.materialHash.substr(0, 12));
    }
}

void SyncLockPlaybackSession::onTimecode(const protocol::Timecode& timecode)
{
    // 时间码持续 20Hz 下发：如果它已经属于更新的轮次，说明本端错过了 Prepare，
    // 仅靠控制事件无法自愈，主动拉快照回到主播轮次。
    if (isReplica() && epoch_ != 0 && playbackId_ != 0 && !resyncing_ &&
        timecode.epoch == epoch_ && timecode.playbackId > playbackId_) {
        requestResync();
        return;
    }
    // F12 调试面板：保留最近一条主播采样，供界面显示主播/服务端/分播三方时间。
    if (isReplica() && timecode.playbackId == playbackId_) {
        hostSamplePositionUs_ = timecode.positionUs;
        hostSampleMonoUs_ = timecode.serverMonoUs;
        hostSamplePlaying_ = timecode.playing;
        hostSampleReceivedUs_ = clock_();
        hostSampleFramePtsUs_ = timecode.lastFramePtsUs;
        hostSampleFramePresentServerUs_ = timecode.lastFramePresentServerUs;
        hostSamplePresentedFrames_ = timecode.presentedFrames;
        hostSampleDroppedFrames_ = timecode.droppedFrames;
        // 学习主播帧时长（pts 增量 / 呈现帧数增量），换轮后重新学习。
        if (timecode.playbackId != lastTcPlaybackId_) {
            lastTcPlaybackId_ = timecode.playbackId;
            hostFrameDurUs_ = 0;
            lastTcFramePtsUs_ = 0;
            lastTcPresentedFrames_ = 0;
        }
        if (timecode.lastFramePtsUs > 0 && timecode.presentedFrames > 0 &&
            lastTcPresentedFrames_ != 0 &&
            timecode.presentedFrames > lastTcPresentedFrames_ &&
            timecode.lastFramePtsUs > lastTcFramePtsUs_) {
            const std::uint64_t dframes = timecode.presentedFrames - lastTcPresentedFrames_;
            const std::uint64_t dpts = timecode.lastFramePtsUs - lastTcFramePtsUs_;
            const protocol::PositionUs per = static_cast<protocol::PositionUs>(dpts / dframes);
            // 5ms~100ms 对应 10~200fps，超出视为异常采样。
            if (per >= 5'000 && per <= 100'000) {
                hostFrameDurUs_ = hostFrameDurUs_ == 0
                    ? per
                    : (hostFrameDurUs_ * 7 + per) / 8;
            }
        }
        lastTcFramePtsUs_ = timecode.lastFramePtsUs;
        lastTcPresentedFrames_ = timecode.presentedFrames;
        // 1Hz 记录实际收到的主播采样，便于确认同步链路是否在跑（含传输时延）。
        const protocol::MonoUs now = clock_();
        if (now - lastHostSampleLogUs_ >= 1'000'000) {
            lastHostSampleLogUs_ = now;
            const protocol::MonoUs serverNow = serverNowUs();
            const protocol::MonoUs delayUs = serverNow > timecode.serverMonoUs
                ? serverNow - timecode.serverMonoUs
                : 0;
            const protocol::MonoUs sincePresentUs =
                (timecode.lastFramePresentServerUs != 0 &&
                 serverNow > timecode.lastFramePresentServerUs)
                    ? serverNow - timecode.lastFramePresentServerUs
                    : 0;
            logSync("tc rx seq=" + std::to_string(timecode.sampleSeq) +
                    " pos=" + std::to_string(timecode.positionUs / 1000) + "ms" +
                    " playing=" + (timecode.playing ? "1" : "0") +
                    " delay=" + std::to_string(delayUs / 1000) + "ms" +
                    " sincePresent=" + std::to_string(sincePresentUs / 1000) + "ms");
        }
    }
    // 分播暂停语义只由 ControlEvent(Pause/Play) 改变：暂停期间的镜像/主播采样
    // 只用于显示，不得推动位置或把画面拉回播放，避免低频脏帧造成跳动。
    if (isReplica() && phase_ == RoundPhase::Paused && !pendingStart_.has_value()) {
        return;
    }
    if (isReplica() && phase_ == RoundPhase::Playing) {
        // 位置突跳防脏帧：正常采样间隔只有几十毫秒，突然跳到另一个时间点
        // 通常是陈旧镜像/跨轮残留。显式 Seek/Play(value) 会先重置基准。
        constexpr protocol::PositionUs kMaxTimecodeJumpUs = 10'000'000;
        if (lastTimecodePositionUs_ != 0) {
            const protocol::PositionUs delta = timecode.positionUs > lastTimecodePositionUs_
                ? timecode.positionUs - lastTimecodePositionUs_
                : lastTimecodePositionUs_ - timecode.positionUs;
            if (delta > kMaxTimecodeJumpUs) {
                return;
            }
        }
        lastTimecodePositionUs_ = timecode.positionUs;
    }
    updateJoinTarget(timecode);
    updateDrift(timecode);
}

protocol::PositionUs SyncLockPlaybackSession::hostContentPositionUs(
    const protocol::Timecode& timecode, std::int64_t serverNow) const
{
    // 主播暂停：内容位置就是最后呈现帧（无帧信息时为上报位置），不做外推。
    // 否则“最后帧呈现时刻”越旧，外推量越大（最多 140ms），暂停加入会停到后面几帧。
    if (!timecode.playing) {
        return timecode.lastFramePtsUs > 0 ? timecode.lastFramePtsUs
                                           : timecode.positionUs;
    }
    if (timecode.lastFramePtsUs > 0 && timecode.lastFramePresentServerUs > 0) {
        std::int64_t sincePresent = serverNow -
            static_cast<std::int64_t>(timecode.lastFramePresentServerUs);
        if (sincePresent < 0) {
            sincePresent = 0;
        }
        // 主播没有新呈现帧（解码卡顿/主线程阻塞）时不再按墙钟外推，否则分播会
        // 越过主播当前画面最多数帧。上限 = 样本内已经发生的帧年龄 + 一帧：
        // 只限制“拿到样本之后”的增长，避免把广播延迟本身当成卡顿而截断正常外推。
        std::int64_t sampleAge = static_cast<std::int64_t>(timecode.serverMonoUs) -
            static_cast<std::int64_t>(timecode.lastFramePresentServerUs);
        if (sampleAge < 0) {
            sampleAge = 0;
        }
        // 镜像广播会重新打戳 serverMonoUs，样本年龄随之增长；单独夹断它，
        // 否则卡顿时外推上限会跟着长大、钳制永不生效。
        if (sampleAge > kMaxSampleAgeUs) {
            sampleAge = kMaxSampleAgeUs;
        }
        const std::int64_t cap = sampleAge + kMaxHostFrameExtrapolationUs;
        if (sincePresent > cap) {
            sincePresent = cap;
        }
        const auto advance = static_cast<protocol::PositionUs>(sincePresent);
        const auto maximum = std::numeric_limits<protocol::PositionUs>::max();
        return advance > maximum - timecode.lastFramePtsUs
            ? maximum
            : timecode.lastFramePtsUs + advance;
    }
    // 无帧身份时退化为“主播时钟位置 + 已流逝”，同样限制单次外推量。
    protocol::PositionUs expected = timecode.positionUs;
    if (timecode.playing) {
        constexpr std::int64_t kMaxExtrapolationUs = 1'000'000;
        std::int64_t elapsed = serverNow - static_cast<std::int64_t>(timecode.serverMonoUs);
        if (elapsed < 0) {
            elapsed = 0;
        }
        if (elapsed > kMaxExtrapolationUs) {
            elapsed = kMaxExtrapolationUs;
        }
        const auto advance = static_cast<protocol::PositionUs>(elapsed);
        const auto maximum = std::numeric_limits<protocol::PositionUs>::max();
        expected = advance > maximum - expected ? maximum : expected + advance;
    }
    return expected;
}

void SyncLockPlaybackSession::updateJoinTarget(const protocol::Timecode& timecode)
{
    if (!isReplica() || !pendingStart_ || !pendingStart_->startIntent ||
        epoch_ == 0 || playbackId_ == 0) {
        return;
    }
    if (timecode.epoch != epoch_ || timecode.playbackId != playbackId_) {
        return;
    }
    // 素材下载/预热期间主播仍在播放：用最新时间码推算当前位置，
    // 保证 Ready 后从“现在”开始，而不是快照时刻的旧位置。
    // 时间码时间戳与本地此刻都统一到服务器时钟域后比较。
    // 优先用主播“实际呈现帧 PTS”推算内容位置：它才是屏幕上的画面，
    // 主播时钟位置可能比画面超前最多一个呈现容差窗口。
    const protocol::PositionUs target = hostContentPositionUs(
        timecode, static_cast<std::int64_t>(serverNowUs()));
    pendingStart_->targetUs = target;
    pendingStart_->computedUs = clock_();
    pendingStart_->advance = timecode.playing;
    // 目标已按主播“此刻”位置刷新：清掉旧的绝对起播时刻，Ready 后按“现在 + 目标”
    // 立即起播。否则慢加载（如 4K 预热数秒）会让适配器再按陈旧 startAt 补偿一次，
    // 起播位置比主播超前整段加载时长。
    if (!pendingStart_->scheduled) {
        pendingStart_->startAtServerUs = 0;
        pendingStart_->startAtLocalUs = 0;
    }
    // 关键帧兜底提示：主播每拍都给出“当前位置之后最近的关键帧”，加载期间持续刷新，
    // 避免 Ready 时仍用加入瞬间的旧值（本地无关键帧索引时才用到该兜底）。
    if (timecode.nextKeyframeUs > 0) {
        pendingStart_->joinKeyframeUs = timecode.nextKeyframeUs;
    }
    // 主播暂停时先起播到目标位置再暂停，避免分播画面与主播状态不一致。
    pendingStart_->startIntent = true;
    pendingStart_->pauseAfter = !timecode.playing;
}

bool SyncLockPlaybackSession::startJoinAtKeyframe(protocol::PositionUs targetPositionUs,
                                             bool pauseAfter)
{
    // 已排程等待起播：到点前不重新定位、不重复调度，交给引擎到点起播。
    if (isWaitingStart()) {
        return true;
    }
    if (pauseAfter) {
        phase_ = RoundPhase::Paused;
        // 主播处于暂停：精确寻址到同一帧再停住（两阶段 seek，解码层丢帧）。
        // 目标为素材起点时预热已经解到开头（误差仅一两帧），不再回退重解首帧。
        if (targetPositionUs != 0) {
            (void)player_.seekExact(targetPositionUs);
        }
        // 分播直接停在同一帧，不做关键帧对齐。
        if (!player_.start(targetPositionUs, 0)) {
            phase_ = RoundPhase::Ready;
            return false;
        }
        player_.pause();
        pendingStart_.reset();
        logSync("pause-align target=" + std::to_string(targetPositionUs));
        return true;
    }

    // 晚加入：定位到目标之后最近的关键帧，算好等待时长，到点再起播。
    // 从上一个关键帧起播会把目标点之前的帧当迟到丢弃，画面比主播慢一个 GOP。
    protocol::PositionUs anchor = player_.nextKeyframeUs(targetPositionUs);
    if (anchor < targetPositionUs) {
        // 本端没有关键帧索引时，采用服务端下发的主播关键帧作为定位参考。
        const protocol::PositionUs fallback =
            pendingStart_ ? pendingStart_->joinKeyframeUs : 0;
        anchor = fallback > targetPositionUs ? fallback : targetPositionUs;
    }
    const protocol::PositionUs waitUs =
        anchor > targetPositionUs ? anchor - targetPositionUs : 0;
    constexpr protocol::PositionUs kMinScheduleWaitUs = 30'000;
    // 未完成校时前拿不到“服务端时刻”：若把本地时钟当成服务端起播时刻，
    // 播放器会认为已迟到数小时，把补偿位置夹到片尾导致直接结束。
    // 此时退化为按目标位置立即起播，校时完成后的纠偏会收敛回来。
    if (waitUs >= kMinScheduleWaitUs && !client_.clockSynced()) {
        (void)client_.requestClockSync();
        const bool ok = player_.start(targetPositionUs, 0);
        if (ok) {
            pendingStart_.reset();
            phase_ = RoundPhase::Playing;
        } else {
            phase_ = RoundPhase::Ready;
        }
        logSync("start-unsynced target=" + std::to_string(targetPositionUs) +
                " anchor=" + std::to_string(anchor) +
                " ok=" + (ok ? "1" : "0"));
        return ok;
    }
    // 关键帧间隔过大时，等待下一个关键帧会黑屏数秒（实测 8 秒 GOP 要等 6.3 秒）。
    // 超过阈值改为直接按目标位置起播，由解码层从上个关键帧快进丢帧追到目标，
    // 画面最多短暂落后随后收敛，比长时间黑屏更可用。
    constexpr protocol::PositionUs kMaxJoinWaitUs = 1'200'000;
    if (waitUs > kMaxJoinWaitUs) {
        const bool ok = player_.start(targetPositionUs, 0);
        if (ok) {
            pendingStart_.reset();
            phase_ = RoundPhase::Playing;
        } else {
            phase_ = RoundPhase::Ready;
        }
        logSync("start-catchup target=" + std::to_string(targetPositionUs) +
                " anchor=" + std::to_string(anchor) +
                " waitUs=" + std::to_string(waitUs) +
                " ok=" + (ok ? "1" : "0"));
        return ok;
    }
    if (waitUs >= kMinScheduleWaitUs) {
        // 等待期间先完成定位，到点后按容差直接续播，避免到点才 seek 又落后一个 GOP。
        (void)player_.seek(anchor);
        const protocol::MonoUs startAt = startAtServerMonoUs(waitUs);
        // 先写入排程信息再起播：适配器可能在 start() 内同步回调 Playing，
        // 起播日志要用到这里的计划时刻。
        if (pendingStart_) {
            pendingStart_->startAtServerUs = startAt;
            pendingStart_->startAtLocalUs = trackingLocalUs(startAt);
            pendingStart_->targetUs = anchor;
        }
        // 起播排程成功后才置 scheduled，避免失败时被后续重试误判为“已排程”。
        if (!player_.start(anchor, startAt)) {
            return false;
        }
        if (pendingStart_) {
            pendingStart_->scheduled = true;
        }
        phase_ = RoundPhase::Ready;
        logSync("armed target=" + std::to_string(targetPositionUs) +
                " anchor=" + std::to_string(anchor) +
                " waitUs=" + std::to_string(waitUs));
        return true;
    }
    const bool ok = player_.start(anchor, 0);
    if (ok) {
        pendingStart_.reset();
        phase_ = RoundPhase::Playing;
    } else {
        phase_ = RoundPhase::Ready;
    }
    logSync("start-immediate anchor=" + std::to_string(anchor) +
            " target=" + std::to_string(targetPositionUs) +
            " ok=" + (ok ? "1" : "0"));
    return ok;
}

bool SyncLockPlaybackSession::startPendingAtTarget(protocol::MonoUs startAtServerUs)
{
    if (!pendingStart_) {
        return false;
    }
    const PendingStart pending = *pendingStart_;
    // 优先使用原始排程时刻：加载未完成时 Play 先到，Ready 后仍要落到同一绝对时刻；
    // 排程时刻已过时由播放器按“现在 − 排程时刻”补偿位置，只补偿一次。
    const protocol::MonoUs startAt = startAtServerUs != 0 ? startAtServerUs
                                                          : pending.startAtServerUs;
    const protocol::PositionUs target =
        startAt != 0 ? pending.targetUs : projectStartPosition(pending.targetUs);
    // 加入类需要关键帧对齐；显式控制直接按目标位置起播。
    if (pending.source != PendingStart::Source::Control) {
        return startJoinAtKeyframe(target, pending.pauseAfter);
    }
    if (pending.pauseAfter) {
        pendingStart_.reset();
        phase_ = RoundPhase::Paused;
        if (!player_.start(target, 0)) {
            return false;
        }
        player_.pause();
        return true;
    }
    if (!player_.start(target, startAt)) {
        return false;
    }
    if (startAt != 0) {
        pendingStart_->scheduled = true;
        pendingStart_->startAtServerUs = startAt;
        pendingStart_->startAtLocalUs = trackingLocalUs(startAt);
        pendingStart_->targetUs = target;
        phase_ = RoundPhase::Ready;
    } else {
        pendingStart_.reset();
        phase_ = RoundPhase::Playing;
    }
    logSync("start target=" + std::to_string(target) +
            " startAtServer=" + std::to_string(startAt));
    return true;
}

bool SyncLockPlaybackSession::driftNeedsSeek(protocol::PositionUs expected,
                                        protocol::PositionUs actual) const
{
    if (expected > actual) {
        return expected - actual > controllerConfig_.driftThresholdUs;
    }
    return actual - expected > controllerConfig_.backwardDriftThresholdUs;
}

protocol::PositionUs SyncLockPlaybackSession::driftSeekTarget(protocol::PositionUs expected,
                                                         protocol::PositionUs actual) const
{
    // 对齐只按时间轴目标位置执行，不再前跳关键帧：稳态播放期间反复对齐关键帧
    // 会造成“跳帧—等待—再跳帧”的循环，晚加入的分播尤其明显。
    (void)actual;
    // 提前量优先用实测 seek 耗时（EWMA），未测到前退回配置值：
    // 固定经验值在慢素材/慢机器上会系统性落后，在快机器上又会过冲。
    std::int64_t lead = measuredSeekLatencyUs_ != 0
        ? static_cast<std::int64_t>(measuredSeekLatencyUs_)
        : static_cast<std::int64_t>(controllerConfig_.seekLeadUs);
    if (measuredSeekLatencyUs_ != 0) {
        lead = std::clamp<std::int64_t>(lead, kSeekLeadMinUs, kSeekLeadMaxUs);
    }
    // 回拉场景：提前量不能吃掉“已经超前”的距离，否则 target 会越过当前位置
    // 变成前跳 seek；最多补偿超前量的一半，保留剩余距离用于真正回退。
    if (actual > expected) {
        const std::int64_t ahead = static_cast<std::int64_t>(actual - expected);
        const std::int64_t cap = ahead / 2;
        if (lead > cap) {
            lead = cap;
        }
    }
    if (lead < 0) {
        lead = 0;
    }
    const auto maximum = std::numeric_limits<protocol::PositionUs>::max();
    const auto advance = static_cast<protocol::PositionUs>(lead);
    return expected > maximum - advance ? maximum : expected + advance;
}

protocol::PositionUs SyncLockPlaybackSession::projectStartPosition(
    protocol::PositionUs base) const
{
    // 目标位置是“计算那一刻”应播到的位置；从计算到真正起播还要加载/定位，
    // 这一段耗时主播仍在前进，必须补上，否则分播每次起播都会永久落后该耗时。
    if (!pendingStart_ || !pendingStart_->advance || pendingStart_->computedUs == 0) {
        return base;
    }
    const protocol::MonoUs now = clock_();
    if (now <= pendingStart_->computedUs) {
        return base;
    }
    protocol::PositionUs elapsed = now - pendingStart_->computedUs;
    // 加载素材可能耗时数秒（分播下载/解码），投影必须覆盖完整耗时；
    // 旧实现封顶 2 秒，加载更慢时会永久落后约 2 秒。这里只做 60 秒防溢出钳制。
    constexpr protocol::PositionUs kMaxProjectUs = 60'000'000;
    if (elapsed > kMaxProjectUs) {
        elapsed = kMaxProjectUs;
    }
    const auto maximum = std::numeric_limits<protocol::PositionUs>::max();
    return elapsed > maximum - base ? maximum : base + elapsed;
}

void SyncLockPlaybackSession::onControl(const protocol::ControlEvent& control)
{
    logSync("control rx cmd=" + std::to_string(static_cast<int>(control.command)) +
            " rev=" + std::to_string(control.controlRev) +
            " round=" + std::to_string(control.playbackId) +
            " value=" + std::to_string(control.value) +
            " appliedRev=" + std::to_string(appliedRev_) +
            " lastCmdRev=" + std::to_string(lastAppliedCommandRev_));
    // Stop 幂等兜底：快照可能先一步把 appliedRev_ 更新到该事件的修订号，
    // 不能让“主播停止”因此被当成重复事件丢弃（广播顺序由服务端快照先行导致）。
    if (control.command == protocol::CommandType::Stop && epoch_ != 0 &&
        playbackId_ != 0 && control.epoch == epoch_ &&
        control.playbackId == playbackId_ && control.controlRev <= appliedRev_) {
        applyControl(control);
        lastAppliedCommandRev_ = control.controlRev;
        return;
    }
    // Play 断档兜底：上一个/下一个由服务端推进播放列表并只广播 Prepare，不产生分播
    // 可见的控制事件，主播随后的 Play 修订号会比分播已应用的大 2 以上。若按“恰好 +1”
    // 校验会被当成丢包去 resync，而快照只把 phase_ 改成 Playing、不会真正起播，分播
    // 会永久停在新素材就绪态。Play 自带服务端统一起播时刻，同一轮次内可跳跃应用。
    if (control.command == protocol::CommandType::Play && epoch_ != 0 &&
        playbackId_ != 0 && control.epoch == epoch_ &&
        control.playbackId == playbackId_ && control.controlRev > appliedRev_) {
        applyControl(control);
        appliedRev_ = control.controlRev;
        lastAppliedCommandRev_ = control.controlRev;
        client_.setLastControlRev(appliedRev_);
        return;
    }
    // 快照先到兜底：服务端先广播快照（把 appliedRev_ 抬到 N）再广播同修订号的控制事件，
    // Pause/Seek/Mute/Volume 会被下面的 appliedRev_ 判定吞掉。这些命令幂等，按
    // “最近一次已执行修订号”补应用一次即可，不需要 resync。
    if (epoch_ != 0 && playbackId_ != 0 && control.epoch == epoch_ &&
        control.playbackId == playbackId_ && !resyncing_ &&
        control.controlRev == appliedRev_ && control.controlRev > lastAppliedCommandRev_ &&
        applyAfterSnapshot(control.command)) {
        applyControl(control);
        lastAppliedCommandRev_ = control.controlRev;
        client_.setLastControlRev(appliedRev_);
        return;
    }
    // 轮次落后兜底：分播可能因重连/切换中错过整轮 Prepare，此时新轮的 Play 等命令
    // 的 playbackId 比本地大；直接丢弃会让分播永久停在旧轮次。主动拉快照回到主播轮次。
    if (isReplica() && epoch_ != 0 && playbackId_ != 0 && !resyncing_ &&
        control.epoch == epoch_ && control.playbackId > playbackId_) {
        requestResync();
        client_.setLastControlRev(appliedRev_);
        return;
    }
    if (epoch_ == 0 || control.epoch != epoch_ || playbackId_ == 0 ||
        control.playbackId != playbackId_ || control.controlRev <= appliedRev_) {
        client_.setLastControlRev(appliedRev_);
        return;
    }
    if (resyncing_) {
        client_.setLastControlRev(appliedRev_);
        return;
    }
    if (control.controlRev != appliedRev_ + 1) {
        requestResync();
        return;
    }

    applyControl(control);
    appliedRev_ = control.controlRev;
    lastAppliedCommandRev_ = control.controlRev;
    client_.setLastControlRev(appliedRev_);
}

void SyncLockPlaybackSession::onMaterialAcquired(const MaterialAcquireResult& result)
{
    if (!materialPending_ || result.token != materialToken_) {
        return;
    }
    materialPending_ = false;
    if (!result.ok) {
        // 刚落库/正在下载时分播可能暂时取不到素材：保留轮次并定时重试，
        // 超过上限才上报错误，避免整个房间卡在 Ready 屏障。
        ++materialRetries_;
        const bool retryable = playbackId_ != 0 && !prepared_;
        if (retryable && materialRetries_ < kMaterialMaxRetries) {
            materialRetryAtUs_ = clock_() + kMaterialRetryIntervalUs;
            return;
        }
        shared_.lastError = result.error.empty() ? "material acquire failed" : result.error;
        resetPlaybackTracking();
        return;
    }
    if (playbackId_ == 0 || materialPlayback_ != playbackId_) {
        return;
    }
    preparedPath_ = result.localPath;
    // 中途加入时直接预热到“当前应播位置”，避免预热在 0 位置、随后再大跨度 seek，
    // 部分解码器在“暂停态大跨度 seek 后立即播放”时只出声不出画。
    // 目标按“算出目标到此刻”的流逝时间前推：素材加载完再定位时，主播已经又走了一段。
    // 注意：素材此时尚未打开，关键帧索引来自上一个素材，定位目标不能在这里对齐关键帧。
    if (!player_.prepare(result.localPath, projectStartPosition(
                                             pendingStart_ ? pendingStart_->targetUs : 0))) {
        shared_.lastError = "player prepare failed";
        // 打开失败优先按素材异常处理：删缓存重新下载，重试次数用尽才放弃本轮。
        if (!retryBrokenMaterial()) {
            resetPlaybackTracking();
        }
        return;
    }
    prepared_ = true;
    // 已重新预热成功：EOS 重加入的兜底到此结束。
    endResyncPending_ = false;
    maybeSendReady();
}

void SyncLockPlaybackSession::onPlayerStateChanged(PlayerPortState state,
                                              protocol::PositionUs)
{
    // 自然播完（Playing→Stopped/Idle）是轮播切换的起点：服务端随后广播 Stop 并下发
    // 下一项 Prepare。这里先保留末帧，避免播放结束立即清屏造成 1~2 秒黑屏；
    // 真正停止（用户 Stop/退房/断线）时 phase_ 已提前置 Idle，不会走到这里。
    if ((state == PlayerPortState::Stopped || state == PlayerPortState::Idle) &&
        phase_ == RoundPhase::Playing) {
        beginHoldLastFrame();
    }
    if (state == PlayerPortState::Ready) {
        maybeSendReady();
        // 当前素材已就绪：提前把播放列表的下一条读入页缓存，缩短下一次切换耗时。
        preloadNextMaterial();
        // 主播点选素材/下一个后：Follow 下由主播端自行发起 Play；
        // 到点起播（服务端统一裁定）开启时等 Control(Play)，避免早于分播出画。
        if (isHost() && autoPlayAfterPrepare_ && prepared_ && playbackId_ != 0 &&
            !scheduledStartEnabled()) {
            if (sdk::gates::allow(sdk::gates::Gate::AutoPlayAfterPrepare,
                                  "Ready 后按选素材标志自动起播",
                                  "playbackId=" + std::to_string(playbackId_) +
                                      " positionUs=" + std::to_string(player_.status().positionUs))) {
                autoPlayAfterPrepare_ = false;
                const bool started = play();
                if (!started) {
                    autoPlayAfterPrepare_ = true;
                }
            } else {
                autoPlayAfterPrepare_ = false;
            }
        }
        // 统一入口：无论来自快照加入、时间码追赶还是未就绪时收到的 Play，
        // 都在这里按同一份 PendingStart 起播。
        // 已排程（scheduled）的起播不能被这里即刻覆盖，否则就比服务端统一时刻提前一个
        // 本地提前量出画，造成主播比分播早 200ms 的固定偏差。
        if (pendingStart_ && pendingStart_->startIntent && prepared_ &&
            !pendingStart_->scheduled) {
            if (sdk::gates::allow(sdk::gates::Gate::SnapshotStartIntent,
                                  "Ready 后按快照 startIntent 直接起播",
                                  "playbackId=" + std::to_string(playbackId_) +
                                      " target=" + std::to_string(pendingStart_->targetUs))) {
                if (!startPendingAtTarget(0)) {
                    // 起播失败时保留追赶状态，下一 tick 重试，避免黑屏卡死。
                    shared_.lastError = "player start failed";
                    phase_ = RoundPhase::Loading;
                    return;
                }
                driftSeekBlockedUntilUs_ = clock_() + 2'000'000;
                return;
            }
        }
        if (phase_ != RoundPhase::Playing && phase_ != RoundPhase::Paused) {
            phase_ = RoundPhase::Ready;
        }
    } else if (state == PlayerPortState::Playing) {
        // 新素材已起播出画：末帧保留使命完成，恢复常规清屏语义。
        releaseHoldLastFrame();
        // 到点起播完成：记录锚点差（实际进入播放时刻 − 计划时刻），再清排程。
        lastStartPlannedServerUs_ = pendingStart_ ? pendingStart_->startAtServerUs : 0;
        lastStartActualServerUs_ = serverNowUs();
        if (lastStartPlannedServerUs_ != 0) {
            const std::int64_t anchorDiff =
                static_cast<std::int64_t>(lastStartActualServerUs_) -
                static_cast<std::int64_t>(lastStartPlannedServerUs_);
            logSync("start actual=" + std::to_string(lastStartActualServerUs_) +
                    " planned=" + std::to_string(lastStartPlannedServerUs_) +
                    " anchorDiffUs=" + std::to_string(anchorDiff));
        }
        pendingStart_.reset();
        phase_ = RoundPhase::Playing;
        driftStreak_ = 0;
        pendingSeek_.reset();
        logSync("playing");
        preloadNextMaterial();
    } else if (state == PlayerPortState::Paused) {
        pendingStart_.reset();
        phase_ = RoundPhase::Paused;
    } else if (state == PlayerPortState::Error) {
        // 播放器错误：清掉排程与定位跟踪，恢复由 onPlayerError 的重新预热负责。
        // 错误不属于轮播切换，释放末帧保留，避免把旧画面误当成新素材。
        releaseHoldLastFrame();
        pendingStart_.reset();
        phase_ = RoundPhase::Recovering;
        pendingSeek_.reset();
    } else if (state == PlayerPortState::Stopped || state == PlayerPortState::Idle) {
        // 分播在等待/刚起播阶段被 EOS 打断（补偿位置越过片尾）时，房间仍在播放：
        // 清掉本地加入状态并拉快照重新加入，避免停在 Idle 只等下一次 Prepare。
        // 正常播完的 EOS 既没有 pendingStart_，也已远离本次起播时刻，不会走这里。
        const protocol::MonoUs nowServer = serverNowUs();
        const bool justStarted =
            phase_ == RoundPhase::Playing && lastStartActualServerUs_ != 0 &&
            nowServer >= lastStartActualServerUs_ &&
            nowServer - lastStartActualServerUs_ < kQuickStopWindowUs;
        const bool interruptedStart = isReplica() && playbackId_ != 0 &&
                                      (pendingStart_.has_value() || justStarted);
        pendingStart_.reset();
        phase_ = RoundPhase::Idle;
        driftStreak_ = 0;
        pendingSeek_.reset();
        // 同一轮只重加入一次：房间若仍停在片尾，重复 join 只会循环重开解码器。
        if (interruptedStart && endResyncPlaybackId_ != playbackId_) {
            endResyncPlaybackId_ = playbackId_;
            endResyncPending_ = true;
            lastEndResyncUs_ = clock_();
            resetPlaybackTracking();
            requestResync();
            logSync("eos resync playbackId=" + std::to_string(playbackId_));
        }
    }
}

void SyncLockPlaybackSession::onPlayerError(const std::string& message)
{
    shared_.lastError = message;
    // 起播排程期间失败：清掉排程，后续按未排程重新对齐起播。
    if (pendingStart_ && pendingStart_->scheduled) {
        pendingStart_->scheduled = false;
        pendingStart_->startAtLocalUs = 0;
        pendingStart_->startAtServerUs = 0;
    }
    // 中途加入预热阶段失败：此时 phase 只是跟随快照，并不代表本地真的在播，
    // 不能走“播放中不处理”的分支，否则会一直黑屏。
    const bool joinLoading = pendingStart_ && !prepared_;
    if (joinLoading) {
        // 预热超时通常是 2K 素材定位后解码慢，不是素材损坏：按原目标重新预热，
        // 不删缓存、不触发整文件重新下载。
        const bool stalled = message.find("stalled") != std::string::npos;
        if (stalled && !preparedPath_.empty() && joinStallRetries_ < 6) {
            ++joinStallRetries_;
            prepared_ = player_.prepare(
                preparedPath_,
                projectStartPosition(pendingStart_ ? pendingStart_->targetUs : 0));
            return;
        }
        (void)restartJoinPrepare();
        return;
    }
    // 分播播放器错误（解码/音频/起播）：重新预热当前素材，Ready 后由时间码重新对齐。
    // 只依赖 retryBrokenMaterial 会在重试次数用尽后彻底停摆。
    if (isReplica() && !preparedPath_.empty() && restartJoinPrepare()) {
        return;
    }
    // 播放中的偶发音频/解码错误不删素材；仅预热阶段失败按“素材异常”处理。
    if (phase_ == RoundPhase::Playing || !prepared_) {
        return;
    }
    (void)retryBrokenMaterial();
}

bool SyncLockPlaybackSession::restartJoinPrepare()
{
    if (isHost() || playbackId_ == 0) {
        return false;
    }
    // 先原地重开：多数情况是首帧/音频输出初始化慢，不删缓存。
    if (!preparedPath_.empty() && joinPrepareRetries_ < 2) {
        ++joinPrepareRetries_;
        if (player_.prepare(preparedPath_, projectStartPosition(
                                                 pendingStart_ ? pendingStart_->targetUs : 0))) {
            return true;
        }
    }
    if (preparedHash_.empty() || playerErrorRetries_ >= 2) {
        return false;
    }
    // 仍失败则按素材异常处理：删缓存重新下载，并保持“中途加入”的追赶语义。
    ++playerErrorRetries_;
    const std::string hash = preparedHash_;
    const std::string materialId = pendingMaterialId_;
    const protocol::PlaybackId playbackId = playbackId_;
    const PendingStart pending = pendingStart_.value_or(PendingStart{});
    material_.invalidate(hash);
    resetPlaybackTracking();
    playbackId_ = playbackId;
    preparedHash_ = hash;
    pendingMaterialId_ = materialId;
    pendingStart_ = pending;
    pendingStart_->scheduled = false;
    pendingStart_->startAtLocalUs = 0;
    pendingStart_->startAtServerUs = 0;
    pendingStart_->startIntent = true;
    pendingReadyPlayback_ = 0;
    pendingReadyHash_.clear();
    requestMaterial();
    return true;
}

bool SyncLockPlaybackSession::retryBrokenMaterial()
{
    if (isHost() || preparedHash_.empty() || playbackId_ == 0) {
        return false;
    }
    if (playerErrorRetries_ >= 2) {
        return false;
    }
    ++playerErrorRetries_;
    const std::string hash = preparedHash_;
    const std::string materialId = pendingMaterialId_;
    const protocol::PlaybackId playbackId = playbackId_;
    // 素材内容异常：删除本地缓存，重新向 fileserver 获取（会重新下载）。
    material_.invalidate(hash);
    resetPlaybackTracking();
    playbackId_ = playbackId;
    preparedHash_ = hash;
    pendingReadyPlayback_ = playbackId;
    pendingReadyHash_ = hash;
    pendingMaterialId_ = materialId;
    requestMaterial();
    return true;
}

void SyncLockPlaybackSession::onHostCommandResult(const protocol::HostCommandResult& result)
{
    // 服务端可能代主播推进 hostSeq（例如自动起播），始终跟随服务端返回值。
    if (result.hostSeq >= nextHostSeq_) {
        nextHostSeq_ = result.hostSeq + 1;
    }
    if (result.operationId != lastHostOperationId_) {
        return;
    }
    if (result.result == protocol::CommitResult::Committed ||
        result.result == protocol::CommitResult::DuplicateCommitted) {
        if (result.controlRev > appliedRev_) {
            appliedRev_ = result.controlRev;
            client_.setLastControlRev(appliedRev_);
        }
        // 服务端统一裁定的起播时刻与主播本地排程不同时，按服务器值重排，
        // 让主播与分播落在同一个绝对时刻上（本地先出画面只作预览）。
        // 条件不再要求"已排程"：只要素材已就绪、尚未真正进入播放且不是暂停收尾，
        // 就按服务端时刻重排；已进入 Playback 时不重启，避免二次起播。
        const PlayerPortState portState = player_.status().state;
        if (result.startAtServerMonoUs != 0 && pendingStart_ && pendingStart_->startIntent &&
            !pendingStart_->pauseAfter && prepared_ && playbackId_ == result.playbackId &&
            portState != PlayerPortState::Playing) {
            const protocol::MonoUs localAt = trackingLocalUs(result.startAtServerMonoUs);
            if (localAt > clock_() + 2'000) {
                pendingStart_->startAtServerUs = result.startAtServerMonoUs;
                pendingStart_->startAtLocalUs = localAt;
                // 只有真正排程成功才算 scheduled，否则会留下"已排程但不存在"的假状态，
                // 让 Ready 回调不抢跑并白等 tick 超时。
                if (player_.start(pendingStart_->targetUs, result.startAtServerMonoUs)) {
                    pendingStart_->scheduled = true;
                    phase_ = RoundPhase::Ready;
                    logSync("rearm startAtServer=" +
                            std::to_string(result.startAtServerMonoUs));
                } else {
                    pendingStart_->startAtLocalUs = 0;
                    pendingStart_->startAtServerUs = 0;
                    logSync("rearm deferred (player busy), startAtServer=" +
                            std::to_string(result.startAtServerMonoUs));
                }
            }
        }
        return;
    }
    // 带上服务端返回与本地轮次的对比，避免只看到一句无上下文的拒绝。
    shared_.lastError = "host command rejected (result=" +
        std::to_string(static_cast<int>(result.result)) +
        " epoch=" + std::to_string(result.epoch) + "/" + std::to_string(epoch_) +
        " playbackId=" + std::to_string(result.playbackId) + "/" +
        std::to_string(playbackId_) + ")";
}

void SyncLockPlaybackSession::onDisconnected()
{
    // 服务端断开后立即停止本地播放：避免主播/分播继续播放而与房间失步。
    player_.stop();
    resetPlaybackTracking();
    // 断线属于真正停止：释放末帧保留，回到黑色待机。
    releaseHoldLastFrame();
}

bool SyncLockPlaybackSession::play()
{
    // 主播刚启动时校时可能还没完成：此时无法换算出服务端统一起播时刻，
    // 先请求校时并短暂等待（tick 里补发），超时再降级为立即起播。
    if (isHost() && client_.isReady() && epoch_ != 0 && playbackId_ != 0 &&
        !playDeferred_) {
        if (!client_.clockSynced()) {
            playDeferred_ = true;
            playDeferredUntilUs_ = clock_() + kPlayClockSyncWaitUs;
            (void)client_.requestClockSync();
            logSync("play deferred: clock not synced");
            return true;
        }
        // 严格同步：等所有预期分播 Ready 后再发 Play，让两端共用同一个起播时刻。
        if (controllerConfig_.waitReadyUs > 0 && !replicasReady()) {
            playDeferred_ = true;
            playDeferredUntilUs_ = clock_() + controllerConfig_.waitReadyUs;
            logSync("play deferred: replicas not ready ready=" +
                    std::to_string(static_cast<int>(readySessions_.size())) + " expected=" +
                    std::to_string(static_cast<int>(expectedSessions_.size())));
            return true;
        }
    }
    return sendHostControl(protocol::CommandType::Play, true);
}

bool SyncLockPlaybackSession::pause()
{
    playDeferred_ = false;
    return sendHostControl(protocol::CommandType::Pause, true);
}

bool SyncLockPlaybackSession::stop()
{
    autoPlayAfterPrepare_ = false;
    playDeferred_ = false;
    return sendHostControl(protocol::CommandType::Stop, true);
}

bool SyncLockPlaybackSession::next()
{
    // 下一个由服务端推进游标并下发 Prepare；就绪后由主播端自动发 Play。
    // 「自动播放」开关管的是播完自动续播整个播放列表，手动切歌始终起播。
    const bool wasAutoPlay = autoPlayAfterPrepare_;
    autoPlayAfterPrepare_ = true;
    if (!sendHostControl(protocol::CommandType::Next, false)) {
        autoPlayAfterPrepare_ = wasAutoPlay;
        return false;
    }
    return true;
}

bool SyncLockPlaybackSession::previous()
{
    const bool wasAutoPlay = autoPlayAfterPrepare_;
    autoPlayAfterPrepare_ = true;
    if (!sendHostControl(protocol::CommandType::Previous, false)) {
        autoPlayAfterPrepare_ = wasAutoPlay;
        return false;
    }
    return true;
}

bool SyncLockPlaybackSession::setPlaylistLoop(std::uint8_t loopMode)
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

bool SyncLockPlaybackSession::setMuted(bool muted)
{
    // 主播界面已把静音应用到本地端口，这里不再重复 applyLocally。
    return sendHostControl(protocol::CommandType::Mute, false, muted ? 1 : 0);
}

bool SyncLockPlaybackSession::setVolume(int percent)
{
    if (percent < 0) {
        percent = 0;
    } else if (percent > 100) {
        percent = 100;
    }
    return sendHostControl(protocol::CommandType::Volume, false,
                           static_cast<std::uint64_t>(percent));
}

bool SyncLockPlaybackSession::sendHostControl(protocol::CommandType command,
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
    // 只有 Play 允许带位置（Play/Seek 的 value 表示目标位置）；Pause/Stop 等
    // 按协议必须为 0，否则属于非法消息，服务端会直接断开连接。
    if (command == protocol::CommandType::Play) {
        // 带上主播真实位置：服务端镜像以此锚定，分播据此对齐。
        message.value = player_.status().positionUs;
    } else {
        message.value = value;
    }
    lastHostOperationId_ = message.operationId;
    if (!client_.sendHostCommand(message)) {
        return false;
    }

    if (!applyLocally) {
        return true;
    }
    // 主播是唯一播放权威：服务端不再回推 ControlEvent，本地必须立即执行。
    protocol::ControlEvent local;
    local.epoch = epoch_;
    local.playbackId = playbackId_;
    local.controlRev = appliedRev_;
    local.command = command;
    local.value = message.value;
    applyControl(local);
    return true;
}

bool SyncLockPlaybackSession::isReplica() const noexcept
{
    return client_.config().role == protocol::Role::Replica;
}

bool SyncLockPlaybackSession::isHost() const noexcept
{
    return client_.config().role == protocol::Role::Host;
}

bool SyncLockPlaybackSession::replicasReady() const noexcept
{
    // expectedSessions_ 只包含分播；没有分播时无需等待。
    if (expectedSessions_.empty()) {
        return true;
    }
    // 快照仍停留在上一轮：服务端已在新轮次里清空 Ready，此时不能沿用它。
    if (snapshotPlaybackId_ != playbackId_) {
        return false;
    }
    for (const protocol::Guid sessionId : expectedSessions_) {
        if (readySessions_.find(sessionId) == readySessions_.end()) {
            return false;
        }
    }
    return true;
}

void SyncLockPlaybackSession::resetPlaybackTracking()
{
    if (materialToken_ != 0) {
        material_.cancel(materialToken_);
    }
    materialPending_ = false;
    materialToken_ = 0;
    pendingMaterialId_.clear();
    materialRetries_ = 0;
    materialRetryAtUs_ = 0;
    prepared_ = false;
    preparedHash_.clear();
    preparedPath_.clear();
    playlistIndex_ = 0;
    joinPrepareRetries_ = 0;
    joinStallRetries_ = 0;
    pendingReadyPlayback_ = 0;
    pendingReadyHash_.clear();
    readySent_ = false;
    pendingSeek_.reset();
    // 新轮次从零开始记录“已执行控制修订号”，避免旧轮次值挡住本轮暂停/音量。
    lastAppliedCommandRev_ = 0;
    // 新轮次必须重新判定"等校时/等分播 Ready"：否则旧轮次的挂起会直接放行新轮次的 Play。
    playDeferred_ = false;
    // 新轮次不继承上一轮的纠偏冻结窗口，否则开头数秒不会纠偏。
    driftSeekBlockedUntilUs_ = 0;
    lastFrameSeekUs_ = 0;
    lastFrameDriftLogUs_ = 0;
    stallFramePtsUs_ = 0;
    stallSinceUs_ = 0;
    lastNudgePtsUs_ = 0;
    // 统一模型：一份 PendingStart 取代所有加入/排程布尔。
    pendingStart_.reset();
    phase_ = RoundPhase::Idle;
    driftStreak_ = 0;
}

void SyncLockPlaybackSession::stopRound()
{
    // 幂等：快照 Idle 与随后到达的 Stop 事件都会走到这里，重复停机不再派生新状态。
    const PlayerPortState portState = player_.status().state;
    const bool alreadyIdle = phase_ == RoundPhase::Idle &&
                             (portState == PlayerPortState::Idle ||
                              portState == PlayerPortState::Stopped);
    pendingStart_.reset();
    endResyncPending_ = false;
    lastEndResyncUs_ = 0;
    autoPlayAfterPrepare_ = false;
    pendingSeek_.reset();
    // 停止时一并解除纠偏冻结，避免下一次起播开头被旧窗口压制。
    driftSeekBlockedUntilUs_ = 0;
    driftStreak_ = 0;
    phase_ = RoundPhase::Idle;
    if (!alreadyIdle) {
        // 服务端 Stop/切换下一项：本轮自然播完时保留末帧冻结显示；其余情况仍清黑待机。
        player_.holdLastFrame(holdLastFrameActive_);
        player_.stop();
    }
}

void SyncLockPlaybackSession::beginHoldLastFrame()
{
    holdLastFrameActive_ = true;
    holdLastFramePlaybackId_ = playbackId_;
    holdLastFrameReleaseUs_ = clock_() + kHoldLastFrameTimeoutUs;
    // 冻结当前末帧：Stop/new Prepare 期间不清屏，直到下一项首帧呈现。
    player_.holdLastFrame(true);
}

void SyncLockPlaybackSession::releaseHoldLastFrame()
{
    if (!holdLastFrameActive_) {
        return;
    }
    holdLastFrameActive_ = false;
    holdLastFrameReleaseUs_ = 0;
    // 释放后若无新画面接管（已停止），播放内核会自动回到黑色待机。
    player_.holdLastFrame(false);
}

void SyncLockPlaybackSession::maybeSendReady()
{
    // 服务端统一编排需要主播与分播都上报加载完成；主播不再例外。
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

protocol::MonoUs SyncLockPlaybackSession::serverNowUs() const
{
    const protocol::MonoUs local = clock_();
    if (!client_.clockSynced()) {
        return local;
    }
    const std::int64_t offset = client_.clockOffsetUs();
    if (offset >= 0) {
        return local + static_cast<protocol::MonoUs>(offset);
    }
    const auto magnitude = static_cast<protocol::MonoUs>(-(offset + 1)) + 1;
    return local > magnitude ? local - magnitude : 0;
}

protocol::MonoUs SyncLockPlaybackSession::toServerUs(protocol::MonoUs localUs) const
{
    // 回退开关保持旧行为：主播直接上报本地时钟。
    if (legacyClockDomain_ || !client_.clockSynced()) {
        return localUs;
    }
    const std::int64_t offset = client_.clockOffsetUs();
    if (offset >= 0) {
        return localUs + static_cast<protocol::MonoUs>(offset);
    }
    const auto magnitude = static_cast<protocol::MonoUs>(-(offset + 1)) + 1;
    return localUs > magnitude ? localUs - magnitude : 0;
}

protocol::MonoUs SyncLockPlaybackSession::fromServerUs(protocol::MonoUs serverUs) const
{
    if (legacyClockDomain_ || !client_.clockSynced()) {
        return serverUs;
    }
    const std::int64_t offset = client_.clockOffsetUs();
    if (offset >= 0) {
        return serverUs > static_cast<protocol::MonoUs>(offset)
            ? serverUs - static_cast<protocol::MonoUs>(offset)
            : 0;
    }
    const auto magnitude = static_cast<protocol::MonoUs>(-(offset + 1)) + 1;
    return serverUs > std::numeric_limits<protocol::MonoUs>::max() - magnitude
        ? std::numeric_limits<protocol::MonoUs>::max()
        : serverUs + magnitude;
}

protocol::MonoUs SyncLockPlaybackSession::startAtServerMonoUs(
    protocol::MonoUs localDelayUs) const
{
    if (legacyClockDomain_) {
        return clock_() + localDelayUs;
    }
    return serverNowUs() + localDelayUs;
}

protocol::MonoUs SyncLockPlaybackSession::trackingLocalUs(
    protocol::MonoUs startAtUs) const
{
    if (legacyClockDomain_) {
        return startAtUs;
    }
    return fromServerUs(startAtUs);
}

protocol::MonoUs SyncLockPlaybackSession::scheduledStartMonoUs(
    const protocol::ControlEvent& control) const
{
    if (!controllerConfig_.scheduledStartEnabled) {
        return 0;
    }
    const protocol::MonoUs lead = controllerConfig_.scheduledStartLeadUs;
    // 服务端统一裁定的起播时刻优先：主播与分播使用同一个绝对时刻，
    // 消除“主播按本地时刻排程、分播按服务器时刻排程”造成的单程时延差。
    if (control.startAtServerMonoUs != 0) {
        if (!client_.clockSynced()) {
            return 0;
        }
        if (control.startAtServerMonoUs <= serverNowUs()) {
            return 0;
        }
        return control.startAtServerMonoUs;
    }
    if (legacyClockDomain_) {
        if (control.serverMonoUs == 0) {
            // 主播本地合成的事件：以自己的时钟为基准推迟一个提前量；
            // 分播按"服务器裁决时刻 + 同一提前量"换算，两端误差仅为主播到服务端的单程时延。
            return clock_() + lead;
        }
        if (!client_.clockSynced()) {
            return 0;
        }
        const std::int64_t localUs =
            static_cast<std::int64_t>(control.serverMonoUs) +
            static_cast<std::int64_t>(lead) - client_.clockOffsetUs();
        if (localUs <= static_cast<std::int64_t>(clock_())) {
            // 已过点（消息晚到/提前量不够）：立即起播，由纠偏收敛。
            return 0;
        }
        return static_cast<protocol::MonoUs>(localUs);
    }
    // 统一服务器域：未完成校时不做预约，立即起播并交由纠偏收敛。
    if (!client_.clockSynced()) {
        return 0;
    }
    if (control.serverMonoUs == 0) {
        // 主播本地合成：服务器域下按"当前服务器时刻 + 提前量"排程。
        return serverNowUs() + lead;
    }
    const protocol::MonoUs serverAt = control.serverMonoUs + lead;
    if (serverAt <= serverNowUs()) {
        return 0;
    }
    return serverAt;
}

void SyncLockPlaybackSession::applyControl(const protocol::ControlEvent& control)
{
    switch (control.command) {
    case protocol::CommandType::Play: {
        // 带位置的 Play（暂停恢复/跳播）作为新的位置基准，避免被突跳防脏帧拦下。
        if (control.value != 0) {
            lastTimecodePositionUs_ = static_cast<protocol::PositionUs>(control.value);
        }
        const PlayerPortStatus status = player_.status();
        const PlayerPortState portState = status.state;
        bool startOk = true;
        // 服务端统一裁定的起播时刻：有它时两端都在同一时刻把画面锚到 control.value，
        // 不能再按“消息已到达多久”前推，否则分播会比主播提前一个单程时延。
        const protocol::MonoUs scheduledStartAt = scheduledStartMonoUs(control);
        // 显式 Play 接管起播：无论来自主播本地还是服务端广播，都重建同一份 PendingStart。
        const protocol::PositionUs target = isReplica() && scheduledStartAt == 0
            ? projectedControlPosition(control, clock_(), client_.clockOffsetUs(),
                                       client_.clockSynced())
            : static_cast<protocol::PositionUs>(control.value);
        const bool canStartNow = prepared_ && (portState == PlayerPortState::Ready ||
                                               portState == PlayerPortState::Paused ||
                                               portState == PlayerPortState::Playing);
        PendingStart pending;
        pending.targetUs = target;
        pending.computedUs = clock_();
        // 尚未就绪时必须按流逝时间前推目标，Ready 后补上加载耗时。
        pending.advance = !canStartNow;
        pending.startIntent = true;
        pending.source = PendingStart::Source::Control;
        // 保留绝对起播时刻：加载未完成时 Play 先到，Ready 后若该时刻仍在未来就排程，
        // 已过期则由播放器按“现在 − 排程时刻”一次性补偿位置。
        // 注意：这里只记录参考时刻，不代表已排程——scheduled 仍只在真正 arm 时置位。
        protocol::MonoUs pendingStartAt = scheduledStartAt;
        if (pendingStartAt == 0 && client_.clockSynced()) {
            // 排程时刻已过：仍记录原值，由播放器按“现在 − 排程时刻”一次性补偿位置。
            pendingStartAt = control.startAtServerMonoUs;
        }
        pending.startAtServerUs = pendingStartAt;
        pendingStart_ = pending;
        if (canStartNow) {
            if (portState == PlayerPortState::Playing) {
                // 已在播放：不重启，只在明显偏差时校正位置。
                pendingStart_.reset();
                phase_ = RoundPhase::Playing;
                if (isReplica()) {
                    const protocol::PositionUs drift = status.positionUs > target
                        ? status.positionUs - target
                        : target - status.positionUs;
                    if (drift > kMirrorDriftThresholdUs && player_.seekExact(target)) {
                        pendingSeek_ = target;
                        pendingSeekIssuedUs_ = clock_();
                        driftSeekBlockedUntilUs_ = clock_() + 1'000'000;
                    }
                }
            } else if (portState == PlayerPortState::Ready) {
                // 首次/换素材后起播：按服务端统一时刻到点起播，主/分播同时出画。
                if (!startPendingAtTarget(scheduledStartAt)) {
                    shared_.lastError = "player start failed";
                    pendingStart_->scheduled = false;
                    pendingStart_->startAtLocalUs = 0;
                    phase_ = RoundPhase::Ready;
                    startOk = false;
                }
            } else {
                // 暂停中恢复：分播先按服务器裁决时刻投影目标，偏差过大先定位。
                if (isReplica()) {
                    const protocol::PositionUs drift = status.positionUs > target
                        ? status.positionUs - target
                        : target - status.positionUs;
                    if (drift > kMirrorDriftThresholdUs && player_.seekExact(target)) {
                        pendingSeek_ = target;
                        pendingSeekIssuedUs_ = clock_();
                        driftSeekBlockedUntilUs_ = clock_() + 1'000'000;
                    }
                }
                pendingStart_.reset();
                startOk = player_.resume();
                phase_ = startOk ? RoundPhase::Playing : RoundPhase::Paused;
            }
        } else {
            // 加载尚未完成：Ready 后由统一入口起播。
            phase_ = RoundPhase::Loading;
        }
        if (!startOk) {
            phase_ = RoundPhase::Paused;
        }
        break;
    }
    case protocol::CommandType::Pause:
        // 等待到点起播期间暂停：适配器会取消预约；同时清掉起播意图，
        // 避免恢复播放时因残留意图在 Ready 后自动抢跑。
        if (pendingStart_) {
            pendingStart_->scheduled = false;
            pendingStart_->startAtLocalUs = 0;
            pendingStart_->startAtServerUs = 0;
            pendingStart_->startIntent = false;
        }
        driftStreak_ = 0;
        player_.pause();
        phase_ = RoundPhase::Paused;
        pendingSeek_.reset();
        break;
    case protocol::CommandType::Stop: {
        // 区分停机来源：服务端换素材合成的 Stop 把 operationId/hostSeq 都填成 controlRev，
        // 而主播手动 Stop 转发的是真实操作号（operationId 为微秒级时间戳）。
        // 换素材：保留末帧直到下一项首帧；手动停止：立即释放并清黑待机。
        const bool switchStop = control.operationId != 0 &&
            control.operationId == control.controlRev &&
            control.hostSeq == control.controlRev;
        if (switchStop) {
            beginHoldLastFrame();
        } else {
            releaseHoldLastFrame();
        }
        stopRound();
        break;
    }
    case protocol::CommandType::Seek:
        // 主播定位期间冻结纠偏：纠偏 seek 与主播 seek 叠加会连续冲刷解码器。
        driftSeekBlockedUntilUs_ = clock_() + kControlSeekFreezeUs;
        if (control.value != 0) {
            lastTimecodePositionUs_ = static_cast<protocol::PositionUs>(control.value);
        }
        pendingSeek_.reset();
        pendingSeekIssuedUs_ = 0;
        pendingSeekForward_ = false;
        pendingSeekLatencyRecorded_ = false;
        // 排程等待期把待起播目标同步到新位置，避免随后的重排又回到旧 target。
        if (pendingStart_) {
            pendingStart_->targetUs = control.value;
            pendingStart_->computedUs = clock_();
        }
        player_.seekExact(control.value);
        break;
    case protocol::CommandType::Mute:
        appliedMuted_ = control.value != 0;
        player_.setMuted(appliedMuted_);
        break;
    case protocol::CommandType::Volume:
        appliedVolume_ = static_cast<std::uint8_t>(
            std::min<std::uint64_t>(control.value, protocol::kMaxVolume));
        player_.setVolume(appliedVolume_);
        break;
    case protocol::CommandType::PlaylistLoop:
        mirrorPlaylistLoop_ = static_cast<std::uint8_t>(std::min<std::uint64_t>(control.value, 2));
        break;
    case protocol::CommandType::Previous:
    case protocol::CommandType::Next:
        break;
    }
}

void SyncLockPlaybackSession::requestResync()
{
    resyncing_ = true;
    protocol::ResyncRequest request;
    request.auth.roomId = client_.config().roomId;
    request.auth.role = client_.config().role;
    request.auth.sessionId = client_.config().sessionId;
    request.auth.token = client_.config().token;
    request.epoch = client_.epoch();
    request.lastControlRev = appliedRev_;
    if (!client_.send(request)) {
        shared_.lastError = "resync send failed";
    }
    client_.setLastControlRev(appliedRev_);
}

void SyncLockPlaybackSession::updateDrift(const protocol::Timecode& timecode)
{
    if (!isReplica() || playbackId_ == 0 || epoch_ == 0) {
        return;
    }
    if (timecode.epoch != epoch_ || timecode.playbackId != playbackId_) {
        return;
    }
    if ((pendingStart_ && !pendingStart_->scheduled) || !client_.clockSynced()) {
        return;
    }
    if (pendingSeek_.has_value()) {
        return;
    }

    const PlayerPortStatus status = player_.status();
    // 播放器已进入错误态：恢复由重新预热/重新加入链路负责，这里不做 seek/resume。
    if (status.state == PlayerPortState::Error) {
        return;
    }
    const protocol::MonoUs nowUs = clock_();
    const std::int64_t serverNow =
        static_cast<std::int64_t>(serverNowUs());
    const protocol::PositionUs expected = hostContentPositionUs(timecode, serverNow);

    // 主播暂停/停止：优先于到点判定处理，取消排程并停在同一帧。
    if (!timecode.playing) {
        const bool wasWaiting = isWaitingStart();
        if (pendingStart_) {
            pendingStart_->scheduled = false;
            pendingStart_->startIntent = false;
            pendingStart_->startAtLocalUs = 0;
            pendingStart_->startAtServerUs = 0;
        }
        driftStreak_ = 0;
        // 等待到点期间适配器持有 startPending_，只有 pause 才能取消到点起播。
        if (wasWaiting || phase_ == RoundPhase::Playing ||
            status.state == PlayerPortState::Playing) {
            player_.pause();
            phase_ = RoundPhase::Paused;
        }
        return;
    }

    // 主播已通过 Pause 控制/快照明确暂停：过期时间码不能把分播重新拉起。
    // 恢复播放只认服务端的 Play，否则暂停后残留的 playing=1 时间码会造成抖动。
    if (phase_ == RoundPhase::Paused) {
        return;
    }

    // 已排程等到点起播：等待期间不参与纠偏；超时后清理由 tick() 统一兜底。
    if (isWaitingStart()) {
        if (status.state != PlayerPortState::Playing) {
            return;
        }
        pendingStart_.reset();
        phase_ = RoundPhase::Playing;
    }

    // 主播在播放而本地暂停/未起播：先对齐位置再恢复。
    if (phase_ != RoundPhase::Playing || status.state == PlayerPortState::Paused ||
        status.state == PlayerPortState::Ready) {
        if (!prepared_) {
            return;
        }
        // 引擎仍在预热/停止过程中：positionUs 不是有效播放位置，seek 会打断起播。
        if (status.state == PlayerPortState::Preparing ||
            status.state == PlayerPortState::Stopped ||
            status.state == PlayerPortState::Idle) {
            return;
        }
        if (status.state == PlayerPortState::Ready) {
            // 未起播：按目标之后最近的关键帧排程起播。
            if (!pendingStart_) {
                PendingStart pending;
                pending.source = PendingStart::Source::Timecode;
                pendingStart_ = pending;
            }
            pendingStart_->targetUs = expected;
            pendingStart_->computedUs = nowUs;
            pendingStart_->advance = false;
            pendingStart_->startIntent = true;
            if (!startJoinAtKeyframe(expected, false)) {
                phase_ = RoundPhase::Ready;
            }
            return;
        }
        if (driftNeedsSeek(expected, status.positionUs) &&
            nowUs >= driftSeekBlockedUntilUs_) {
            const protocol::PositionUs target = clampSeekTarget(
                driftSeekTarget(expected, status.positionUs), status.durationUs);
            // 纠偏需要落到精确帧：非精确 seek 会退回关键帧再追帧，大 GOP 下固定落后。
            if (player_.seekExact(target)) {
                pendingSeek_ = target;
                pendingSeekIssuedUs_ = nowUs;
                pendingSeekForward_ = target > status.positionUs;
                pendingSeekLatencyRecorded_ = false;
                driftSeekBlockedUntilUs_ = nowUs + kSeekSettleUs;
            }
        }
        driftStreak_ = 0;
        // 恢复失败（如引擎尚未就绪）时保持未播状态，下一拍时间码继续尝试。
        if (player_.resume()) {
            phase_ = RoundPhase::Playing;
        }
        return;
    }

    if (status.state != PlayerPortState::Playing) {
        return;
    }

    // 用“本端实际呈现帧 PTS + 呈现后流逝”得到本端此刻的内容位置。
    protocol::PositionUs actual = status.positionUs;
    if (status.lastFramePtsUs > 0 && status.lastFramePresentUs > 0) {
        std::int64_t sincePresent =
            static_cast<std::int64_t>(nowUs) -
            static_cast<std::int64_t>(status.lastFramePresentUs);
        if (sincePresent < 0) {
            sincePresent = 0;
        }
        const auto advance = static_cast<protocol::PositionUs>(sincePresent);
        const auto maximum = std::numeric_limits<protocol::PositionUs>::max();
        actual = advance > maximum - status.lastFramePtsUs
            ? maximum
            : status.lastFramePtsUs + advance;
    }

    // 关键帧 + 帧数对齐（主路径）：主播帧时长已知且两端都有帧 pts 时，按帧序号纠偏；
    // 条件不满足时回退到下面的“帧 pts + 呈现后流逝”时间轴纠偏（兜底）。
    const protocol::PositionUs frameDurUs = hostFrameDurUs_;
    const bool frameCountMode =
        frameDurUs >= 5'000 && timecode.lastFramePtsUs > 0 && status.lastFramePtsUs > 0;
    if (frameCountMode) {
        const std::int64_t expectedFrame =
            static_cast<std::int64_t>((expected + frameDurUs / 2) / frameDurUs);
        const std::int64_t actualFrame =
            static_cast<std::int64_t>((status.lastFramePtsUs + frameDurUs / 2) / frameDurUs);
        const std::int64_t frameDelta = expectedFrame - actualFrame;
        const std::int64_t errUs = static_cast<std::int64_t>(expected) -
            static_cast<std::int64_t>(actual);
        // 1Hz 诊断：记录与主播的帧序号差，用于验证“同帧”而非只看动作日志。
        if (lastFrameDriftLogUs_ == 0 || nowUs >= lastFrameDriftLogUs_ + 1'000'000) {
            lastFrameDriftLogUs_ = nowUs;
            logSync("frame-drift frames=" + std::to_string(frameDelta) +
                    " errUs=" + std::to_string(errUs));
        }
        // 同帧判定用相位误差而非帧序号：时间码在帧内任意相位到达，按帧序号判定会
        // 在帧边界产生 ±1 的假偏差（errUs 已接近 0 却反复微调）。半帧内即同一帧。
        const std::int64_t halfFrameUs = static_cast<std::int64_t>(frameDurUs) / 2;
        // 呈现停滞救援：帧 pts 已停住而时钟还在走时，nudge 无法让内容前进（err 只增不减），
        // 会陷入“只掉帧不呈现”直到 5 秒解码器重开。这里按应播位置 seek 一次，秒级恢复。
        if (status.lastFramePtsUs != stallFramePtsUs_) {
            stallFramePtsUs_ = status.lastFramePtsUs;
            stallSinceUs_ = nowUs;
        }
        const bool nudgeNoProgress =
            lastNudgePtsUs_ != 0 && status.lastFramePtsUs == lastNudgePtsUs_;
        if ((nowUs >= stallSinceUs_ + kPresentStallRescueUs || nudgeNoProgress) &&
            (status.durationUs == 0 || expected + 500'000 < status.durationUs) &&
            (lastFrameSeekUs_ == 0 || nowUs >= lastFrameSeekUs_ + kFrameSeekIntervalUs)) {
            const protocol::PositionUs target =
                clampSeekTarget(expected, status.durationUs);
            if (player_.seekExact(target)) {
                pendingSeek_ = target;
                pendingSeekIssuedUs_ = nowUs;
                pendingSeekForward_ = target > actual;
                pendingSeekLatencyRecorded_ = false;
                lastFrameSeekUs_ = nowUs;
                driftSeekBlockedUntilUs_ = nowUs + kSeekSettleUs;
                stallSinceUs_ = nowUs;
                lastNudgePtsUs_ = 0;
                logSync("frame-rescue frames=" + std::to_string(frameDelta) +
                        " errUs=" + std::to_string(errUs) +
                        " target=" + std::to_string(target));
                return;
            }
        }
        if (errUs >= -halfFrameUs && errUs <= halfFrameUs) {
            driftStreak_ = 0;
            return;
        }
        if (nowUs < driftSeekBlockedUntilUs_) {
            driftStreak_ = 0;
            return;
        }
        if (++driftStreak_ < 3) {
            return;
        }
        driftStreak_ = 0;
        const std::int64_t seekThresholdUs =
            kFrameSeekThresholdFrames * static_cast<std::int64_t>(frameDurUs);
        if (errUs >= -seekThresholdUs && errUs <= seekThresholdUs) {
            // 小偏差：丢帧/补帧，按时钟微调平移，分多拍收敛。
            // 步长取实际误差（微秒级），避免整帧步进在帧边界来回过冲；
            // 单拍最多 3 帧。不打断解码管线；精确 seek 在 Android 上单次 0.4s 以上，
            // 会形成“seek→掉帧→偏差更大→再 seek”的雪崩。
            const std::int64_t maxStepUs =
                kFrameNudgeMaxFrames * static_cast<std::int64_t>(frameDurUs);
            const std::int64_t step = std::max<std::int64_t>(
                -maxStepUs, std::min<std::int64_t>(errUs, maxStepUs));
            if (player_.nudgeClock(step)) {
                driftSeekBlockedUntilUs_ = nowUs + kFrameNudgeIntervalUs;
                // 记录本次微调对应的呈现帧：下一次微调前帧未前进即判定微调无效。
                lastNudgePtsUs_ = status.lastFramePtsUs;
                logSync("frame-nudge frames=" + std::to_string(frameDelta) +
                        " stepUs=" + std::to_string(step));
                return;
            }
        }
        // 超过阈值：按目标帧序号定位（关键帧 + 帧数），精确落到帧边界。
        // 精确 seek 代价高（Android 单次 0.4s+），按冷却间隔限流。
        if (lastFrameSeekUs_ != 0 && nowUs < lastFrameSeekUs_ + kFrameSeekIntervalUs) {
            return;
        }
        const protocol::PositionUs target = clampSeekTarget(
            static_cast<protocol::PositionUs>(expectedFrame) * frameDurUs,
            status.durationUs);
        if (player_.seekExact(target)) {
            pendingSeek_ = target;
            pendingSeekIssuedUs_ = nowUs;
            pendingSeekForward_ = target > actual;
            pendingSeekLatencyRecorded_ = false;
            lastFrameSeekUs_ = nowUs;
            driftSeekBlockedUntilUs_ = nowUs + kSeekSettleUs;
            logSync("frame-seek frames=" + std::to_string(frameDelta) +
                    " target=" + std::to_string(target));
        }
        return;
    }

    const std::int64_t deltaSigned =
        static_cast<std::int64_t>(expected) - static_cast<std::int64_t>(actual);
    const protocol::PositionUs delta = deltaSigned >= 0
        ? static_cast<protocol::PositionUs>(deltaSigned)
        : static_cast<protocol::PositionUs>(-deltaSigned);
    // 帧级容差：一帧以内视为同步。
    constexpr protocol::PositionUs kFrameToleranceUs = 20'000;
    // 小幅偏差用时钟微调（不打断解码管线）；超过该值才回退到 seek。
    constexpr protocol::PositionUs kSeekThresholdUs = 250'000;
    if (delta <= kFrameToleranceUs) {
        driftStreak_ = 0;
        return;
    }
    // 纠偏限流：连续超阈值时不要每次都动作，否则解码管线被反复冲刷。
    if (nowUs < driftSeekBlockedUntilUs_) {
        driftStreak_ = 0;
        return;
    }
    // 连续 3 拍（约 150ms）都超阈值才动作，过滤时间码抖动。
    if (++driftStreak_ < 3) {
        return;
    }
    driftStreak_ = 0;

    if (delta <= kSeekThresholdUs) {
        // 单帧纠偏：落后跳一帧、超前停一帧，分多拍收敛，避免阶跃整段跳帧。
        const std::int64_t step = deltaSigned > 0
            ? std::min<std::int64_t>(deltaSigned, kFrameStepUs)
            : std::max<std::int64_t>(deltaSigned, -kFrameStepUs);
        if (player_.nudgeClock(step)) {
            driftSeekBlockedUntilUs_ = nowUs + kFrameNudgeIntervalUs;
            logSync("clock-nudge stepUs=" + std::to_string(step) +
                    " deltaUs=" + std::to_string(deltaSigned));
            return;
        }
    }

    const protocol::PositionUs target =
        clampSeekTarget(driftSeekTarget(expected, actual), status.durationUs);
    if (player_.seekExact(target)) {
        pendingSeek_ = target;
        pendingSeekIssuedUs_ = nowUs;
        pendingSeekForward_ = target > actual;
        pendingSeekLatencyRecorded_ = false;
        driftSeekBlockedUntilUs_ = nowUs + kSeekSettleUs;
        logSync("seek target=" + std::to_string(target) +
                " expected=" + std::to_string(expected) +
                " actual=" + std::to_string(actual));
    }
}

void SyncLockPlaybackSession::clearSettledSeek()
{
    if (!pendingSeek_.has_value()) {
        return;
    }
    const protocol::PositionUs target = *pendingSeek_;
    const PlayerPortStatus status = player_.status();
    const protocol::MonoUs now = clock_();
    const protocol::PositionUs position = status.positionUs;
    // 方向感知的到位判定：
    //  - 前跳：位置从目标之前推进到 target-容差 之后即算跨过；
    //  - 回拉：位置从目标之后退到 target+容差 之前才算到位。
    // 只用单向 >= 会让回拉在 seek 落地前就被误判为“已到位”。
    const bool crossed = pendingSeekForward_
        ? (position >= target ||
           target - position <= static_cast<protocol::PositionUs>(kSeekSettleToleranceUs))
        : (position <= target ||
           position - target <= static_cast<protocol::PositionUs>(kSeekSettleToleranceUs));
    // 每次 seek 只采样一次落点耗时，作为下一次的前置补偿（EWMA，抗单次抖动）。
    if (crossed && !pendingSeekLatencyRecorded_ && pendingSeekIssuedUs_ != 0 &&
        now >= pendingSeekIssuedUs_) {
        const std::int64_t sample =
            static_cast<std::int64_t>(now - pendingSeekIssuedUs_);
        pendingSeekLatencyRecorded_ = true;
        if (sample <= kSeekSettleTimeoutUs) {
            measuredSeekLatencyUs_ = measuredSeekLatencyUs_ == 0
                ? sample
                : (measuredSeekLatencyUs_ * 3 + sample) / 4;
        }
    }
    const bool waited = pendingSeekIssuedUs_ != 0 && now > pendingSeekIssuedUs_ &&
                        now - pendingSeekIssuedUs_ >=
                            static_cast<protocol::MonoUs>(kSeekSettleMinWaitUs);
    const bool timedOut = pendingSeekIssuedUs_ != 0 && now > pendingSeekIssuedUs_ &&
                          now - pendingSeekIssuedUs_ >=
                              static_cast<protocol::MonoUs>(kSeekSettleTimeoutUs);
    if ((waited && crossed) || timedOut) {
        pendingSeek_.reset();
        pendingSeekIssuedUs_ = 0;
        pendingSeekForward_ = false;
        pendingSeekLatencyRecorded_ = false;
    }
}

void SyncLockPlaybackSession::logSync(const std::string& message) const
{
    if (!shared_.logHandler) {
        return;
    }
    shared_.logHandler(std::string(isHost() ? "host " : "replica ") + message);
}

} // namespace syncplayer::sdk
