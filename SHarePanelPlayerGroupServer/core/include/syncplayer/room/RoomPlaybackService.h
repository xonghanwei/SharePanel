#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "syncplayer/room/RoomActor.h"
#include "syncplayer/session/SessionService.h"

namespace syncplayer::lighting {
class LightingAssetStore;
class LightingBindingStore;
struct LightingBinding;
}

namespace syncplayer::room {

// 只读房间状态快照：供服务端管理界面刷新状态栏，不创建房间、不改变同步行为。
struct RoomStatusView {
    RoomId roomId = 0;
    Epoch epoch = 0;
    Phase phase = Phase::Idle;
    PlaybackId playbackId = 0;
    bool playing = false;
    PositionUs positionUs = 0;
    std::uint8_t expectedMask = 0;
    std::uint8_t readyMask = 0;
    std::uint8_t syncStrictness = 1;
};

struct RoomPlaybackMetrics {
    std::uint64_t prepares = 0;
    std::uint64_t prepareRejected = 0;
    std::uint64_t prepareBroadcasts = 0;
    std::uint64_t schedules = 0;
    std::uint64_t scheduleRejected = 0;
    std::uint64_t scheduledBroadcasts = 0;
    std::uint64_t readyAccepted = 0;
    std::uint64_t readyRejected = 0;
    std::uint64_t stoppedAccepted = 0;
    std::uint64_t stoppedRejected = 0;
    std::uint64_t allReadyBroadcasts = 0;
    std::uint64_t controlBroadcasts = 0;
    std::uint64_t prepareTimeouts = 0;
    std::uint64_t autoPlayWaits = 0;
    std::uint64_t loadOnlyPrepares = 0;
    std::uint64_t hostCommands = 0;
    std::uint64_t hostCommandRejected = 0;
    std::uint64_t timecodesForwarded = 0;
    std::uint64_t staleTimecodes = 0;
    std::uint64_t resyncs = 0;
    std::uint64_t stopAborts = 0;
};

using RoomClockFn = std::function<protocol::MonoUs()>;

// 房间播放链路编排：连接 SessionService 与 RoomActor。
// 所有方法必须在同一事件线程串行调用。
class RoomPlaybackService final : public session::IRoomSessionHost {
public:
    explicit RoomPlaybackService(storage::IRoomStateStore& store,
                                 std::size_t dedupCapacity = kDefaultDedupCapacity,
                                 RoomClockFn clock = {});
    ~RoomPlaybackService() override;

    RoomPlaybackService(const RoomPlaybackService&) = delete;
    RoomPlaybackService& operator=(const RoomPlaybackService&) = delete;

    // 必须在任何服务操作前调用一次。
    void attachSessions(session::SessionService& sessions);

    // 服务端本地权威提交入口；Prepare 的 expectedMask 由当前成员掩码覆盖。
    RoomStatus prepare(RoomId roomId, protocol::Prepare prepare);
    RoomStatus schedule(RoomId roomId, protocol::Scheduled scheduled);

    // Follow 主播自动播放：先进入静默等待窗口（房间保持 Idle，分播可继续加入，
    // Host 不改变任何状态），窗口到期后才提交 Prepare（第一个动作=加载素材）。
    RoomStatus prepareFollowAutoPlay(RoomId roomId, protocol::Prepare prepare);

    // 上一个/下一个素材切换（所有模式）：只加载不起播。
    // Prepare + 等待分播 Ready 收齐后停在 Preparing（各端显示新素材首帧），
    // Follow 需要再显式调用 startLoaded()；Sync-Lock 仍由 Host Play 起播。
    RoomStatus prepareLoadOnly(RoomId roomId, protocol::Prepare prepare);
    RoomStatus startLoaded(RoomId roomId);
    void setFollowAutoPlayJoinWindowUs(protocol::MonoUs microseconds) noexcept
    {
        followAutoPlayJoinWindowUs_ = microseconds;
    }

