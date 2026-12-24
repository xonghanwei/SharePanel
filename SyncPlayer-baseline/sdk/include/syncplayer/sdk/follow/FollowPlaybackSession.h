#pragma once

#include <cstdint>
#include <optional>
#include <string>

#include "syncplayer/protocol/WireTypes.h"
#include "syncplayer/sdk/IMaterialPort.h"
#include "syncplayer/sdk/IPlayerPort.h"
#include "syncplayer/sdk/PlaybackSession.h"
#include "syncplayer/sdk/PlayerClient.h"

namespace syncplayer::sdk {

// Follow 播放会话：Ready 屏障 + Scheduled 统一起播 + 零纠偏 + 灯光回放。
// 位置只由 Scheduled 起点与主播时间码决定，绝不做漂移补偿或中途定位。
class FollowPlaybackSession final : public IPlaybackSession {
public:
    FollowPlaybackSession(PlayerClient& client,
                          IPlayerPort& player,
                          IMaterialPort& material,
                          PlaybackControllerConfig controllerConfig,
                          ClockFn clock,
                          PlaybackSharedState& shared);
    ~FollowPlaybackSession() override;

    FollowPlaybackSession(const FollowPlaybackSession&) = delete;
    FollowPlaybackSession& operator=(const FollowPlaybackSession&) = delete;

    int syncStrictness() const noexcept override { return 0; }

    // 门面确认 Follow 后惰性注入灯光端口；传空指针即解绑。
    void setLightingPorts(ILightingPort* port, ILightingPlayerPort* player);

    void tick() override;
    void onJoined(const protocol::JoinReply& reply) override;
    void onResumed(const protocol::ResumeReply& reply) override;
    void onSnapshot(const protocol::RoomSnapshot& snapshot) override;
    void onPrepare(const protocol::Prepare& prepare) override;
    void onScheduled(const protocol::Scheduled& scheduled) override;
    void onLightingConfig(const protocol::LightingConfig& config) override;
    void onTimecode(const protocol::Timecode& timecode) override;
    void onControl(const protocol::ControlEvent& control) override;
    void onHostCommandResult(const protocol::HostCommandResult& result) override;
    void onPlaylistUpdate(const protocol::PlaylistUpdate& update) override;
    void onPlayerStateChanged(PlayerPortState state,
                              protocol::PositionUs positionUs) override;
    void onPlayerError(const std::string& message) override;
    void onMaterialAcquired(const MaterialAcquireResult& result) override;
    void onDisconnected() override;
    void resetForSessionSwitch() override;

    protocol::Epoch epoch() const noexcept override { return epoch_; }
    protocol::PlaybackId playbackId() const noexcept override { return playbackId_; }
    protocol::ControlRev appliedControlRev() const noexcept override { return appliedRev_; }
    bool resyncing() const noexcept override { return false; }
    bool readySent() const noexcept override { return readySent_; }
    bool prepared() const noexcept override { return prepared_; }
    bool playing() const noexcept override { return playing_; }
    protocol::Phase phase() const noexcept override { return phase_; }
    const std::string& lastError() const noexcept override { return shared_.lastError; }
    const std::string& preparedMaterialHash() const noexcept override
    {
        return preparedHash_;
    }
    const protocol::PlaylistUpdate& playlistUpdate() const noexcept override
    {
        return playlist_;
    }
    protocol::MonoUs localToServerUs(protocol::MonoUs localUs) const override
    {
        return toServerUs(localUs);
    }
    std::uint8_t mirrorPlaylistLoop() const noexcept override { return mirrorPlaylistLoop_; }
    bool mirrorAutoPlay() const noexcept override { return mirrorAutoPlay_; }

    bool play() override;
    bool pause() override;
    bool stop() override;
    bool next() override;
    bool previous() override;
    bool setPlaylistLoop(std::uint8_t loopMode) override;

private:
    bool isReplica() const noexcept;
    bool isHost() const noexcept;
    // 灯光只在接入灯光端口时参与；未接入视为本端不支持灯光。
    bool lightingActive() const noexcept;
    // 由时间码推算主播此刻内容位置（服务器时钟域），仅用于驱动灯光。
    protocol::PositionUs expectedPositionUs(const protocol::Timecode& timecode) const;
    protocol::MonoUs serverNowUs() const;
    protocol::MonoUs toServerUs(protocol::MonoUs localUs) const;
    void stopLighting();
    // 灯光起播统一由 tick 调度：到达 startAtHostMonoUs 才启动。
    void tryStartPendingLighting();
    // 灯光没有独立时钟：位置只由视频时间码推送（Host 与 Replica 同一路径）。
    void syncLighting(protocol::PositionUs positionUs, bool playing);
    void resetPlaybackTracking();
    void requestMaterial();
    void maybeSendReady();
    void applyControl(const protocol::ControlEvent& control);
    bool sendHostControl(protocol::CommandType command,
                         bool applyLocally,
                         std::uint64_t value = 0);
    void logSync(const std::string& message) const;

    PlaybackControllerConfig controllerConfig_;
    IPlayerPort& player_;
    IMaterialPort& material_;
    ClockFn clock_;
    PlayerClient& client_;
    PlaybackSharedState& shared_;

    protocol::Epoch epoch_ = 0;
    protocol::PlaybackId playbackId_ = 0;
    protocol::ControlRev appliedRev_ = 0;
    bool prepared_ = false;
    std::string preparedHash_;
    std::string pendingMaterialId_;
    protocol::PositionUs pendingStartPositionUs_ = 0;
    std::uint64_t nextMaterialToken_ = 1;
    std::uint64_t materialToken_ = 0;
    bool materialPending_ = false;
    protocol::PlaybackId materialPlayback_ = 0;
    bool lightingPrepared_ = false;
    struct PendingLightingStart {
        protocol::PositionUs positionUs = 0;
        protocol::MonoUs startAtHostMonoUs = 0;
    };
    std::optional<PendingLightingStart> pendingLightingStart_;
    protocol::LightingConfig lightingConfig_;
    // 已应用的最新房间配置版本；用于过滤重发/乱序，与会话 epoch 无关。
    protocol::Epoch lightingConfigEpoch_ = 0;
    protocol::PlaybackId pendingReadyPlayback_ = 0;
    std::string pendingReadyHash_;
    bool readySent_ = false;
    bool playing_ = false;
    // 最近一次从服务端快照/控制事件观察到的阶段；仅用于本端决策，不参与同步。
    protocol::Phase phase_ = protocol::Phase::Idle;
    bool stoppedReportPending_ = false;
    protocol::MonoUs lastTimecodeUs_ = 0;
    std::uint32_t timecodeSeq_ = 0;
    std::uint8_t mirrorPlaylistLoop_ = 1;
    bool mirrorAutoPlay_ = false;
    protocol::PlaylistUpdate playlist_;
    protocol::OperationId nextHostOperationId_ = 1;
    protocol::HostSeq nextHostSeq_ = 1;
};

} // namespace syncplayer::sdk
