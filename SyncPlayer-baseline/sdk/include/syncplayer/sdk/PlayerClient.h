#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>

#include "syncplayer/protocol/WireCodec.h"
#include "syncplayer/protocol/WireTypes.h"
#include "syncplayer/sdk/ClientTransport.h"

namespace syncplayer::sdk {

enum class ClientState {
    Idle,
    Connecting,
    Handshaking,
    // 传输已连通但尚未进房：被管理端踢出后重连停在该状态，等待用户/主播重新进房。
    Connected,
    Ready,
    Closing,
    Closed,
};

const char* clientStateName(ClientState state) noexcept;

struct PlayerClientConfig {
    protocol::RoomId roomId = 0;
    protocol::Role role = protocol::Role::Replica;
    std::string mac;
    std::string name;
    // 上次 Join/Resume 得到的凭证；非 0 时下次连接直接 Resume。
    protocol::Token token = 0;
    protocol::Guid sessionId{};
    // 房内槽位（v5.6）：服务端在 Join/Resume 回包中下发；与会话 id 解耦。
    std::uint8_t slot = protocol::kUnassignedSlot;
    protocol::Epoch lastEpoch = 0;
    protocol::ControlRev lastControlRev = 0;
    // v5.10：本端配置 JSON；非空时随 JoinRequest 上报服务端，供状态接口展示。
    std::string configJson;
};

class IPlayerClientListener {
public:
    virtual ~IPlayerClientListener() = default;

    virtual void onStateChanged(ClientState) {}
    virtual void onJoined(const protocol::JoinReply&) {}
    virtual void onResumed(const protocol::ResumeReply&) {}
    virtual void onJoinRejected(protocol::JoinResultCode) {}
    virtual void onResumeRejected(protocol::JoinResultCode) {}
    virtual void onSnapshot(const protocol::RoomSnapshot&) {}
    virtual void onPrepare(const protocol::Prepare&) {}
    virtual void onPlaylistUpdate(const protocol::PlaylistUpdate&) {}
    virtual void onTimecode(const protocol::Timecode&) {}
    virtual void onControl(const protocol::ControlEvent&) {}
    // v4.1 Follow / 灯光下行消息。
    virtual void onLightingConfig(const protocol::LightingConfig&) {}
    virtual void onAllReady(const protocol::AllReady&) {}
    virtual void onScheduled(const protocol::Scheduled&) {}
    virtual void onHostCommandResult(const protocol::HostCommandResult&) {}
    // 播完通知回执（v5.5）：主播据此停止重发。
    virtual void onPlaybackFinishedAck(const protocol::PlaybackFinishedAck&) {}
    virtual void onMaterialData(const protocol::MaterialData&) {}
    virtual void onMaterialList(const protocol::MaterialList&) {}
    virtual void onMaterialListChanged(const protocol::MaterialListChanged&) {}
    virtual void onMaterialOperationResult(const protocol::MaterialOperationResult&) {}
    // 服务端逐端音量下发（v5.1）。
    virtual void onSetPortVolume(const protocol::SetPortVolume&) {}
    // 灯光库明细（v5.2，只读）。
    virtual void onLightingLibrary(const protocol::LightingLibrary&) {}
    virtual void onRedirect(const protocol::Redirect&) {}
    virtual void onError(protocol::ErrorCode code, const std::string& message)
    {
        (void)code;
        (void)message;
    }
    virtual void onLeaveResult(protocol::LeaveResultCode) {}
    virtual void onDisconnected(bool peerClosed) { (void)peerClosed; }
    // 管理端踢出通知（v5.3）：客户端应重连但不自动进房。
    virtual void onKicked(std::uint8_t reason) { (void)reason; }
    // 服务端手动触发灯光复位（v5.4）：本层只转发，复位语义由灯光 SDK 决定。
    virtual void onLightingResetToInitialState() {}
    virtual void onClockSynced(std::int64_t offsetUs, std::uint64_t rttUs)
    {
        (void)offsetUs;
        (void)rttUs;
    }
};

using ClockFn = std::function<protocol::MonoUs()>;

// 播放器端会话：加入/恢复/离开、心跳应答、校时与下行消息分发。
// 所有方法要求在同一事件线程串行调用。
class PlayerClient final : public IClientTransportSink {
public:
    PlayerClient(PlayerClientConfig config,
                 IPlayerClientListener& listener,
                 ClockFn clock = {});
    ~PlayerClient() override;

