#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <type_traits>
#include <variant>
#include <vector>

#include "syncplayer/protocol/WireCodec.h"
#include "syncplayer/protocol/WireTypes.h"

namespace syncplayer::servercatalog {

// Follow 动态轮间缓冲：主播本轮加载完成后再等 1s。
inline constexpr protocol::MonoUs kDynamicInterRoundBufferUs = 1'000'000;

// 房间管理者的运行模式：P0 只允许 Observe，其余模式在后续阶段启用。
enum class RoomManagerMode : std::uint8_t {
    Observe = 0,
    ShadowCompare = 1,
    Takeover = 2,
};

// 收尾原因：由传输/路由层产生，房间层只消费，不反向依赖 transport。
enum class TeardownReason : std::uint8_t {
    NormalClose = 0,
    HeartbeatTimeout = 1,
    Kicked = 2,
    ProtocolError = 3,
    ServerShutdown = 4,
};

// 路由层交给房间层的会话身份快照；不依赖 transport::ConnectionIdentity。
struct SessionRef {
    protocol::RoomId roomId = 0;
    protocol::Role role = protocol::Role::Replica;
    protocol::Guid sessionId{};
    // v5.9：客户端上报的实例 GUID（JoinRequest.endpointGuid），由会话层随绑定传入。
    protocol::Guid endpointGuid{};
    // v5.6：管家分配的房内槽位；与会话 id 解耦，仅用于容量计数与展示。
    std::uint8_t slot = protocol::kUnassignedSlot;
    std::uint64_t connectionId = 0;
    std::uint64_t generation = 0;
    bool authenticated = false;
};

// 消息种类：房间层按种类分发，不按角色做业务分支。
enum class MessageClass : std::uint8_t {
    Routing = 0,     // 握手/时钟等，属于路由层
    Connection = 1,  // 心跳等，属于传输层
    RoomLevel = 2,   // 素材/文件/音量/灯光等房间级域
    RoleBound = 3,   // 需要交给对应角色实现处理
    Unknown = 4,
};

inline MessageClass classifyMessage(protocol::MessageType type) noexcept
{
    using protocol::MessageType;
    switch (type) {
    case MessageType::JoinRequest:
    case MessageType::JoinReply:
    case MessageType::ResumeRequest:
    case MessageType::ResumeReply:
    case MessageType::LeaveRequest:
    case MessageType::LeaveReply:
    case MessageType::Redirect:
    case MessageType::ErrorReply:
    case MessageType::ShutdownRequest:
    case MessageType::ClockSyncRequest:
    case MessageType::ClockSyncReply:
    case MessageType::SessionKicked:
        return MessageClass::Routing;
    case MessageType::HeartbeatQuery:
    case MessageType::HeartbeatReply:
        return MessageClass::Connection;
    case MessageType::MaterialBegin:
    case MessageType::MaterialChunk:
    case MessageType::MaterialEnd:
    case MessageType::MaterialRequest:
    case MessageType::MaterialData:
    case MessageType::MaterialListRequest:
    case MessageType::MaterialList:
    case MessageType::MaterialListChanged:
    case MessageType::MaterialDelete:
    case MessageType::MaterialSelect:
    case MessageType::MaterialOperationResult:
    case MessageType::MaterialCancel:
    case MessageType::MaterialBatchManifest:
    case MessageType::MaterialBatchPlan:
    case MessageType::PlaylistUpdate:
    case MessageType::Prepare:
    case MessageType::RoomSnapshot:
    case MessageType::AllReady:
    case MessageType::ControlEvent:
    case MessageType::SetPortVolume:
    case MessageType::PortVolumeReport:
    case MessageType::LightingConfig:
    case MessageType::LightingLibrary:
    case MessageType::LightingResetToInitialState:
    case MessageType::PlaybackFinished:
    case MessageType::PlaybackFinishedAck:
        return MessageClass::RoomLevel;
    case MessageType::Ready:
    case MessageType::Scheduled:
    case MessageType::Stopped:
    case MessageType::Timecode:
    case MessageType::HostCommand:
    case MessageType::HostCommandResult:
    case MessageType::HostPlaybackSnapshot:
    case MessageType::HostAck:
    case MessageType::ResyncRequest:
        return MessageClass::RoleBound;
    }
    return MessageClass::Unknown;
}

inline protocol::MessageType roomMessageTypeOf(const protocol::Message& message) noexcept
{
    return std::visit([](const auto& typed) noexcept -> protocol::MessageType {
        return std::decay_t<decltype(typed)>::kWireType;
    }, message);
}

// P3a：只有这 6 类主播上行消息允许由房间管理者接管执行，其余仍走旧路径。
inline bool isHostTakeoverMessageType(protocol::MessageType type) noexcept
{
    using protocol::MessageType;
    switch (type) {
    case MessageType::Ready:
    case MessageType::Stopped:
    case MessageType::Timecode:
    case MessageType::HostCommand:
    case MessageType::HostPlaybackSnapshot:
    case MessageType::ResyncRequest:
    case MessageType::PlaybackFinished:
    case MessageType::HostAck:
        return true;
    default:
        return false;
    }
}

inline bool isHostTakeoverMessage(const protocol::Message& message) noexcept
{
    return isHostTakeoverMessageType(roomMessageTypeOf(message));
}

// P3b：分播上行消息只允许由房间管理者接管执行白名单中的类型。
// Follow 起播回执还需要分播时间码；其角色入口共接管这 4 类上行消息。
inline bool isReplicaTakeoverMessageType(protocol::MessageType type) noexcept
{
    using protocol::MessageType;
    switch (type) {
    case MessageType::Ready:
    case MessageType::Stopped:
    case MessageType::ResyncRequest:
    case MessageType::Timecode:
        return true;
    default:
        return false;
    }
}

inline bool isReplicaTakeoverMessage(const protocol::Message& message) noexcept
{
    return isReplicaTakeoverMessageType(roomMessageTypeOf(message));
}

// 按角色的接管集合；房间层与旧路径共用这一份判定，避免各自维护角色分支。
inline bool isRoleTakeoverMessage(protocol::Role role, protocol::MessageType type) noexcept
{
    switch (role) {
    case protocol::Role::Host:
        return isHostTakeoverMessageType(type);
    case protocol::Role::Replica:
        return isReplicaTakeoverMessageType(type);
    }
    return false;
}

inline bool isRoleTakeoverMessage(protocol::Role role, const protocol::Message& message) noexcept
{
    return isRoleTakeoverMessage(role, roomMessageTypeOf(message));
}

// 角色接管门：按 (房间, 角色) 判定是否接管。
using RoleTakeoverGate = std::function<bool(protocol::RoomId, protocol::Role)>;

// 观察期“应当发生什么”的粗粒度动作；不参与任何实际执行。
enum class ExpectedAction : std::uint8_t {
    None = 0,
    Route = 1,       // 路由层处理
    Connection = 2,  // 传输层处理
    RoomLevel = 3,   // 房间级文件/素材/音量域
    HostBusiness = 4,
    ReplicaBusiness = 5,
};

// 仅用于观察日志：覆盖当前会进入房间层的消息，其余返回 "other"。
inline const char* messageTypeLabel(protocol::MessageType type) noexcept
{
    using protocol::MessageType;
    switch (type) {
    case MessageType::Ready:
        return "Ready";
    case MessageType::Stopped:
        return "Stopped";
    case MessageType::Timecode:
        return "Timecode";
    case MessageType::HostCommand:
        return "HostCommand";
    case MessageType::HostPlaybackSnapshot:
        return "HostPlaybackSnapshot";
    case MessageType::ResyncRequest:
        return "ResyncRequest";
    case MessageType::MaterialSelect:
        return "MaterialSelect";
    case MessageType::MaterialBegin:
        return "MaterialBegin";
    case MessageType::MaterialChunk:
        return "MaterialChunk";
    case MessageType::MaterialEnd:
        return "MaterialEnd";
    case MessageType::MaterialRequest:
        return "MaterialRequest";
    case MessageType::PortVolumeReport:
        return "PortVolumeReport";
    default:
        break;
    }
    return "other";
}

inline const char* expectedActionName(ExpectedAction action) noexcept
{
    switch (action) {
    case ExpectedAction::Route:
        return "route";
    case ExpectedAction::Connection:
        return "connection";
    case ExpectedAction::RoomLevel:
        return "room-level";
    case ExpectedAction::HostBusiness:
        return "host-business";
    case ExpectedAction::ReplicaBusiness:
        return "replica-business";
    case ExpectedAction::None:
        break;
    }
    return "none";
}

// 角色层"本应执行"的具体动作；不执行，只记录。
enum class RoleAction : std::uint8_t {
    None = 0,
    MarkReady = 1,
    AckStopped = 2,
    ApplyHostCommand = 3,
    ApplyHostSnapshot = 4,
    ApplyTimecode = 5,
    RequestResync = 6,
};

inline const char* roleActionName(RoleAction action) noexcept
{
    switch (action) {
    case RoleAction::MarkReady:
        return "mark-ready";
    case RoleAction::AckStopped:
        return "ack-stopped";
    case RoleAction::ApplyHostCommand:
        return "apply-host-command";
    case RoleAction::ApplyHostSnapshot:
        return "apply-host-snapshot";
    case RoleAction::ApplyTimecode:
        return "apply-timecode";
    case RoleAction::RequestResync:
        return "request-resync";
    case RoleAction::None:
        break;
    }
    return "none";
}

// 单条消息的期望记录：谁应处理、期望动作、是否应改变房间状态。
struct RoomExpectation {
    protocol::RoomId roomId = 0;
    std::uint64_t connectionId = 0;
    protocol::MessageType type = protocol::MessageType::Ready;
    protocol::Role role = protocol::Role::Replica;
    const char* handler = "none";
    ExpectedAction action = ExpectedAction::None;
    RoleAction roleAction = RoleAction::None;
    bool accepted = false;
    bool mayChangeState = false;
};

// 房间状态摘要，仅用于只读比对，不参与业务。
struct RoomDigest {
    bool valid = false;
    protocol::Epoch epoch = 0;
    protocol::PlaybackId playbackId = 0;
    protocol::Phase phase = protocol::Phase::Idle;
    std::uint64_t controlRev = 0;
    // v5.6：无掩码，显式列出成员/就绪/停止会话标识。
    std::vector<protocol::Guid> expectedSessions;
    std::vector<protocol::Guid> readySessions;
    std::vector<protocol::Guid> stoppedSessions;
    std::uint32_t playlistIndex = 0;
    protocol::PositionUs positionUs = 0;
    bool playing = false;

