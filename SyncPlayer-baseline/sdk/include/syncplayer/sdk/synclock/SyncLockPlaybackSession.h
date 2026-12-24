#pragma once

#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <utility>

#include "syncplayer/protocol/WireTypes.h"
#include "syncplayer/sdk/IMaterialPort.h"
#include "syncplayer/sdk/IPlayerPort.h"
#include "syncplayer/sdk/PlaybackSession.h"
#include "syncplayer/sdk/PlayerClient.h"

namespace syncplayer::sdk {

// Sync-Lock 播放会话：基线 PlaybackController 的严格同步实现原样迁移。
// 保留加入追平、快照镜像、到点起播、持续纠偏（500/1000ms 阈值、3 拍确认、
// 40ms 帧微调、EWMA seek 提前量）与播放列表预读；不参与灯光输出。
class SyncLockPlaybackSession final : public IPlaybackSession {
public:
    SyncLockPlaybackSession(PlayerClient& client,
                            IPlayerPort& player,
                            IMaterialPort& material,
                            PlaybackControllerConfig controllerConfig,
                            ClockFn clock,
                            PlaybackSharedState& shared);
    ~SyncLockPlaybackSession() override;

    SyncLockPlaybackSession(const SyncLockPlaybackSession&) = delete;
    SyncLockPlaybackSession& operator=(const SyncLockPlaybackSession&) = delete;

    int syncStrictness() const noexcept override { return 1; }

    void tick() override;
    void onJoined(const protocol::JoinReply& reply) override;
    void onResumed(const protocol::ResumeReply& reply) override;
    void onSnapshot(const protocol::RoomSnapshot& snapshot) override;
    void onPrepare(const protocol::Prepare& prepare) override;
    void onPlaylistUpdate(const protocol::PlaylistUpdate& update) override;
    void onTimecode(const protocol::Timecode& timecode) override;
    void onControl(const protocol::ControlEvent& control) override;
    void onHostCommandResult(const protocol::HostCommandResult& result) override;
    void onPlayerStateChanged(PlayerPortState state,
                              protocol::PositionUs positionUs) override;
    void onPlayerError(const std::string& message) override;
    void onMaterialAcquired(const MaterialAcquireResult& result) override;
    void onDisconnected() override;
    void resetForSessionSwitch() override;

    protocol::Epoch epoch() const noexcept override { return epoch_; }
    protocol::PlaybackId playbackId() const noexcept override { return playbackId_; }
    // 对外暴露协议相位：播完判定需要区分 Playing/Paused 与其它态。
    protocol::Phase phase() const noexcept override;
    protocol::ControlRev appliedControlRev() const noexcept override { return appliedRev_; }
    bool resyncing() const noexcept override { return resyncing_; }
    bool readySent() const noexcept override { return readySent_; }
    bool prepared() const noexcept override { return prepared_; }
    bool playing() const noexcept override { return intendsPlaying(); }
    const std::string& lastError() const noexcept override { return shared_.lastError; }
    const std::string& preparedMaterialHash() const noexcept override
    {
        return preparedHash_;
    }
    const protocol::PlaylistUpdate& playlistUpdate() const noexcept override
    {
        return playlist_;
    }
    std::uint32_t playlistIndex() const noexcept override { return playlistIndex_; }
    protocol::PositionUs hostSamplePositionUs() const noexcept override
    {
        return hostSamplePositionUs_;
    }
    protocol::MonoUs hostSampleMonoUs() const noexcept override { return hostSampleMonoUs_; }
    bool hostSamplePlaying() const noexcept override { return hostSamplePlaying_; }
    protocol::MonoUs hostSampleReceivedUs() const noexcept override
    {
        return hostSampleReceivedUs_;
    }
    protocol::PositionUs hostSampleFramePtsUs() const noexcept override
    {
        return hostSampleFramePtsUs_;
    }
    protocol::MonoUs hostSampleFramePresentServerUs() const noexcept override
    {
        return hostSampleFramePresentServerUs_;
    }
    std::uint64_t hostSamplePresentedFrames() const noexcept override
    {
        return hostSamplePresentedFrames_;
    }
    std::uint64_t hostSampleDroppedFrames() const noexcept override
    {
        return hostSampleDroppedFrames_;
    }
    protocol::MonoUs lastStartPlannedServerUs() const noexcept override
    {
        return lastStartPlannedServerUs_;
    }
    protocol::MonoUs lastStartActualServerUs() const noexcept override
    {
        return lastStartActualServerUs_;
    }
    protocol::MonoUs localToServerUs(protocol::MonoUs localUs) const override
    {
        return toServerUs(localUs);
    }
    std::uint8_t mirrorPlaylistLoop() const noexcept override { return mirrorPlaylistLoop_; }
    bool mirrorAutoPlay() const noexcept override { return mirrorAutoPlay_; }
    bool scheduledStartEnabled() const noexcept override
    {
        return controllerConfig_.scheduledStartEnabled;
    }
    void setScheduledStartEnabled(bool enabled) noexcept override
    {
        controllerConfig_.scheduledStartEnabled = enabled;
    }
    void setAutoPlayAfterPrepare(bool enabled) noexcept override
    {
        autoPlayAfterPrepare_ = enabled;
    }