    PlayerClient(const PlayerClient&) = delete;
    PlayerClient& operator=(const PlayerClient&) = delete;

    // 传输对象由调用方持有，生命周期必须覆盖 PlayerClient 的绑定期间。
    void attachTransport(IClientTransport& transport);
    // join=false 时只建立传输连接（停在 Connected），不发送 Join/Resume。
    bool connect(bool join = true);
    // 从 Connected 进入房间：发送 Join/Resume；其他状态返回 false。
    bool joinNow();
    // 已认证时发送 LeaveRequest 并等待 LeaveReply；否则直接关闭传输。
    void disconnect();
    void abort();

    ClientState state() const noexcept { return state_; }
    bool isReady() const noexcept { return state_ == ClientState::Ready; }
    const PlayerClientConfig& config() const noexcept { return config_; }
    // v5.8：本端实例 GUID（进程内唯一，重连不换）。
    const protocol::Guid& endpointGuid() const noexcept { return endpointGuid_; }
    protocol::Token token() const noexcept { return config_.token; }
    const protocol::Guid& sessionId() const noexcept { return config_.sessionId; }
    std::uint8_t slot() const noexcept { return config_.slot; }
    protocol::Epoch epoch() const noexcept { return config_.lastEpoch; }
    protocol::ControlRev lastControlRev() const noexcept { return config_.lastControlRev; }
    // 控制器回写实际已应用的控制修订，避免 Resume/Resync 虚报。
    void setLastControlRev(protocol::ControlRev rev) noexcept { config_.lastControlRev = rev; }
    // 切换目标房间（下一次 Join 使用）；调用方负责先断开当前连接。
    // 清空上一房的快照与时间码，避免把旧素材/进度带进目标房。
    void setRoomId(protocol::RoomId roomId) noexcept
    {
        config_.roomId = roomId;
        config_.token = 0;
        config_.sessionId = protocol::kNullGuid;
        config_.slot = protocol::kUnassignedSlot;
        snapshot_.reset();
        timecode_.reset();
    }
    const std::optional<protocol::RoomSnapshot>& snapshot() const noexcept { return snapshot_; }
    const std::optional<protocol::Timecode>& lastTimecode() const noexcept { return timecode_; }

    bool requestClockSync();
    bool clockSynced() const noexcept { return clockSynced_; }
    std::int64_t clockOffsetUs() const noexcept { return clockOffsetUs_; }
    std::uint64_t clockRttUs() const noexcept { return clockRttUs_; }
    // 服务端最近一帧的协议次版本：用于判断逐端音量等新特性是否可用。
    std::uint8_t peerVersionMinor() const noexcept { return peerVersionMinor_; }

