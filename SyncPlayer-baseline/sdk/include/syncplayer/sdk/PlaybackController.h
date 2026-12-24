#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>

#include "syncplayer/protocol/WireTypes.h"
#include "syncplayer/sdk/IMaterialPort.h"
#include "syncplayer/sdk/IPlayerPort.h"
#include "syncplayer/sdk/PlaybackSession.h"
#include "syncplayer/sdk/PlayerClient.h"

namespace syncplayer::sdk {

class SyncLockPlaybackSession;
class FollowPlaybackSession;

// 播放门面：持有连接与素材分发，把播放事件按 Prepare.syncStrictness 分派给
// SyncLockPlaybackSession 或 FollowPlaybackSession。运行期不再有模式分支。
// 所有方法要求在同一事件线程串行调用。
class PlaybackController final : public IPlayerClientListener,
                                 public IPlayerPortListener,
                                 public IMaterialPortListener {
public:
    PlaybackController(PlayerClientConfig clientConfig,
                       IPlayerPort& player,
                       IMaterialPort& material,
                       PlaybackControllerConfig controllerConfig = {},
                       ClockFn clock = {});
    ~PlaybackController() override;

    PlaybackController(const PlaybackController&) = delete;
    PlaybackController& operator=(const PlaybackController&) = delete;

    void attachTransport(IClientTransport& transport);
    // join=false 只建链（Connected），用于被踢后的重连。
    bool connect(bool join = true);
    // 从 Connected 进入房间（手动重新进房）。
    bool joinNow();
    void disconnect();
    // 主播按 timecodeIntervalUs 周期调用；非主播或未播放时为空操作。
    void tick();

    PlayerClient& client() noexcept { return client_; }
    const PlayerClient& client() const noexcept { return client_; }

    // 惰性注入灯光端口：上层在确认 Follow 后调用；传空指针即解绑。
    // 同步更新门面配置与 Follow 会话，Sync-Lock 会话不持有灯光引用。
    void bindLighting(ILightingPort* port, ILightingPlayerPort* player);

    protocol::Epoch epoch() const noexcept { return active_->epoch(); }
    protocol::PlaybackId playbackId() const noexcept { return active_->playbackId(); }
    // 当前会话模式：0=Follow，1=Sync-Lock。未收到首个 Prepare 前按默认 Sync-Lock 返回。
    int syncStrictness() const noexcept { return active_->syncStrictness(); }
    protocol::ControlRev appliedControlRev() const noexcept
    {
        return active_->appliedControlRev();
    }
    bool resyncing() const noexcept { return active_->resyncing(); }
    bool readySent() const noexcept { return active_->readySent(); }
    // 当前轮次素材是否已加载完成（播放器 Ready，可起播）。
    bool prepared() const noexcept { return active_->prepared(); }
    bool playing() const noexcept { return active_->playing(); }
    protocol::Phase phase() const noexcept { return active_->phase(); }
    // 当前轮次已加载完成的素材哈希；未就绪时为空。
    const std::string& preparedMaterialHash() const noexcept
    {
        return active_->preparedMaterialHash();
    }
    // 到点起播开关：效果不佳时可随时关掉，回到"收到 Play 即起播"。
    void setScheduledStartEnabled(bool enabled) noexcept
    {
        active_->setScheduledStartEnabled(enabled);
    }
    bool scheduledStartEnabled() const noexcept
    {
        return active_->scheduledStartEnabled();
    }
    // 服务端下发的最新有序播放列表与当前游标。
    const protocol::PlaylistUpdate& playlistUpdate() const noexcept
    {
        return active_->playlistUpdate();
    }
    std::uint32_t playlistIndex() const noexcept { return active_->playlistIndex(); }

    // 调试面板：最近一次收到的主播时间码（位置/主播时钟/是否播放）及本地收到时刻。
    protocol::PositionUs hostSamplePositionUs() const noexcept
    {
        return active_->hostSamplePositionUs();
    }
    protocol::MonoUs hostSampleMonoUs() const noexcept { return active_->hostSampleMonoUs(); }
    bool hostSamplePlaying() const noexcept { return active_->hostSamplePlaying(); }
    protocol::MonoUs hostSampleReceivedUs() const noexcept
    {
        return active_->hostSampleReceivedUs();
    }
    // 主播最近实际呈现帧：PTS（内容身份）、呈现时刻（服务器域）与累计计数。
    protocol::PositionUs hostSampleFramePtsUs() const noexcept
    {
        return active_->hostSampleFramePtsUs();
    }
    protocol::MonoUs hostSampleFramePresentServerUs() const noexcept
    {
        return active_->hostSampleFramePresentServerUs();
    }
    std::uint64_t hostSamplePresentedFrames() const noexcept
    {
        return active_->hostSamplePresentedFrames();
    }
    std::uint64_t hostSampleDroppedFrames() const noexcept
    {
        return active_->hostSampleDroppedFrames();
    }
    // 同步日志出口（由 PlayerRuntime 注入）；未注入时静默。
    void setLogHandler(std::function<void(const std::string&)> handler)
    {
        shared_.logHandler = std::move(handler);
    }
    // 最近一次实际起播的锚点：计划时刻与实际进入播放时刻（服务器域），供 F12 显示锚点差。
    protocol::MonoUs lastStartPlannedServerUs() const noexcept
    {
        return active_->lastStartPlannedServerUs();
    }
    protocol::MonoUs lastStartActualServerUs() const noexcept
    {
        return active_->lastStartActualServerUs();
    }
    // 本地单调钟 → 服务器域的公开换算（F12/日志用）。
    protocol::MonoUs localToServerUs(protocol::MonoUs localUs) const
    {
        return active_->localToServerUs(localUs);
    }
    const std::string& lastError() const noexcept { return shared_.lastError; }
    // 服务端镜像下来的主播工具栏状态（加入快照时一次下发）。
    std::uint8_t mirrorPlaylistLoop() const noexcept { return active_->mirrorPlaylistLoop(); }
    bool mirrorAutoPlay() const noexcept { return active_->mirrorAutoPlay(); }

    // 主播端播放控制：经 HostCommand 提交，并在本地即时生效。
    bool play() { return active_->play(); }
    bool pause() { return active_->pause(); }
    bool stop() { return active_->stop(); }
    bool next() { return active_->next(); }
    bool previous() { return active_->previous(); }
    // 主播静音/音量：本地已应用，经会话发 HostCommand 同步到分播。
    bool setMuted(bool muted) { return active_->setMuted(muted); }
    bool setVolume(int percent) { return active_->setVolume(percent); }
    // 本端定位/倍速：直接转发播放端口，不改会话裁决逻辑，也不新增协议消息。
    bool seekTo(protocol::PositionUs positionUs) { return player_.seek(positionUs); }
    // 逐帧步进（仅暂停态）：直接转发播放端口，不参与同步协议。
    bool stepFrameForward() { return player_.stepFrameForward(); }
    bool stepFrameBackward() { return player_.stepFrameBackward(); }
    bool setRate(double rate) { return player_.setRate(rate); }
    bool setPlaylistLoop(std::uint8_t loopMode)
    {
        return active_->setPlaylistLoop(loopMode);
    }
    // 主播点选素材/下一个后：本轮加载完成时自动提交一次 Play。
    void setAutoPlayAfterPrepare(bool enabled) noexcept
    {
        active_->setAutoPlayAfterPrepare(enabled);
    }

    // 加入/恢复被拒（如房间已被其他主播占用）时回调，供界面提示并停止重连。
    void setJoinRejectedHandler(std::function<void(protocol::JoinResultCode)> handler)
    {
        shared_.joinRejectedHandler = std::move(handler);
    }

    // 进房准入：文件未就绪时挂起 Prepare，避免带缺文件起播。
    // 默认开启；客户端两阶段进房在文件同步期间显式关闭，就绪后再打开。
    void setAdmissionOpen(bool open);
    bool admissionOpen() const noexcept { return admissionOpen_; }

    // 服务端远程设置本端音量（逐端，v5.1）。
    void setPortVolumeHandler(std::function<void(int, bool)> handler)
    {
        shared_.portVolumeHandler = std::move(handler);
    }

    // 服务端手动触发的灯光复位（逐端，v5.4）：本层只转发给灯光 SDK。
    void setLightingResetHandler(std::function<void()> handler)
    {
        shared_.lightingResetHandler = std::move(handler);
    }

    // 服务端灯光库明细（v5.2）：用于播放器端只读展示。
    void setLightingLibraryHandler(
        std::function<void(const protocol::LightingLibrary&)> handler)
    {
        shared_.lightingLibraryHandler = std::move(handler);
    }

    // 服务端踢出通知（v5.3）：上层停止自动进房并按节奏重连。
    void setKickedHandler(std::function<void(std::uint8_t)> handler)
    {
        shared_.kickedHandler = std::move(handler);
    }

    // IPlayerClientListener
    void onJoined(const protocol::JoinReply& reply) override;
    void onResumed(const protocol::ResumeReply& reply) override;
    void onJoinRejected(protocol::JoinResultCode code) override;
    void onResumeRejected(protocol::JoinResultCode code) override;
    void onSnapshot(const protocol::RoomSnapshot& snapshot) override;
    void onPrepare(const protocol::Prepare& prepare) override;
    void onScheduled(const protocol::Scheduled& scheduled) override;
    void onLightingConfig(const protocol::LightingConfig& config) override;
    void onPlaylistUpdate(const protocol::PlaylistUpdate& update) override;
    void onTimecode(const protocol::Timecode& timecode) override;
    void onControl(const protocol::ControlEvent& control) override;
    void onHostCommandResult(const protocol::HostCommandResult& result) override;
    // 播完通知回执（v5.5）：匹配当前 pending 后停止重发。
    void onPlaybackFinishedAck(const protocol::PlaybackFinishedAck& ack) override;
    void onMaterialData(const protocol::MaterialData& data) override;
    void onMaterialList(const protocol::MaterialList& list) override;
    void onMaterialListChanged(const protocol::MaterialListChanged& changed) override;
    void onMaterialOperationResult(const protocol::MaterialOperationResult& result) override;
    void onSetPortVolume(const protocol::SetPortVolume& volume) override;
    void onLightingLibrary(const protocol::LightingLibrary& library) override;
    void onLightingResetToInitialState() override;
    void onKicked(std::uint8_t reason) override;
    void onDisconnected(bool peerClosed) override;
    void onError(protocol::ErrorCode code, const std::string& message) override;

    // IPlayerPortListener
    void onPlayerStateChanged(PlayerPortState state,
                              protocol::PositionUs positionUs) override;
    void onPlayerError(const std::string& message) override;

    // IMaterialPortListener
    void onMaterialAcquired(const MaterialAcquireResult& result) override;

private:
    // 播完通知发送状态机：同一时刻只允许一条在途通知，且只由本状态机推进发送。
    // Idle -> Pending -> AwaitingAck -> (Acked | Cancelled | TimedOut)
    //                      ^  |-> Suspended ->（重连）-> AwaitingAck
    enum class FinishState : std::uint8_t {
        Idle = 0,
        Pending = 1,
        AwaitingAck = 2,
        Suspended = 3,
        Acked = 4,
        Cancelled = 5,
        TimedOut = 6,
    };

    // v5.5 播完通知：主播自然播完后发 PlaybackFinished，未收到回执按间隔重发。
    void maybeStartPlaybackFinished(PlayerPortState previous,
                                     PlayerPortState current,
                                     protocol::PositionUs positionUs);
    void pumpPlaybackFinished();
    void cancelPlaybackFinished(const char* reason);
    void setFinishState(FinishState next, const char* reason);

    PlaybackControllerConfig controllerConfig_;
    IPlayerPort& player_;
    IMaterialPort& material_;
    ClockFn clock_;
    PlaybackSharedState shared_;
    PlayerClient client_;
    std::unique_ptr<SyncLockPlaybackSession> syncLock_;
    std::unique_ptr<FollowPlaybackSession> follow_;
    IPlaybackSession* active_ = nullptr;
    std::optional<protocol::JoinReply> lastJoin_;
    std::optional<protocol::ResumeReply> lastResume_;
    // 进房准入开关与挂起的首个 Prepare（文件同步完成后重放）。
    bool admissionOpen_ = true;
    std::optional<protocol::Prepare> deferredPrepare_;

    PlayerPortState lastPlayerState_ = PlayerPortState::Idle;
    FinishState finishState_ = FinishState::Idle;
    // 当前在途通知的轮次身份；状态非 Idle/Pending 时唯一有效。
    protocol::Epoch finishEpoch_ = 0;
    protocol::PlaybackId finishPlaybackId_ = 0;
    protocol::ControlRev finishControlRev_ = 0;
    protocol::PositionUs finishPositionUs_ = 0;
    std::uint8_t finishAttempt_ = 0;
    std::uint8_t finishCause_ = 0;
    protocol::MonoUs finishNextAttemptUs_ = 0;
};

} // namespace syncplayer::sdk