    bool play() override;
    bool pause() override;
    bool stop() override;
    bool next() override;
    bool previous() override;
    bool setPlaylistLoop(std::uint8_t loopMode) override;
    // 主播静音/音量：本地已应用，这里只发 HostCommand 让服务端转发分播。
    bool setMuted(bool muted) override;
    bool setVolume(int percent) override;

private:
    bool isReplica() const noexcept;
    bool isHost() const noexcept;
    // 所有预期分播都已 Ready（expectedSessions_ 仅含分播）；无分播时恒为真。
    bool replicasReady() const noexcept;
    bool sendHostControl(protocol::CommandType command,
                         bool applyLocally,
                         std::uint64_t value = 0);
    void resetPlaybackTracking();
    // 统一停机入口：快照 Idle 与控制事件 Stop 共用；重复调用安全。
    void stopRound();
    // 轮播切换保留末帧：播完后冻结画面，直到下一项首帧/Playing 或超时无下一项。
    void beginHoldLastFrame();
    void releaseHoldLastFrame();
    bool holdingLastFrame() const noexcept { return holdLastFrameActive_; }
    // 中途加入：按快照加载房间当前素材，就绪后按快照位置追帧起播。
    void beginJoinPlayback(const protocol::RoomSnapshot& snapshot);
    // 提前预热播放列表的下一条素材（文件级），缩短切换素材耗时。
    void preloadNextMaterial();
    void maybeSendReady();
    // 素材尚未下载到本地时会获取失败：按固定间隔重试，避免分播一直不 Ready。
    void requestMaterial();
    void maybeRetryMaterial();
    // 中途加入在 Ready 后起播失败（素材仍在解码/寻址）时按 tick 重试。
    void retryJoinPlayback();
    // 定位到位或超时后清除待定定位，恢复后续纠偏。
    void clearSettledSeek();
    // 中途加入预热/起播失败后的恢复：先原地重开，再删缓存重新获取。
    bool restartJoinPrepare();
    void applyControl(const protocol::ControlEvent& control);
    // 到点起播时刻（服务器单调钟）；返回 0 表示立即起播。
    protocol::MonoUs scheduledStartMonoUs(const protocol::ControlEvent& control) const;
    // 时钟域换算：跨进程绝对时刻统一使用服务器单调钟，本地仅在边界换算。
    protocol::MonoUs serverNowUs() const;
    protocol::MonoUs toServerUs(protocol::MonoUs localUs) const;
    protocol::MonoUs fromServerUs(protocol::MonoUs serverUs) const;
    // 生成服务器域的到点起播时刻；legacy 回退时保持旧本地域行为。
    protocol::MonoUs startAtServerMonoUs(protocol::MonoUs localDelayUs) const;
    // 把服务器域时刻转换成本地域，仅用于内部超时判定。
    protocol::MonoUs trackingLocalUs(protocol::MonoUs startAtUs) const;
    void requestResync();
    // 中途加入尚未起播时，用最新时间码刷新追赶目标与播放/暂停意图。
    void updateJoinTarget(const protocol::Timecode& timecode);
    // 由时间码推算主播此刻的内容位置（帧身份锚定 + 有界外推），
    // 加入追赶与稳态纠偏共用，避免两处公式分叉。
    protocol::PositionUs hostContentPositionUs(const protocol::Timecode& timecode,
                                               std::int64_t serverNowUs) const;
    // 晚加入起播：定位到目标之后最近的关键帧，按主播时钟算好等待时长，到点再起播。
    bool startJoinAtKeyframe(protocol::PositionUs targetPositionUs, bool pauseAfter);
    // 纠偏判定与目标：只按时间轴目标位置回正，不在稳态播放期间对齐关键帧。
    bool driftNeedsSeek(protocol::PositionUs expected, protocol::PositionUs actual) const;
    protocol::PositionUs driftSeekTarget(protocol::PositionUs expected,
                                         protocol::PositionUs actual) const;
    // 把追赶目标按“从计算到起播”的流逝时间前推，补偿加载/定位耗时造成的永久落后。
    protocol::PositionUs projectStartPosition(protocol::PositionUs base) const;
    void updateDrift(const protocol::Timecode& timecode);
    // 状态机收敛后的统一模型 ——
    // 只保留轮次生命周期；"等待 startAt 到点"不再单列状态，由 pendingStart_->scheduled
    // 与适配器 startPending_ 表达。
    enum class RoundPhase {
        Idle,       // 无轮次 / 已停止 / 断开
        Loading,    // 素材获取 + 预热（追赶目标持续投影）
        Ready,      // 已预热、可起播（可能正在等待 startAt 到点）
        Playing,
        Paused,
        Recovering, // 预热/解码失败后的重开、删缓存重下
    };
    // 唯一的一份"待起播"记录，取代 10 个分散布尔/时刻。
    struct PendingStart {
        enum class Source { Control, Snapshot, Timecode, Retry };
        protocol::PositionUs targetUs = 0;      // 起播内容位置
        protocol::MonoUs computedUs = 0;        // 目标计算时刻（本地域）
        bool advance = false;                   // 目标是否随流逝时间前推
        bool pauseAfter = false;                // 到点后立即暂停
        bool startIntent = false;               // 是否已收到“要起播”的意图（Prepare 单独不算）
        bool scheduled = false;                 // 已定位并等待 startAt 到点（适配器持有 startPending_）
        protocol::MonoUs startAtLocalUs = 0;    // 到点时刻（本地域，内部超时用）
        protocol::MonoUs startAtServerUs = 0;   // 到点时刻（服务器域，协议值）
        protocol::PositionUs joinKeyframeUs = 0; // 主播镜像的关键帧兜底
        Source source = Source::Control;
    };
    bool intendsPlaying() const noexcept { return phase_ == RoundPhase::Playing; }
    bool isWaitingStart() const noexcept
    {
        return pendingStart_.has_value() && pendingStart_->scheduled;
    }
    // 显式 Play（主机/分播同一路径）：按 target 起播并记录排程。
    bool startPendingAtTarget(protocol::MonoUs startAtServerUs);
    void logSync(const std::string& message) const;