    bool operator==(const RoomDigest& other) const noexcept
    {
        return valid == other.valid && epoch == other.epoch
            && playbackId == other.playbackId && phase == other.phase
            && controlRev == other.controlRev
            && expectedSessions == other.expectedSessions
            && readySessions == other.readySessions
            && stoppedSessions == other.stoppedSessions
            && playlistIndex == other.playlistIndex
            && positionUs == other.positionUs && playing == other.playing;
    }
    bool operator!=(const RoomDigest& other) const noexcept { return !(*this == other); }
};

// 期望与实际不一致的记录（只用于日志）。
struct RoomMismatch {
    protocol::RoomId roomId = 0;
    std::uint64_t connectionId = 0;
    protocol::MessageType type = protocol::MessageType::Ready;
    protocol::Role role = protocol::Role::Replica;
    const char* handler = "none";
    std::string expected;
    std::string actual;
};

// 房间提供给角色实现的窄接口。角色不得直接下发广播、关闭连接或修改房间状态。
struct RoomRuntime;

class IRoomContext {
public:
    virtual ~IRoomContext() = default;

    virtual bool send(const SessionRef& target, const protocol::Message& message) = 0;
    virtual std::size_t broadcast(const protocol::Message& message, bool includeHost) = 0;
    virtual void requestTeardown(const SessionRef& target, TeardownReason reason) = 0;
    virtual void logEvent(const char* event, const std::string& detail) = 0;
    // P3a：把这条主播消息交给旧业务执行器处理；仅接管模式可调用。
    virtual bool executeHostMessage(const SessionRef& session,
                                    const protocol::Message& message) = 0;
    // P3b：把这条分播消息交给旧业务执行器处理；仅分播接管可调用。
    virtual bool executeReplicaMessage(const SessionRef& session,
                                       const protocol::Message& message) = 0;
    // P4：按房暴露运行时状态容器；旧上下文默认不提供，新上下文实现。
    virtual RoomRuntime* runtimeFor(protocol::RoomId roomId)
    {
        (void)roomId;
        return nullptr;
    }
};

// 角色实现契约：主播侧与分播侧各自独立实现，只处理本角色的消息。
class IRoomRoleHandler {
public:
    virtual ~IRoomRoleHandler() = default;