    // Follow 自动起播参数（仅 syncStrictness=0 生效）。
    // joinWindowUs：Prepare 后无任何分播时，等待分播加入的时长，超时才允许主播单独起播。
    // startLeadUs：统一起播时刻相对调度时刻的预留量（所有端同一个 startAtHostMonoUs）。
    void setFollowJoinWindowUs(protocol::MonoUs microseconds) noexcept
    {
        followJoinWindowUs_ = microseconds;
    }
    void setFollowStartLeadUs(protocol::MonoUs microseconds) noexcept
    {
        followStartLeadUs_ = microseconds;
    }
    // Follow 下分播加载素材（Prepare→Ready）的超时；超时直接踢出房间，避免卡死阻塞起播。
    void setReplicaPrepareTimeoutUs(protocol::MonoUs microseconds) noexcept
    {
        replicaPrepareTimeoutUs_ = microseconds;
    }

    RoomPlaybackMetrics metrics() const noexcept { return metrics_; }

    // 已加载房间的只读状态列表（按 roomId 升序）；不会懒创建房间。
    std::vector<RoomStatusView> roomStatusViews() const;

    // 房间级 Art-Net 输出配置；与 RoomState 解耦，不下发状态快照。
    // epoch=0 为进程内清除 API：本地删除后以自增版本的空配置重下发（不把 0 写到线上）。
    // 配置变更时向已绑定成员重发。
    void setLightingConfig(RoomId roomId, protocol::LightingConfig config);

    // 房间配置持久化：通常为 <data_root>/lighting/room-config.json。
    // 文件不存在视为空配置；路径为空时仅内存。返回 false 时 detail 给出原因。
    bool loadLightingConfigs(std::string path, std::string* detail = nullptr);

    // 当前内存中的房间配置（含清除后的空目标配置）。
    const std::map<RoomId, protocol::LightingConfig>& lightingConfigs() const noexcept
    {
        return lightingConfigs_;
    }

    // 素材 ↔ 灯光绑定表。Prepare 未显式携带 lightingId 时，
    // 按 materialId + materialHash 解析绑定并填入灯光字段。
    // 调用方需保证 store 的生命周期覆盖本服务。
    void attachLightingBindings(const lighting::LightingBindingStore& bindings)
    {
        lightingBindings_ = &bindings;
    }

    // 灯光素材仓库：Prepare 前校验 lightingId 对应文件存在且哈希一致。
    // 未接入时跳过校验（保持旧行为）；调用方需保证生命周期覆盖本服务。
    void attachLightingAssets(const lighting::LightingAssetStore& assets)
    {
        lightingAssets_ = &assets;
    }

    // IRoomSessionHost
    bool isLeader(RoomId roomId) const override;
    Epoch epoch(RoomId roomId) const override;
    protocol::RoomSnapshot snapshot(RoomId roomId) const override;
    bool addReplica(RoomId roomId, SessionId sessionId) override;
    bool removeReplica(RoomId roomId, SessionId sessionId) override;
    bool removeHost(RoomId roomId) override;
    void onSessionMessage(RoomId roomId,
                          protocol::Role role,
                          SessionId sessionId,
                          const protocol::Message& message) override;
    void onSessionBound(RoomId roomId, protocol::Role role, SessionId sessionId) override;
    void onTick(protocol::MonoUs nowMonoUs) override;

private:
    class Publisher final : public IRoomPublisher {
    public:
        Publisher(RoomPlaybackService& service, RoomId roomId)
            : service_(service)
            , roomId_(roomId)
        {
        }

        void publishCommitted(const RoomState& state) override
        {
            service_.onCommitted(roomId_, state);
        }

        void publishEvent(const RoomEvent& event) override
        {
            service_.onEvent(roomId_, event);
        }

        void publishControl(const protocol::ControlEvent& control) override
        {
            service_.onControl(roomId_, control);
        }

    private:
        RoomPlaybackService& service_;
        RoomId roomId_;
    };

    struct RoomRuntime {
        RoomRuntime(RoomPlaybackService& service, RoomId roomId)
            : roomId(roomId)
            , publisher(service, roomId)
        {
        }