    PlaybackControllerConfig controllerConfig_;
    IPlayerPort& player_;
    IMaterialPort& material_;
    ClockFn clock_;
    PlayerClient& client_;
    PlaybackSharedState& shared_;

    protocol::Epoch epoch_ = 0;
    // 服务端进程启动标识；变化表示服务端重启，旧排程必须作废。
    protocol::Epoch serverEpoch_ = 0;
    // 回退开关：SYNC_LEGACY_CLOCK_DOMAIN=1 时保持旧时钟域行为。
    bool legacyClockDomain_ = false;
    protocol::PlaybackId playbackId_ = 0;
    // 服务端镜像下来的工具栏状态。
    std::uint8_t mirrorPlaylistLoop_ = 1;
    bool mirrorAutoPlay_ = false;
    // 素材/解码异常时删除缓存并重新获取的次数（同一轮次上限 2 次）。
    int playerErrorRetries_ = 0;
    bool retryBrokenMaterial();
    protocol::ControlRev appliedRev_ = 0;
    // 快照可能先于控制事件把 appliedRev_ 抬高；这里单独记录“已真正执行到播放器”的修订号，
    // 让同修订号的暂停/静音/音量/定位控制事件仍能补应用一次。
    protocol::ControlRev lastAppliedCommandRev_ = 0;
    // 最近一次已下发到播放器的音量/静音，用于快照幂等回放。
    std::uint8_t appliedVolume_ = 100;
    bool appliedMuted_ = false;
    bool resyncing_ = false;
    bool prepared_ = false;
    std::string preparedHash_;
    // 已预热的“下一条”素材哈希：避免同一素材重复预读。
    std::string preloadedHash_;
    // 最近一次成功打开的本地素材路径，用于中途加入失败时原地重开。
    std::string preparedPath_;
    int joinPrepareRetries_ = 0;
    // 预热超时（素材大、热定位解码慢）不删缓存，只按原目标重新预热。
    int joinStallRetries_ = 0;
    // 漂移纠偏限流：该时刻之前不再发起 seek，避免连续 seek 导致画面不刷新。
    protocol::MonoUs driftSeekBlockedUntilUs_ = 0;
    // 上次“帧序号精确定位”的时刻：精确 seek 代价高，按冷却间隔限流。
    protocol::MonoUs lastFrameSeekUs_ = 0;
    // 上次帧序号诊断日志的时刻（1Hz）。
    protocol::MonoUs lastFrameDriftLogUs_ = 0;
    // 连续超阈值的时间码拍数：达到 3 拍才纠偏，过滤时间码抖动造成的周期性 seek。
    int driftStreak_ = 0;
    // 呈现停滞救援：最近一次呈现帧 pts 与该帧开始停滞的时刻。
    protocol::PositionUs stallFramePtsUs_ = 0;
    protocol::MonoUs stallSinceUs_ = 0;
    // 上次时钟微调时的呈现帧 pts：之后再微调仍无前进，说明微调推不动内容，改走精确 seek。
    protocol::PositionUs lastNudgePtsUs_ = 0;
    // 主播帧时长估计（微秒，0=未知）：由连续时间码的 pts 增量 / 呈现帧数增量学习。
    protocol::PositionUs hostFrameDurUs_ = 0;
    // 帧时长估计的上一条时间码采样（用于计算增量）。
    protocol::PlaybackId lastTcPlaybackId_ = 0;
    protocol::PositionUs lastTcFramePtsUs_ = 0;
    std::uint64_t lastTcPresentedFrames_ = 0;
    protocol::PlaybackId pendingReadyPlayback_ = 0;
    std::string pendingReadyHash_;
    bool readySent_ = false;
    // 点选素材后的自动起播意图：加载完成时由主播端发 Play。
    bool autoPlayAfterPrepare_ = false;
    protocol::PlaylistUpdate playlist_;
    std::uint32_t playlistIndex_ = 0;
    // F12 调试面板：最近一条主播时间码采样。
    protocol::PositionUs hostSamplePositionUs_ = 0;
    protocol::MonoUs hostSampleMonoUs_ = 0;
    bool hostSamplePlaying_ = false;
    protocol::MonoUs hostSampleReceivedUs_ = 0;
    protocol::PositionUs hostSampleFramePtsUs_ = 0;
    protocol::MonoUs hostSampleFramePresentServerUs_ = 0;
    std::uint64_t hostSamplePresentedFrames_ = 0;
    std::uint64_t hostSampleDroppedFrames_ = 0;
    // 收到主播时间码的 1Hz 诊断日志节流（确认分播确实在学习主播时钟）。
    protocol::MonoUs lastHostSampleLogUs_ = 0;
    // 上一条已采纳的 Timecode 位置：用于挡住暂停/恢复瞬间的低频脏帧（位置突跳）。
    protocol::PositionUs lastTimecodePositionUs_ = 0;
    std::optional<protocol::PositionUs> pendingSeek_;
    // 纠偏定位的发起时刻：定位到位或超时后清除，避免一次定位失败永久关闭纠偏。
    protocol::MonoUs pendingSeekIssuedUs_ = 0;
    // 定位方向：前跳要求越过目标，回拉要求退到目标，不能用同一套单向判定。
    bool pendingSeekForward_ = false;
    // 本次定位是否已记录耗时（每次 seek 只采样一次）。
    bool pendingSeekLatencyRecorded_ = false;
    // 实测 seek 耗时（EWMA），0 表示尚未测到，回退到配置的 seekLeadUs。
    protocol::MonoUs measuredSeekLatencyUs_ = 0;
    protocol::MonoUs lastTimecodeUs_ = 0;
    std::uint32_t timecodeSeq_ = 0;
    // 素材异步获取。
    std::uint64_t nextMaterialToken_ = 1;
    std::uint64_t materialToken_ = 0;
    bool materialPending_ = false;
    protocol::PlaybackId materialPlayback_ = 0;
    std::string pendingMaterialId_;
    int materialRetries_ = 0;
    protocol::MonoUs materialRetryAtUs_ = 0;
    // 统一待起播记录 + 轮次阶段；所有起播入口只读写这一份。
    std::optional<PendingStart> pendingStart_;
    RoundPhase phase_ = RoundPhase::Idle;
    // 主播首轮起播时校时可能还没完成：短暂等待校时，避免与分播的统一起播时刻错开。
    bool playDeferred_ = false;
    protocol::MonoUs playDeferredUntilUs_ = 0;
    // 实际起播锚点（服务器域）：计划值来自排程，实际值取进入 Playing 的时刻。
    protocol::MonoUs lastStartPlannedServerUs_ = 0;
    protocol::MonoUs lastStartActualServerUs_ = 0;
    // 分播 EOS 后的重加入闸门：同一轮最多一次，避免房间停在片尾时循环重开。
    protocol::PlaybackId endResyncPlaybackId_ = 0;
    // 最近快照的成员集合：主播据此在发 Play 前等待分播全部 Ready。
    // v5.6：改用显式会话标识集合，不再使用位掩码。
    std::set<protocol::Guid> expectedSessions_;
    std::set<protocol::Guid> readySessions_;
    // 掩码对应的轮次：与当前轮次不一致说明快照还没反映新的 Prepare，不能当成就绪。
    protocol::PlaybackId snapshotPlaybackId_ = 0;
    bool endResyncPending_ = false;          // 已发出 EOS 重加入请求，等待快照结果
    protocol::MonoUs lastEndResyncUs_ = 0;   // 兜底重加入的节流时刻
    // 轮播切换保留末帧：自然播完后冻结画面，避免 Stop→Prepare 之间黑屏。
    // 超时仍未下发下一项（列表播到末尾）时释放并回到黑色待机。
    bool holdLastFrameActive_ = false;
    protocol::PlaybackId holdLastFramePlaybackId_ = 0;
    protocol::MonoUs holdLastFrameReleaseUs_ = 0;
    // 主播命令去重与应答跟踪。
    protocol::OperationId nextHostOperationId_ = 1;
    protocol::HostSeq nextHostSeq_ = 1;
    protocol::OperationId lastHostOperationId_ = 0;
};

} // namespace syncplayer::sdk