    virtual protocol::Role role() const noexcept = 0;
    virtual const char* handlerName() const noexcept = 0;
    // 由角色自己声明业务类别，房间层不再比较 role。
    virtual ExpectedAction businessAction() const noexcept = 0;
    virtual bool accepts(const protocol::Message& message) const = 0;
    // 无论是否受理，都给出"本应执行"的动作，供观察期比对。
    virtual RoleAction plan(const protocol::Message& message) const = 0;
    virtual RoleAction lastAction() const noexcept = 0;
    virtual void onBound(const SessionRef& session) = 0;
    virtual void onMessage(const SessionRef& session, const protocol::Message& message) = 0;
    // 接管模式下由房间管理者调用；默认空实现表示本角色不接管业务。
    virtual void execute(const SessionRef& session,
                         const protocol::Message& message,
                         IRoomContext& context)
    {
        (void)session;
        (void)message;
        (void)context;
    }
    // 接管开关：按角色维度记录，房间层只读此标记决定是否执行，不比较 role。
    void setTakeover(bool active) noexcept { takeoverActive_ = active; }
    bool takeoverActive() const noexcept { return takeoverActive_; }
    virtual void onClosed(const SessionRef& session, TeardownReason reason) = 0;
    // 本角色会话关闭时是否需要复位本房镜像：主播离房即镜像失效，分播关闭不影响镜像。
    // 房间层只查角色实现给出的结论，不写 role 分支。
    virtual bool resetsRoomMirrorOnClose() const noexcept { return false; }
    virtual void onTick(protocol::MonoUs nowMonoUs) { (void)nowMonoUs; }
    // 仅用于观察期统计，不代表任何业务结果。
    virtual std::uint64_t handledMessages() const noexcept = 0;

private:
    bool takeoverActive_ = false;
};

// 路由层对房间层提供的下行能力。P0 只有契约，没有实现。
class IRoomTransport {
public:
    virtual ~IRoomTransport() = default;

    virtual bool send(const SessionRef& target, const protocol::Message& message) = 0;
    virtual std::size_t broadcast(protocol::RoomId roomId,
                                  const protocol::Message& message,
                                  bool includeHost) = 0;
    virtual void closeSession(const SessionRef& target,
                              TeardownReason reason,
                              bool notifyKicked) = 0;
};

// 传输层向上发布的观察口：只交付完整帧与身份快照，不做业务判断。
class IRawFrameObserver {
public:
    virtual ~IRawFrameObserver() = default;

    virtual void onFrame(const SessionRef& session,
                         const protocol::FrameHeader& header,
                         protocol::ByteView payload) = 0;
    virtual void onConnectionClosed(std::uint64_t connectionId) = 0;
};

} // namespace syncplayer::servercatalog
