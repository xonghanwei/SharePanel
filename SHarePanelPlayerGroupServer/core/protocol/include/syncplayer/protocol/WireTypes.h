#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <tuple>
#include <variant>
#include <vector>

namespace syncplayer::protocol {

// 帧魔数：线缆字节为 53 50（ASCII "SP"）。
inline constexpr std::uint16_t kMagic = 0x5053;
inline constexpr std::uint8_t kVersionMajor = 1;
// 1: Prepare/Ready 追加 lightingHash（灯光一致性校验）。
// 2: Prepare/Ready 继续追加 lightingId 与 lightingSizeBytes，并新增 LightingConfig。
// 旧 minor=0/1 帧仍可解码（缺失字段为空/0）。
inline constexpr std::uint8_t kVersionMinor = 2;
inline constexpr std::size_t kFrameHeaderBytes = 12;
inline constexpr std::uint32_t kMaxPayloadBytes = 64u * 1024u;
inline constexpr std::size_t kAuthBytes = 18;

inline constexpr std::uint8_t kUnassignedSessionId = 0xFF;
inline constexpr std::uint8_t kMaxReplicaSessionId = 7;
inline constexpr std::uint8_t kMaxVolume = 100;

inline constexpr std::size_t kMaxMacBytes = 64;
inline constexpr std::size_t kMaxNameBytes = 64;
inline constexpr std::size_t kMaxNodeIdBytes = 64;
inline constexpr std::size_t kMaxHostBytes = 64;
inline constexpr std::size_t kMaxMaterialIdBytes = 256;
inline constexpr std::size_t kMaxMaterialHashBytes = 64;
inline constexpr std::size_t kMaxLightingHashBytes = 64;
inline constexpr std::size_t kMaxLightingIdBytes = 128;
inline constexpr std::size_t kMaxLightingTargets = 32;
inline constexpr std::size_t kMaxErrorMessageBytes = 256;

using RoomId = std::uint64_t;
using SessionId = std::uint8_t;
using Token = std::uint64_t;
using Epoch = std::uint64_t;
using PlaybackId = std::uint64_t;
using ControlRev = std::uint32_t;
using OperationId = std::uint64_t;
using HostSeq = std::uint64_t;
using PositionUs = std::uint64_t;
using MonoUs = std::uint64_t;

enum class MessageType : std::uint16_t {
    JoinRequest = 0x0001,
    JoinReply = 0x0002,
    ResumeRequest = 0x0003,
    ResumeReply = 0x0004,
    LeaveRequest = 0x0005,
    LeaveReply = 0x0006,
    Redirect = 0x0007,
    ErrorReply = 0x0008,
    HeartbeatQuery = 0x0009,
    HeartbeatReply = 0x000A,
    ClockSyncRequest = 0x000B,
    ClockSyncReply = 0x000C,
    RoomSnapshot = 0x000D,
    ResyncRequest = 0x000E,
    Prepare = 0x000F,
    Ready = 0x0010,
    AllReady = 0x0011,
    Scheduled = 0x0012,
    Stopped = 0x0013,
    Timecode = 0x0014,
    HostCommand = 0x0015,
    HostCommandResult = 0x0016,
    ControlEvent = 0x0017,
    HostPlaybackSnapshot = 0x0018,
    LightingConfig = 0x0019,
};

enum class Role : std::uint8_t {
    Host = 0,
    Replica = 1,
};

enum class Phase : std::uint8_t {
    Idle = 0,
    Preparing = 1,
    Scheduled = 2,
    Playing = 3,
    Paused = 4,
    Stopping = 5,
};

enum class JoinResultCode : std::uint8_t {
    Ok = 0,
    RoomNotFound = 1,
    SessionFull = 2,
    ResumeRequired = 3,
    TokenInvalid = 4,
    NotLeader = 5,
    Rejected = 6,
    ProtocolError = 7,
};

enum class LeaveResultCode : std::uint8_t {
    Ok = 0,
    NotFound = 1,
    TokenInvalid = 2,
};

enum class ErrorCode : std::uint16_t {
    BadRequest = 1,
    Unauthorized = 2,
    Forbidden = 3,
    NotFound = 4,
    Conflict = 5,
    SessionFull = 6,
    NotLeader = 7,
    Unavailable = 8,
    Timeout = 9,
    ProtocolError = 10,
    Internal = 11,
};

enum class CommandType : std::uint8_t {
    Previous = 1,
    Next = 2,
    Play = 3,
    Pause = 4,
    Stop = 5,
    Seek = 6,
    Mute = 7,
    Volume = 8,
};

enum class CommitResult : std::uint8_t {
    Committed = 0,
    DuplicateCommitted = 1,
    Rejected = 2,
    NotLeader = 3,
    TimeoutUnknown = 4,
    Aborted = 5,
};

enum class StopReason : std::uint8_t {
    Normal = 0,
    Aborted = 1,
    HostStopped = 2,
    Error = 3,
};

struct AuthBlock {
    RoomId roomId = 0;
    Role role = Role::Replica;
    SessionId sessionId = 0;
    Token token = 0;