    bool sendReady(const protocol::Ready& ready);
    // Follow EOF 回执：服务端据此收齐 Stopped 屏障。
    bool sendStopped(const protocol::Stopped& stopped);
    bool sendHostCommand(const protocol::HostCommand& command);
    bool sendHostPlaybackSnapshot(const protocol::HostPlaybackSnapshot& snapshot);
    // 主播播完通知（v5.5）：仅主播可用；服务端回 PlaybackFinishedAck。
    bool sendPlaybackFinished(const protocol::PlaybackFinished& message);
    bool sendMaterialBegin(const protocol::MaterialBegin& begin);
    bool sendMaterialChunk(const protocol::MaterialChunk& chunk);
    bool sendMaterialEnd(const protocol::MaterialEnd& end);
    bool sendMaterialRequest(const protocol::MaterialRequest& request);
    bool sendMaterialRequest(const std::string& sha256,
                             std::uint64_t offset,
                             std::uint32_t maxBytes);
    bool sendMaterialListRequest(std::uint32_t offset);
    bool sendMaterialDelete(const std::string& sha256);
    bool sendMaterialSelect(
        const std::string& sha256,
        std::uint8_t kind = 0,
        std::uint32_t playlistIndex = protocol::MaterialSelect::kInvalidPlaylistIndex);
    bool sendMaterialCancel(const std::string& sha256);
    bool sendTimecode(const protocol::Timecode& timecode);
    bool sendResyncRequest();
    // 逐端音量回执：把本地实际生效的音量/静音上报给服务端。
    bool sendPortVolumeReport(std::uint8_t volume, bool muted);
    // 原始消息透传：调用方负责填充 auth 与字段。
    bool send(const protocol::Message& message);

    void onTransportConnected() override;
    void onTransportBytes(protocol::ByteView data) override;
    void onTransportClosed(bool peerClosed) override;

private:
    bool sendMessage(const protocol::Message& message);
    void handleMessage(const protocol::Message& message);
    // 通用规则：凡管家发给主播的消息，主播收到立即回一条带轮次的 HostAck。
    void maybeAckHostMessage(const protocol::Message& message);
    void handleJoinReply(const protocol::JoinReply& reply);
    void handleResumeReply(const protocol::ResumeReply& reply);
    void handleLeaveReply(const protocol::LeaveReply& reply);
    void handleHeartbeatQuery(const protocol::HeartbeatQuery& query);
    void handleClockSyncReply(const protocol::ClockSyncReply& reply);
    void handleError(const protocol::ErrorReply& error);
    void beginHandshake();
    void rejectHandshake();
    void setState(ClientState state);
    protocol::AuthBlock authBlock() const;
    bool canSend() const noexcept;

    PlayerClientConfig config_;
    IPlayerClientListener& listener_;
    ClockFn clock_;
    // v5.8：本端实例 GUID，构造时生成，随 JoinRequest 上报。
    protocol::Guid endpointGuid_ = protocol::newGuid();
    IClientTransport* transport_ = nullptr;
    protocol::FrameDecoder decoder_;
    ClientState state_ = ClientState::Idle;
    // 本次连接是否在握手阶段自动进房；被踢后重连置为 false。
    bool joinRequested_ = true;
    // v5.6/E2E：Resume 被拒后保留旧会话 id，下一次 Join 带上它以便切房沿用同一 id。
    protocol::Guid reuseSessionId_{};
    std::optional<protocol::RoomSnapshot> snapshot_;
    std::optional<protocol::Timecode> timecode_;
    protocol::MonoUs pendingClockT0_ = 0;
    bool clockSynced_ = false;
    std::int64_t clockOffsetUs_ = 0;
    std::uint64_t clockRttUs_ = 0;
    // 当前已采纳 offset 对应的样本 RTT：出现明显更优链路样本时可直接采纳新 offset，
    // 避免拥塞期首次同步的偏差只能以 1ms/次缓慢修正。
    std::uint64_t clockAppliedRttUs_ = 0;
    // 服务端协议次版本（来自最近一次下行帧头），用于新特性能力协商。
    std::uint8_t peerVersionMinor_ = 0;
    // 校时滤波：最近 8 个样本中取 RTT 最小者的 offset，并对 offset 变化做限速，
    // 避免单样本抖动直接进入起播时刻与纠偏目标。
    static constexpr int kClockSampleCapacity = 8;
    std::int64_t clockSampleOffsetUs_[kClockSampleCapacity] = {};
    std::uint64_t clockSampleRttUs_[kClockSampleCapacity] = {};
    int clockSampleCount_ = 0;
    int clockSampleNext_ = 0;
};

} // namespace syncplayer::sdk