        RoomId roomId;
        Publisher publisher;
        std::unique_ptr<RoomActor> actor;
        std::uint8_t memberMask = 0;
        RoomState lastPublished;
        bool hasPublished = false;
        Epoch timecodeEpoch = 0;
        PlaybackId timecodePlaybackId = 0;
        std::uint32_t timecodeSeq = 0;
        // Follow 自动起播：Host 是否已上报 Ready；无分播时的等待截止时刻。
        bool hostReady = false;
        protocol::MonoUs autoStartDeadlineUs = 0;
        // 每个分播位的 Ready 回执截止时刻；0 表示无需等待（已 Ready 或不在房间）。
        std::array<protocol::MonoUs, protocol::kMaxReplicaSessionId + 1> replicaPrepareDeadlineUs{};
        // Follow 自动播放的待提交 Prepare：静默等待窗口到期后才真正提交。
        bool hasPendingAutoPrepare = false;
        protocol::Prepare pendingAutoPrepare;
        protocol::MonoUs autoPrepareDeadlineUs = 0;
        // 只加载不起播：Ready 收齐后不自动 Scheduled，停在 Preparing 显示首帧。
        bool loadOnlyPlayback = false;
    };

    RoomRuntime& ensureRoom(RoomId roomId) const;
    RoomRuntime* findRoom(RoomId roomId) const;
    protocol::Prepare resolveLightingBinding(
        protocol::Prepare prepare,
        const lighting::LightingBinding** binding = nullptr) const;
    RoomStatus validateLightingAsset(
        protocol::Prepare& prepare,
        const lighting::LightingBinding* binding = nullptr) const;

    void onCommitted(RoomId roomId, const RoomState& state);
    void onEvent(RoomId roomId, const RoomEvent& event);
    void onControl(RoomId roomId, const protocol::ControlEvent& control);
    void sendPrepare(RoomId roomId, protocol::Role role, SessionId sessionId);
    void sendLightingConfig(RoomId roomId, protocol::Role role, SessionId sessionId);
    void broadcastLightingConfig(RoomId roomId, const protocol::LightingConfig& config);
    void persistLightingConfigs() const;
    void handleReady(RoomId roomId, SessionId sessionId, const protocol::Ready& ready);
    void handleHostReady(RoomId roomId, const protocol::Ready& ready);
    // Follow 模式统一起播判定：Host + 所有分播 Ready，且（无分播时）加入窗口已过期。
    void maybeAutoStart(RoomId roomId, protocol::MonoUs nowMonoUs);
    // Follow 下分播 Ready 超时：直接踢出房间，解除起播阻塞。
    void checkPrepareTimeouts(RoomId roomId, protocol::MonoUs nowMonoUs);
    void handleStopped(RoomId roomId,
                       protocol::Role role,
                       SessionId sessionId,
                       const protocol::Stopped& stopped);
    void handleHostCommand(RoomId roomId, const protocol::HostCommand& command);
    void handleHostSnapshot(RoomId roomId, const protocol::HostPlaybackSnapshot& snapshot);
    void handleTimecode(RoomId roomId, const protocol::Timecode& timecode);
    void handleResync(RoomId roomId, protocol::Role role, SessionId sessionId);
    void sendError(RoomId roomId,
                   protocol::Role role,
                   SessionId sessionId,
                   protocol::ErrorCode code,
                   const char* detail);

    storage::IRoomStateStore& store_;
    std::size_t dedupCapacity_;
    RoomClockFn clock_;
    protocol::MonoUs followJoinWindowUs_ = 3'000'000;
    protocol::MonoUs followStartLeadUs_ = 100'000;
    protocol::MonoUs replicaPrepareTimeoutUs_ = 10'000'000;
    protocol::MonoUs followAutoPlayJoinWindowUs_ = 30'000'000;
    session::SessionService* sessions_ = nullptr;
    mutable std::map<RoomId, std::unique_ptr<RoomRuntime>> rooms_;
    std::map<RoomId, protocol::LightingConfig> lightingConfigs_;
    std::string lightingConfigPath_;
    const lighting::LightingBindingStore* lightingBindings_ = nullptr;
    const lighting::LightingAssetStore* lightingAssets_ = nullptr;
    RoomPlaybackMetrics metrics_;
};

} // namespace syncplayer::room