    auto tie() const { return std::tie(roomId, role, sessionId, token); }
    friend bool operator==(const AuthBlock& lhs, const AuthBlock& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

struct JoinRequest {
    static constexpr MessageType kWireType = MessageType::JoinRequest;

    RoomId roomId = 0;
    Role role = Role::Replica;
    SessionId sessionId = kUnassignedSessionId;
    std::string mac;
    std::string name;

    auto tie() const { return std::tie(roomId, role, sessionId, mac, name); }
    friend bool operator==(const JoinRequest& lhs, const JoinRequest& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

struct JoinReply {
    static constexpr MessageType kWireType = MessageType::JoinReply;

    JoinResultCode result = JoinResultCode::Ok;
    RoomId roomId = 0;
    SessionId sessionId = 0;
    Token token = 0;
    Epoch epoch = 0;

    auto tie() const { return std::tie(result, roomId, sessionId, token, epoch); }
    friend bool operator==(const JoinReply& lhs, const JoinReply& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

struct ResumeRequest {
    static constexpr MessageType kWireType = MessageType::ResumeRequest;

    AuthBlock auth;
    Epoch epoch = 0;
    ControlRev lastControlRev = 0;

    auto tie() const { return std::tie(auth, epoch, lastControlRev); }
    friend bool operator==(const ResumeRequest& lhs, const ResumeRequest& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

struct ResumeReply {
    static constexpr MessageType kWireType = MessageType::ResumeReply;

    JoinResultCode result = JoinResultCode::Ok;
    RoomId roomId = 0;
    SessionId sessionId = 0;
    Token token = 0;
    Epoch epoch = 0;
    ControlRev controlRev = 0;
    PlaybackId playbackId = 0;
    Phase phase = Phase::Idle;

    auto tie() const
    {
        return std::tie(result, roomId, sessionId, token, epoch, controlRev, playbackId, phase);
    }
    friend bool operator==(const ResumeReply& lhs, const ResumeReply& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

struct LeaveRequest {
    static constexpr MessageType kWireType = MessageType::LeaveRequest;

    AuthBlock auth;

    auto tie() const { return std::tie(auth); }
    friend bool operator==(const LeaveRequest& lhs, const LeaveRequest& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

struct LeaveReply {
    static constexpr MessageType kWireType = MessageType::LeaveReply;

    LeaveResultCode result = LeaveResultCode::Ok;

    auto tie() const { return std::tie(result); }
    friend bool operator==(const LeaveReply& lhs, const LeaveReply& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

struct Redirect {
    static constexpr MessageType kWireType = MessageType::Redirect;

    std::string nodeId;
    std::string host;
    std::uint16_t port = 0;
    Epoch epoch = 0;

    auto tie() const { return std::tie(nodeId, host, port, epoch); }
    friend bool operator==(const Redirect& lhs, const Redirect& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

struct ErrorReply {
    static constexpr MessageType kWireType = MessageType::ErrorReply;

    ErrorCode code = ErrorCode::BadRequest;
    bool retryable = false;
    std::uint32_t retryAfterMs = 0;
    Epoch epoch = 0;
    std::string message;

    auto tie() const { return std::tie(code, retryable, retryAfterMs, epoch, message); }
    friend bool operator==(const ErrorReply& lhs, const ErrorReply& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

struct HeartbeatQuery {
    static constexpr MessageType kWireType = MessageType::HeartbeatQuery;

    std::uint32_t roundId = 0;
    std::uint8_t queryMask = 0;

    auto tie() const { return std::tie(roundId, queryMask); }
    friend bool operator==(const HeartbeatQuery& lhs, const HeartbeatQuery& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

struct HeartbeatReply {
    static constexpr MessageType kWireType = MessageType::HeartbeatReply;

    std::uint32_t roundId = 0;
    std::uint8_t replyMask = 0;

    auto tie() const { return std::tie(roundId, replyMask); }
    friend bool operator==(const HeartbeatReply& lhs, const HeartbeatReply& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

struct ClockSyncRequest {
    static constexpr MessageType kWireType = MessageType::ClockSyncRequest;

    MonoUs t0 = 0;

    auto tie() const { return std::tie(t0); }
    friend bool operator==(const ClockSyncRequest& lhs, const ClockSyncRequest& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

struct ClockSyncReply {
    static constexpr MessageType kWireType = MessageType::ClockSyncReply;

    MonoUs t0 = 0;
    MonoUs t1 = 0;
    MonoUs t2 = 0;

    auto tie() const { return std::tie(t0, t1, t2); }
    friend bool operator==(const ClockSyncReply& lhs, const ClockSyncReply& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

struct RoomSnapshot {
    static constexpr MessageType kWireType = MessageType::RoomSnapshot;

    Epoch epoch = 0;
    PlaybackId playbackId = 0;
    Phase phase = Phase::Idle;
    ControlRev controlRev = 0;
    std::string materialId;
    std::string materialHash;
    std::uint32_t playlistRevision = 0;
    PositionUs positionUs = 0;
    bool playing = false;
    bool muted = false;
    std::uint8_t volume = 0;
    std::uint8_t expectedMask = 0;
    std::uint8_t readyMask = 0;
    std::uint8_t stoppedMask = 0;

    auto tie() const
    {
        return std::tie(epoch, playbackId, phase, controlRev, materialId, materialHash,
                        playlistRevision, positionUs, playing, muted, volume, expectedMask,
                        readyMask, stoppedMask);
    }
    friend bool operator==(const RoomSnapshot& lhs, const RoomSnapshot& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

struct ResyncRequest {
    static constexpr MessageType kWireType = MessageType::ResyncRequest;

    AuthBlock auth;
    Epoch epoch = 0;
    ControlRev lastControlRev = 0;

    auto tie() const { return std::tie(auth, epoch, lastControlRev); }
    friend bool operator==(const ResyncRequest& lhs, const ResyncRequest& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

struct Prepare {
    static constexpr MessageType kWireType = MessageType::Prepare;

    Epoch epoch = 0;
    PlaybackId playbackId = 0;
    std::string materialId;
    std::string materialHash;
    // 灯光文件哈希：空表示未启用灯光校验（旧客户端/未接灯光）。
    std::string lightingHash;
    // 灯光文件稳定标识；空表示未绑定灯光。
    std::string lightingId;
    // 灯光文件大小；0 表示未知。
    std::uint64_t lightingSizeBytes = 0;
    std::uint32_t playlistRevision = 0;
    PositionUs startPositionUs = 0;
    std::uint8_t expectedMask = 0;
    std::uint8_t syncStrictness = 1;  // 0=Follow 单向推进不允许中途加入, 1=Sync-Lock 默认

    auto tie() const
    {
        return std::tie(epoch, playbackId, materialId, materialHash, lightingHash,
                        lightingId, lightingSizeBytes, playlistRevision, startPositionUs,
                        expectedMask, syncStrictness);
    }
    friend bool operator==(const Prepare& lhs, const Prepare& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

struct Ready {
    static constexpr MessageType kWireType = MessageType::Ready;

    AuthBlock auth;
    Epoch epoch = 0;
    PlaybackId playbackId = 0;
    std::string materialHash;
    // 灯光文件哈希：空表示未启用灯光校验；非空时才与 Prepare 比对。
    std::string lightingHash;
    // 本端实际加载的灯光标识；空表示未加载灯光。
    std::string lightingId;
    // 本端实际加载的灯光文件大小；0 表示未知。
    std::uint64_t lightingSizeBytes = 0;
    bool ready = false;

    auto tie() const
    {
        return std::tie(auth, epoch, playbackId, materialHash, lightingHash, lightingId,
                        lightingSizeBytes, ready);
    }
    friend bool operator==(const Ready& lhs, const Ready& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

struct AllReady {
    static constexpr MessageType kWireType = MessageType::AllReady;

    Epoch epoch = 0;
    PlaybackId playbackId = 0;
    std::uint8_t readyMask = 0;

    auto tie() const { return std::tie(epoch, playbackId, readyMask); }
    friend bool operator==(const AllReady& lhs, const AllReady& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

struct Scheduled {
    static constexpr MessageType kWireType = MessageType::Scheduled;

    Epoch epoch = 0;
    PlaybackId playbackId = 0;
    // 统一单调时钟域的起播时刻：以服务端单调时钟为基准（客户端经 ClockSync 换算）。
    // 保留历史字段名，避免线缆布局变化。
    MonoUs startAtHostMonoUs = 0;
    PositionUs startPositionUs = 0;

    auto tie() const { return std::tie(epoch, playbackId, startAtHostMonoUs, startPositionUs); }
    friend bool operator==(const Scheduled& lhs, const Scheduled& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

struct Stopped {
    static constexpr MessageType kWireType = MessageType::Stopped;

    AuthBlock auth;
    Epoch epoch = 0;
    PlaybackId playbackId = 0;
    StopReason reason = StopReason::Normal;

    auto tie() const { return std::tie(auth, epoch, playbackId, reason); }
    friend bool operator==(const Stopped& lhs, const Stopped& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

struct Timecode {
    static constexpr MessageType kWireType = MessageType::Timecode;

    Epoch epoch = 0;
    PlaybackId playbackId = 0;
    std::uint32_t sampleSeq = 0;
    MonoUs hostMonoUs = 0;
    PositionUs positionUs = 0;
    bool playing = false;

    auto tie() const { return std::tie(epoch, playbackId, sampleSeq, hostMonoUs, positionUs, playing); }
    friend bool operator==(const Timecode& lhs, const Timecode& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

struct HostCommand {
    static constexpr MessageType kWireType = MessageType::HostCommand;

    AuthBlock auth;
    Epoch epoch = 0;
    PlaybackId playbackId = 0;
    OperationId operationId = 0;
    HostSeq hostSeq = 0;
    CommandType command = CommandType::Play;
    std::uint64_t value = 0;

    auto tie() const
    {
        return std::tie(auth, epoch, playbackId, operationId, hostSeq, command, value);
    }
    friend bool operator==(const HostCommand& lhs, const HostCommand& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

struct HostCommandResult {
    static constexpr MessageType kWireType = MessageType::HostCommandResult;

    OperationId operationId = 0;
    HostSeq hostSeq = 0;
    CommitResult result = CommitResult::Committed;
    ControlRev controlRev = 0;
    Epoch epoch = 0;
    PlaybackId playbackId = 0;

    auto tie() const
    {
        return std::tie(operationId, hostSeq, result, controlRev, epoch, playbackId);
    }
    friend bool operator==(const HostCommandResult& lhs, const HostCommandResult& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

struct ControlEvent {
    static constexpr MessageType kWireType = MessageType::ControlEvent;

    Epoch epoch = 0;
    PlaybackId playbackId = 0;
    ControlRev controlRev = 0;
    OperationId operationId = 0;
    HostSeq hostSeq = 0;
    CommandType command = CommandType::Play;
    std::uint64_t value = 0;

    auto tie() const
    {
        return std::tie(epoch, playbackId, controlRev, operationId, hostSeq, command, value);
    }
    friend bool operator==(const ControlEvent& lhs, const ControlEvent& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

struct HostPlaybackSnapshot {
    static constexpr MessageType kWireType = MessageType::HostPlaybackSnapshot;

    AuthBlock auth;
    Epoch epoch = 0;
    PlaybackId playbackId = 0;
    ControlRev controlRev = 0;
    bool playing = false;
    PositionUs positionUs = 0;
    MonoUs hostMonoUs = 0;
    std::uint8_t volume = 0;
    bool muted = false;

    auto tie() const
    {
        return std::tie(auth, epoch, playbackId, controlRev, playing, positionUs, hostMonoUs,
                        volume, muted);
    }
    friend bool operator==(const HostPlaybackSnapshot& lhs, const HostPlaybackSnapshot& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

struct LightingTarget {
    std::string host;
    std::uint16_t port = 6454;

    auto tie() const { return std::tie(host, port); }
    friend bool operator==(const LightingTarget& lhs, const LightingTarget& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

// 房间级 Art-Net 输出配置（服务端 → 主机/分播）。
// DMX512 串口等节点专属配置不经协议下发，由客户端本地维护且优先级更高。
struct LightingConfig {
    static constexpr MessageType kWireType = MessageType::LightingConfig;

    Epoch epoch = 0;
    std::vector<LightingTarget> targets;
    std::uint16_t defaultPort = 6454;
    bool allowLocalOverride = true;

    auto tie() const { return std::tie(epoch, targets, defaultPort, allowLocalOverride); }
    friend bool operator==(const LightingConfig& lhs, const LightingConfig& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

using Message = std::variant<
    JoinRequest,
    JoinReply,
    ResumeRequest,
    ResumeReply,
    LeaveRequest,
    LeaveReply,
    Redirect,
    ErrorReply,
    HeartbeatQuery,
    HeartbeatReply,
    ClockSyncRequest,
    ClockSyncReply,
    RoomSnapshot,
    ResyncRequest,
    Prepare,
    Ready,
    AllReady,
    Scheduled,
    Stopped,
    Timecode,
    HostCommand,
    HostCommandResult,
    ControlEvent,
    HostPlaybackSnapshot,
    LightingConfig>;

template <typename T>
inline constexpr MessageType messageTypeOf = T::kWireType;

struct FrameHeader {
    std::uint8_t versionMajor = kVersionMajor;
    std::uint8_t versionMinor = kVersionMinor;
    MessageType type = MessageType::JoinRequest;
    std::uint16_t flags = 0;
    std::uint32_t payloadLength = 0;
};

struct Frame {
    FrameHeader header;
    std::vector<std::uint8_t> payload;
};

} // namespace syncplayer::protocol
