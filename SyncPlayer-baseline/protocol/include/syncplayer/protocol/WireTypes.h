#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <random>
#include <string>
#include <tuple>
#include <variant>
#include <vector>

namespace syncplayer::protocol {

// 帧魔数：线缆字节为 53 50（ASCII "SP"）。
inline constexpr std::uint16_t kMagic = 0x5053;
// v5：文件通道增加 kind；Prepare/Ready 删除灯光三字段（布局不兼容，主版本升级）。
// v4.1：Follow 字段/消息与灯光字段（已由 v5 取代）。
inline constexpr std::uint8_t kVersionMajor = 5;
// v5.1：新增逐端音量 SetPortVolume / PortVolumeReport（按 minor 做能力协商）。
// v5.2：新增灯光库明细 LightingLibrary（关联素材/帧率/域/时长/起止点）。
// v5.3：新增管理端踢出通知 SessionKicked（客户端收到后重连但不自动进房）。
// v5.4：新增逐端灯光复位命令 LightingResetToInitialState（服务端下发，手动触发）。
// v5.5：新增主播播完通知 PlaybackFinished / 回执 PlaybackFinishedAck（闭环归零）。
// v5.6：取消 8 位掩码，心跳只带轮次，房间成员/就绪/停止改为显式列表；
//       JoinReply/ResumeReply 增加 slot（槽位由房层分配，与会话 id 解耦）。
// v5.8：指令/应答补收发方 GUID 与发送时间戳；JoinRequest 上报 endpointGuid。
// v5.9：会话身份字段名保持 sessionId，类型为 GUID 别名；AuthBlock/JoinReply/ResumeReply/
//       成员列表/AllReady 等按 16 字节 GUID 编解码，比较按 GUID 语义。
// v5.10：JoinRequest 末尾增加 TLV 扩展（tag=1）上报本端配置 JSON。
inline constexpr std::uint8_t kVersionMinor = 10;
// 各特性要求的最低次版本：逐端音量 v5.1，灯光库明细 v5.2，踢出通知 v5.3，
// 灯光复位 v5.4，播完通知 v5.5。
inline constexpr std::uint8_t kPortVolumeMinMinor = 1;
inline constexpr std::uint8_t kLightingLibraryMinMinor = 2;
inline constexpr std::uint8_t kSessionKickedMinMinor = 3;
inline constexpr std::uint8_t kLightingResetMinMinor = 4;
inline constexpr std::uint8_t kPlaybackFinishedMinMinor = 5;
// v5.7：管家→主播的指令必须带 commandId，HostAck 原样回带；应答与指令严格一对一。
// v5.8：HostAck 线缆增加 senderGuid/receiverGuid，旧版不兼容。
// v5.9：会话身份字段名不变，类型改为 GUID 别名，线缆 16 字节，旧版不兼容。
// 新协议不向后兼容，低于本门限的主播直接拒绝接入（JoinResultCode::HostAckUnsupported）。
inline constexpr std::uint8_t kHostAckMinMinor = 9;
inline constexpr std::size_t kFrameHeaderBytes = 12;
// 单帧上限：素材按大块传输，预留 64KB 给帧头之外的业务字段。
inline constexpr std::uint32_t kMaxPayloadBytes = 1024u * 1024u + 64u * 1024u;
inline constexpr std::size_t kAuthBytes = 33;

inline constexpr std::uint8_t kUnassignedSlot = 0xFF;
// 房间成员列表条数上限（GUID 身份，不再受 8 位会话号取值空间限制）。
inline constexpr std::size_t kMaxRoomMembers = 256;
inline constexpr std::uint8_t kMaxVolume = 100;

inline constexpr std::size_t kMaxMacBytes = 64;
inline constexpr std::size_t kMaxNameBytes = 64;
inline constexpr std::size_t kMaxNodeIdBytes = 64;
inline constexpr std::size_t kMaxHostBytes = 64;
inline constexpr std::size_t kMaxMaterialIdBytes = 256;
inline constexpr std::size_t kMaxMaterialHashBytes = 64;
// 灯光库明细上限：条目数与单条目的域数量。
inline constexpr std::size_t kMaxLightingLibraryEntries = 512;
inline constexpr std::size_t kMaxLightingUniverses = 64;
inline constexpr std::size_t kMaxLightingIdBytes = 128;
inline constexpr std::size_t kMaxLightingTargets = 32;
inline constexpr std::size_t kMaxErrorMessageBytes = 256;
// JoinRequest 配置 JSON 扩展上限：配置项序列化后约 1–2KB，留足余量。
inline constexpr std::size_t kMaxConfigJsonBytes = 16 * 1024;
// 素材分块上限：单块 1MB，保证 auth/hash/offset 等字段加入后仍不超过单帧上限。
inline constexpr std::size_t kMaxMaterialChunkBytes = 1024u * 1024u;
inline constexpr std::size_t kMaterialListPageSize = 32;
// 文件通道数据集：0=可播放素材，1=灯光素材（.artrec）。
inline constexpr std::uint8_t kFileKindMaterial = 0;
inline constexpr std::uint8_t kFileKindLighting = 1;
// 批量清单单条消息的条目上限：控制在单帧 1MB 以内。
inline constexpr std::size_t kMaterialBatchEntries = 256;
// 播放列表单次下发条目上限。
inline constexpr std::size_t kMaxPlaylistEntries = 4096;

// 按素材大小选择下载/上传块，减少小块往返与磁盘打开次数。
inline constexpr std::size_t materialChunkSizeFor(std::uint64_t sizeBytes) noexcept
{
    constexpr std::uint64_t kSmallFile = 8ull * 1024ull * 1024ull;
    constexpr std::uint64_t kMediumFile = 64ull * 1024ull * 1024ull;
    if (sizeBytes <= kSmallFile) {
        return 256ull * 1024ull;
    }
    if (sizeBytes <= kMediumFile) {
        return 512ull * 1024ull;
    }
    return kMaxMaterialChunkBytes;
}

using RoomId = std::uint64_t;
// JoinRequest.roomId 使用该值表示由服务端分配空闲房间。
inline constexpr RoomId kAutoRoomId = 0;
using Token = std::uint64_t;
using Epoch = std::uint64_t;
using PlaybackId = std::uint64_t;
using ControlRev = std::uint32_t;
using OperationId = std::uint64_t;
using HostSeq = std::uint64_t;
using PositionUs = std::uint64_t;
using MonoUs = std::uint64_t;

// v5.8：业务对象统一身份。线缆固定 16 字节（RFC 4122 v4），日志用带连字符小写十六进制。
using Guid = std::array<std::uint8_t, 16>;
// 全 0 表示“广播/未分配”。
inline constexpr Guid kNullGuid{};
// v5.9：会话身份字段名保持 sessionId，类型改用 GUID 别名；线缆仍按 16 字节编解码。
using SessionId = Guid;
inline constexpr SessionId kUnassignedSessionId = kNullGuid;

inline bool isNullGuid(const Guid& guid) noexcept
{
    for (const std::uint8_t byte : guid) {
        if (byte != 0) {
            return false;
        }
    }
    return true;
}

// 线程安全随机生成 v4 风格 GUID，并保证非全 0。
// 注意：部分工具链（MinGW）的 std::random_device 是固定种子的 PRNG，只用它
// 会导致每个进程生成完全相同的 GUID 序列（跨重启会话 id 撞车）。这里再混入
// 高精度时钟与本进程内栈地址熵，保证进程间不同。
inline std::uint64_t guidEntropy()
{
    std::random_device device;
    std::uint64_t value = (static_cast<std::uint64_t>(device()) << 32) ^ device();
    value ^= static_cast<std::uint64_t>(
        std::chrono::high_resolution_clock::now().time_since_epoch().count());
    value ^= static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&value));
    return value;
}

inline Guid newGuid()
{
    static std::mutex mutex;
    static std::mt19937_64 engine{[] {
        return guidEntropy() ^ (guidEntropy() << 1) ^ (guidEntropy() >> 3);
    }()};
    Guid guid{};
    {
        std::lock_guard<std::mutex> lock(mutex);
        const std::uint64_t high = engine();
        const std::uint64_t low = engine();
        for (int index = 0; index < 8; ++index) {
            guid[index] = static_cast<std::uint8_t>((high >> (index * 8)) & 0xFFu);
            guid[index + 8] = static_cast<std::uint8_t>((low >> (index * 8)) & 0xFFu);
        }
    }
    // RFC 4122 v4：版本位与变体位。
    guid[6] = static_cast<std::uint8_t>((guid[6] & 0x0Fu) | 0x40u);
    guid[8] = static_cast<std::uint8_t>((guid[8] & 0x3Fu) | 0x80u);
    if (isNullGuid(guid)) {
        guid[15] = 1;
    }
    return guid;
}

// 日志/持久化格式：xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx（小写）。
inline std::string guidToHex(const Guid& guid)
{
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(36);
    for (std::size_t index = 0; index < guid.size(); ++index) {
        if (index == 4 || index == 6 || index == 8 || index == 10) {
            out.push_back('-');
        }
        out.push_back(kHex[guid[index] >> 4]);
        out.push_back(kHex[guid[index] & 0x0Fu]);
    }
    return out;
}

// 解析 guidToHex 输出（允许省略连字符、大小写均可）。
inline bool guidFromHex(const std::string& text, Guid& guid)
{
    Guid parsed{};
    std::size_t byteIndex = 0;
    int nibble = 0;
    std::uint8_t current = 0;
    for (const char ch : text) {
        if (ch == '-') {
            continue;
        }
        int value = -1;
        if (ch >= '0' && ch <= '9') {
            value = ch - '0';
        } else if (ch >= 'a' && ch <= 'f') {
            value = ch - 'a' + 10;
        } else if (ch >= 'A' && ch <= 'F') {
            value = ch - 'A' + 10;
        } else {
            return false;
        }
        current = static_cast<std::uint8_t>((current << 4) | value);
        if (++nibble == 2) {
            if (byteIndex >= parsed.size()) {
                return false;
            }
            parsed[byteIndex++] = current;
            nibble = 0;
            current = 0;
        }
    }
    if (byteIndex != parsed.size() || nibble != 0) {
        return false;
    }
    guid = parsed;
    return true;
}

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
    // Follow 路径：Ready 收齐通知 / 统一起播指令 / 各端停播回执。
    AllReady = 0x0011,
    Scheduled = 0x0012,
    Stopped = 0x0013,
    Timecode = 0x0014,
    HostCommand = 0x0015,
    HostCommandResult = 0x0016,
    ControlEvent = 0x0017,
    HostPlaybackSnapshot = 0x0018,
    MaterialBegin = 0x0019,
    MaterialChunk = 0x001A,
    MaterialEnd = 0x001B,
    MaterialRequest = 0x001C,
    MaterialData = 0x001D,
    MaterialListRequest = 0x001E,
    MaterialList = 0x001F,
    MaterialListChanged = 0x0020,
    MaterialDelete = 0x0021,
    MaterialSelect = 0x0022,
    MaterialOperationResult = 0x0023,
    MaterialCancel = 0x0024,
    // 批量清单：主播一次上报整批素材，服务器只回传缺失项，减少逐文件往返。
    MaterialBatchManifest = 0x0025,
    MaterialBatchPlan = 0x0026,
    // 运维指令：第二个服务端实例通过控制端口要求已运行实例退出。
    ShutdownRequest = 0x0027,
    // 播放列表：有序素材 + 列表版本 + 循环模式/次数。
    PlaylistUpdate = 0x0028,
    // 房间级 Art-Net 输出配置。v4 基线中 0x0019 已被 MaterialBegin 占用，
    // 灯光消息从 0x0029 起分配，避免与既有消息号冲突。
    LightingConfig = 0x0029,
    // 逐端音量（v5.1）：服务端定向设置单个主播/分播的音量，客户端回执当前值。
    SetPortVolume = 0x002A,
    PortVolumeReport = 0x002B,
    // 灯光库明细（v5.2）：服务端 → 客户端，只读展示用。
    LightingLibrary = 0x002C,
    // 管理端踢出通知（v5.3）：服务端 → 单个客户端，随后关闭连接。
    SessionKicked = 0x002D,
    // 逐端灯光复位（v5.4）：服务端 → 单个客户端，手动触发；复位语义由灯光 SDK 决定。
    LightingResetToInitialState = 0x002E,
    // 主播播完通知（v5.5）：主播 → 服务端；服务端清零本轮镜像并停止下发。
    PlaybackFinished = 0x002F,
    // 播完通知回执（v5.5）：服务端 → 单个主播；主播收到后停止重发。
    PlaybackFinishedAck = 0x0030,
    // 管家→主播消息的通用应答（v5.6）：主播收到任意管家下行消息立即回，
    // 带 ackFor（被应答消息类型）与轮次（epoch/playbackId）。
    HostAck = 0x0031,
};

enum class MaterialOperation : std::uint8_t {
    Upload = 1,
    Delete = 2,
    Select = 3,
    // 播放列表刷新：服务端在播放中拒绝时用该操作回明确原因。
    Refresh = 4,
};

enum class Role : std::uint8_t {
    Host = 0,
    Replica = 1,
};

enum class Phase : std::uint8_t {
    Idle = 0,
    Loaded = 1,
    Playing = 2,
    Paused = 3,
    // Follow 追加阶段：只追加，不改变既有 Sync-Lock 的 0..3 取值。
    Preparing = 4,
    Scheduled = 5,
    Stopping = 6,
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
    // Follow：初始加入窗口未开启或已关闭。
    JoinWindowClosed = 8,
    // Follow：当前有播放轮次进行中，需等轮间间隙再加入。
    JoinRoundActive = 9,
    // v5.5 走廊：进房失败但连接保持，可查询房间列表并重试；
    // 与“连接断开”（无任何回执）区分，客户端据此等待而非重连。
    RoomUnavailable = 10,
    // 会话不在线（连接已失效/代际不符）：服务端在入队前拒绝，不占房间名额。
    SessionOffline = 11,
    // Follow 核心规则 R-27：房间未开放（主播未进房），与首窗未开的
    // JoinWindowClosed 区分；首次进房与切房目标房检查各自返回本码。
    RoomNotOpened = 12,
    // v5.6：主播不支持 HostAck（协议 minor < kHostAckMinMinor），
    // 新协议不向后兼容，直接拒绝接入；与容量、房间状态等失败原因区分。
    HostAckUnsupported = 13,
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
    // 0=顺序不循环，1=列表循环，2=单曲循环。
    PlaylistLoop = 9,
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
    SessionId sessionId{};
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
    std::string mac;
    std::string name;
    // 客户端实例 GUID；服务端绑定后由对应会话记录。
    Guid endpointGuid{};
    // v5.10：本端完整配置 JSON（TLV 扩展 tag=1）；空串表示不上报。
    std::string configJson;

    auto tie() const
    {
        return std::tie(roomId, role, mac, name, endpointGuid, configJson);
    }
    friend bool operator==(const JoinRequest& lhs, const JoinRequest& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

struct JoinReply {
    static constexpr MessageType kWireType = MessageType::JoinReply;

    JoinResultCode result = JoinResultCode::Ok;
    RoomId roomId = 0;
    // 服务端生成的会话 GUID；客户端后续报文以其标识会话。
    SessionId sessionId{};
    // 房内槽位：由管家在进房时分配，仅用于容量计数与展示。
    std::uint8_t slot = kUnassignedSlot;
    Token token = 0;
    Epoch epoch = 0;
    // 服务端进程启动标识：变化表示服务端已重启，客户端需清空旧排程并重新同步。
    Epoch serverEpoch = 0;

    auto tie() const
    {
        return std::tie(result, roomId, sessionId, slot, token, epoch, serverEpoch);
    }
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
    SessionId sessionId{};
    // 重新进房后由管家重新分配的房内槽位。
    std::uint8_t slot = kUnassignedSlot;
    Token token = 0;
    Epoch epoch = 0;
    ControlRev controlRev = 0;
    PlaybackId playbackId = 0;
    Phase phase = Phase::Idle;

    auto tie() const
    {
        return std::tie(result, roomId, sessionId, slot, token, epoch, controlRev,
                        playbackId, phase);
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

    auto tie() const { return std::tie(roundId); }
    friend bool operator==(const HeartbeatQuery& lhs, const HeartbeatQuery& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

struct HeartbeatReply {
    static constexpr MessageType kWireType = MessageType::HeartbeatReply;

    std::uint32_t roundId = 0;

    auto tie() const { return std::tie(roundId); }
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

// 房间成员的显式状态（v5.6）：取代原先的 8 位掩码；按会话 GUID 逐个列示。
struct RoomMemberInfo {
    SessionId sessionId{};
    std::uint8_t slot = kUnassignedSlot;
    Role role = Role::Replica;
    bool ready = false;
    bool stopped = false;

    auto tie() const { return std::tie(sessionId, slot, role, ready, stopped); }
    friend bool operator==(const RoomMemberInfo& lhs, const RoomMemberInfo& rhs)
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
    // 显式成员列表（v5.6）：成员身份、房内槽位、就绪/停止状态；不含位掩码。
    std::vector<RoomMemberInfo> members;
    // positionUs 对应的服务器 steady 时钟；分播据此投影到“现在”。
    MonoUs serverMonoUs = 0;
    // 服务端播放列表游标与循环参数。
    std::uint32_t playlistIndex = 0;
    // 0=顺序 1=列表循环 2=单曲循环。
    std::uint8_t playlistLoop = 1;
    bool autoPlay = false;
    // 主播当前时间位置之后最近的关键帧（0=未知），供分播晚加入时对齐起播。
    PositionUs nextKeyframeUs = 0;

    auto tie() const
    {
        return std::tie(epoch, playbackId, phase, controlRev, materialId, materialHash,
                        playlistRevision, positionUs, playing, muted, volume, members,
                        serverMonoUs, playlistIndex, playlistLoop, autoPlay, nextKeyframeUs);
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
    std::uint32_t playlistRevision = 0;
    // 服务端播放列表游标；主播/分播据此同步本地游标。
    std::uint32_t playlistIndex = 0;
    PositionUs startPositionUs = 0;
    // 0=Follow，1=Sync-Lock。首次 Prepare 由服务端锁定。
    std::uint8_t syncStrictness = 1;
    // v5.7：管家→主播指令标记；主播 HostAck 必须原样回带。
    std::uint64_t commandId = 0;
    // v5.8：指令信封；广播时 receiverGuid 填 roomGuid。
    Guid senderGuid{};
    Guid receiverGuid{};
    MonoUs sentMonoUs = 0;

    auto tie() const
    {
        return std::tie(epoch, playbackId, materialId, materialHash, playlistRevision,
                        playlistIndex, startPositionUs, syncStrictness, commandId,
                        senderGuid, receiverGuid, sentMonoUs);
    }
    friend bool operator==(const Prepare& lhs, const Prepare& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

// 服务端 → 全体：有序播放列表与循环参数。
struct PlaylistEntry {
    std::string materialId;
    std::string materialHash;

    auto tie() const { return std::tie(materialId, materialHash); }
    friend bool operator==(const PlaylistEntry& lhs, const PlaylistEntry& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

struct PlaylistUpdate {
    static constexpr MessageType kWireType = MessageType::PlaylistUpdate;

    Epoch epoch = 0;
    std::uint32_t playlistRevision = 0;
    // 0=顺序 1=列表循环 2=单曲循环。
    std::uint8_t loopMode = 1;
    std::vector<PlaylistEntry> entries;

    auto tie() const
    {
        return std::tie(epoch, playlistRevision, loopMode, entries);
    }
    friend bool operator==(const PlaylistUpdate& lhs, const PlaylistUpdate& rhs)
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
    bool ready = false;

    auto tie() const { return std::tie(auth, epoch, playbackId, materialHash, ready); }
    friend bool operator==(const Ready& lhs, const Ready& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

// 服务端 → 全体：Follow 的 Ready 收齐通知。
struct AllReady {
    static constexpr MessageType kWireType = MessageType::AllReady;

    Epoch epoch = 0;
    PlaybackId playbackId = 0;
    // 显式列出已就绪的会话 GUID（v5.9）；不再使用位掩码或 sessionId。
    std::vector<SessionId> readySessions;

    auto tie() const { return std::tie(epoch, playbackId, readySessions); }
    friend bool operator==(const AllReady& lhs, const AllReady& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

// 服务端 → 全体：Follow 的统一起播时刻与起点位置。
struct Scheduled {
    static constexpr MessageType kWireType = MessageType::Scheduled;

    Epoch epoch = 0;
    PlaybackId playbackId = 0;
    // 统一单调时钟域（服务端基准）的起播时刻。
    MonoUs startAtHostMonoUs = 0;
    PositionUs startPositionUs = 0;
    // v5.7：管家→主播指令标记；主播 HostAck 必须原样回带。
    std::uint64_t commandId = 0;
    // v5.8：指令信封；广播时 receiverGuid 填 roomGuid。
    Guid senderGuid{};
    Guid receiverGuid{};
    MonoUs sentMonoUs = 0;

    auto tie() const
    {
        return std::tie(epoch, playbackId, startAtHostMonoUs, startPositionUs, commandId,
                        senderGuid, receiverGuid, sentMonoUs);
    }
    friend bool operator==(const Scheduled& lhs, const Scheduled& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

// 客户端 → 服务端：Follow 各端播完后的停播回执。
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
    // 采样时刻对应的服务器 monotonic 时钟；主播发送前用本端 clockOffset 换算到服务器域。
    MonoUs serverMonoUs = 0;
    PositionUs positionUs = 0;
    bool playing = false;
    // 主播时间位置之后最近的关键帧（0=未知）：分播据此对齐起播/纠偏的定位点。
    PositionUs nextKeyframeUs = 0;
    // 主播最近实际呈现帧 PTS（内容身份，不是时钟位置）与它的呈现时刻（服务器域）。
    PositionUs lastFramePtsUs = 0;
    MonoUs lastFramePresentServerUs = 0;
    // 累计呈现/丢弃帧数：用于判断两端是否在看同一段内容。
    std::uint64_t presentedFrames = 0;
    std::uint64_t droppedFrames = 0;

    auto tie() const { return std::tie(epoch, playbackId, sampleSeq, serverMonoUs, positionUs, playing, nextKeyframeUs, lastFramePtsUs, lastFramePresentServerUs, presentedFrames, droppedFrames); }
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
    // 服务端裁定的统一起播时刻（服务器域）；主播据此排程，与分播使用同一时刻。
    MonoUs startAtServerMonoUs = 0;

    auto tie() const
    {
        return std::tie(operationId, hostSeq, result, controlRev, epoch, playbackId,
                        startAtServerMonoUs);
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
    // 服务端裁决时刻；分播用它补偿传输/处理耗时。
    MonoUs serverMonoUs = 0;
    // 服务端裁定的统一起播时刻（服务器域）；0 表示不排程。
    MonoUs startAtServerMonoUs = 0;
    // v5.7：管家→主播指令标记；主播 HostAck 必须原样回带。
    std::uint64_t commandId = 0;
    // v5.8：指令信封；广播时 receiverGuid 填 roomGuid。
    Guid senderGuid{};
    Guid receiverGuid{};
    MonoUs sentMonoUs = 0;

    auto tie() const
    {
        return std::tie(epoch, playbackId, controlRev, operationId, hostSeq, command, value,
                        serverMonoUs, startAtServerMonoUs, commandId, senderGuid, receiverGuid,
                        sentMonoUs);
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
    std::uint8_t playlistLoop = 1;
    bool autoPlay = false;
    // 主播播放倍率（1000=1.0x）；Follow 一切以主播为参照，分播倍率不参与。
    std::uint16_t speedPermille = 1000;
    // R-28/R-30：全量状态一次报全——播放模式、播放状态、素材索引、帧序号、最近呈现帧 PTS。
    // playbackMode：0=Follow，1=Sync-Lock；playbackState：0=停止，1=播放，2=暂停。
    std::uint8_t playbackMode = 1;
    std::uint8_t playbackState = 0;
    std::uint32_t playlistIndex = 0;
    std::uint64_t frameSeq = 0;
    PositionUs lastFramePtsUs = 0;

    auto tie() const
    {
        return std::tie(auth, epoch, playbackId, controlRev, playing, positionUs, hostMonoUs,
                        volume, muted, playlistLoop, autoPlay, speedPermille, playbackMode,
                        playbackState, playlistIndex, frameSeq, lastFramePtsUs);
    }
    friend bool operator==(const HostPlaybackSnapshot& lhs, const HostPlaybackSnapshot& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

// 播完通知结果（v5.5）。
enum class PlaybackFinishResult : std::uint8_t {
    // 本次通知完成了镜像清零。
    Cleared = 0,
    // 该轮镜像此前已清零（重复通知/启发式先行），本次未再改动。
    AlreadyCleared = 1,
    // 通知所属轮次已不是当前轮次（epoch/playbackId 不匹配），未清零。
    StaleRound = 2,
    // 其它拒绝（非主播、非 leader、字段非法等）。
    Rejected = 3,
};

// 主播播完通知（v5.5）：主播自然播完后发送，服务端据此清零本轮镜像并停止下发，
// 回 PlaybackFinishedAck；主播未收到回执时按间隔重发，直到确认或本轮结束。
struct PlaybackFinished {
    static constexpr MessageType kWireType = MessageType::PlaybackFinished;

    AuthBlock auth;
    Epoch epoch = 0;
    PlaybackId playbackId = 0;
    ControlRev controlRev = 0;
    PositionUs finishPositionUs = 0;
    MonoUs hostMonoUs = 0;
    // 0 起自增，仅用于日志与回执关联。
    std::uint8_t attempt = 0;
    // 0=自然播完（EOS），1=播放列表播完。
    std::uint8_t cause = 0;

    auto tie() const
    {
        return std::tie(auth, epoch, playbackId, controlRev, finishPositionUs, hostMonoUs,
                        attempt, cause);
    }
    friend bool operator==(const PlaybackFinished& lhs, const PlaybackFinished& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

// 播完通知回执（v5.5）：服务端 → 单个主播。
struct PlaybackFinishedAck {
    static constexpr MessageType kWireType = MessageType::PlaybackFinishedAck;

    RoomId roomId = 0;
    Epoch epoch = 0;
    PlaybackId playbackId = 0;
    ControlRev controlRev = 0;
    PositionUs finishPositionUs = 0;
    std::uint8_t attemptEcho = 0;
    PlaybackFinishResult result = PlaybackFinishResult::Cleared;
    // 清零后的镜像位置，正常为 0。
    PositionUs mirrorPositionUs = 0;
    MonoUs serverMonoUs = 0;

    auto tie() const
    {
        return std::tie(roomId, epoch, playbackId, controlRev, finishPositionUs, attemptEcho,
                        result, mirrorPositionUs, serverMonoUs);
    }
    friend bool operator==(const PlaybackFinishedAck& lhs, const PlaybackFinishedAck& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

// 管家→主播消息的通用应答（v5.6）：只由主播发送；分播不使用。
// 规则是通用的：凡管家发给主播的消息，不论类型，主播收到立即回一条带轮次的 HostAck。
struct HostAck {
    static constexpr MessageType kWireType = MessageType::HostAck;

    AuthBlock auth;
    // 被应答消息的类型（MessageType 原始值），用于把应答对回具体指令。
    std::uint8_t ackFor = 0;
    Epoch epoch = 0;
    PlaybackId playbackId = 0;
    // v5.7：被应答指令的标记，必须与指令携带的 commandId 完全一致；对不上不认。
    std::uint64_t commandId = 0;
    MonoUs hostMonoUs = 0;
    // v5.8：应答信封；receiverGuid 回带指令发送方（管家）GUID。
    Guid senderGuid{};
    Guid receiverGuid{};

    auto tie() const
    {
        return std::tie(auth, ackFor, epoch, playbackId, commandId, hostMonoUs, senderGuid,
                        receiverGuid);
    }
    friend bool operator==(const HostAck& lhs, const HostAck& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

struct MaterialBegin {
    static constexpr MessageType kWireType = MessageType::MaterialBegin;

    AuthBlock auth;
    std::string materialId;
    std::string materialHash;
    std::uint64_t sizeBytes = 0;

    auto tie() const { return std::tie(auth, materialId, materialHash, sizeBytes); }
    friend bool operator==(const MaterialBegin& lhs, const MaterialBegin& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

struct MaterialChunk {
    static constexpr MessageType kWireType = MessageType::MaterialChunk;

    AuthBlock auth;
    std::string materialHash;
    std::uint64_t offset = 0;
    std::vector<std::uint8_t> data;

    auto tie() const { return std::tie(auth, materialHash, offset, data); }
    friend bool operator==(const MaterialChunk& lhs, const MaterialChunk& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

struct MaterialEnd {
    static constexpr MessageType kWireType = MessageType::MaterialEnd;

    AuthBlock auth;
    std::string materialHash;
    std::uint64_t sizeBytes = 0;

    auto tie() const { return std::tie(auth, materialHash, sizeBytes); }
    friend bool operator==(const MaterialEnd& lhs, const MaterialEnd& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

struct MaterialRequest {
    static constexpr MessageType kWireType = MessageType::MaterialRequest;

    AuthBlock auth;
    std::string materialHash;
    std::uint64_t offset = 0;
    std::uint32_t maxBytes = 0;

    auto tie() const { return std::tie(auth, materialHash, offset, maxBytes); }
    friend bool operator==(const MaterialRequest& lhs, const MaterialRequest& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

struct MaterialData {
    static constexpr MessageType kWireType = MessageType::MaterialData;

    AuthBlock auth;
    std::string materialHash;
    std::uint64_t offset = 0;
    bool last = false;
    std::vector<std::uint8_t> data;

    auto tie() const { return std::tie(auth, materialHash, offset, last, data); }
    friend bool operator==(const MaterialData& lhs, const MaterialData& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

struct MaterialListRequest {
    static constexpr MessageType kWireType = MessageType::MaterialListRequest;

    AuthBlock auth;
    std::uint32_t offset = 0;
    // v4.2 追加（尾部）：0=素材清单，1=灯光清单。
    std::uint8_t kind = 0;

    auto tie() const { return std::tie(auth, offset, kind); }
    friend bool operator==(const MaterialListRequest& lhs, const MaterialListRequest& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

struct MaterialListEntry {
    std::string materialId;
    std::string materialHash;
    std::uint64_t sizeBytes = 0;

    auto tie() const { return std::tie(materialId, materialHash, sizeBytes); }
    friend bool operator==(const MaterialListEntry& lhs, const MaterialListEntry& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

struct MaterialList {
    static constexpr MessageType kWireType = MessageType::MaterialList;

    std::uint64_t revision = 0;
    std::uint32_t offset = 0;
    bool last = false;
    std::vector<MaterialListEntry> entries;
    // v4.2 追加（尾部）：本页条目所属数据集，0=素材，1=灯光。
    std::uint8_t kind = 0;

    auto tie() const { return std::tie(revision, offset, last, entries, kind); }
    friend bool operator==(const MaterialList& lhs, const MaterialList& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

struct MaterialListChanged {
    static constexpr MessageType kWireType = MessageType::MaterialListChanged;

    std::uint64_t revision = 0;

    auto tie() const { return std::tie(revision); }
    friend bool operator==(const MaterialListChanged& lhs, const MaterialListChanged& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

struct MaterialDelete {
    static constexpr MessageType kWireType = MessageType::MaterialDelete;

    AuthBlock auth;
    std::string materialHash;

    auto tie() const { return std::tie(auth, materialHash); }
    friend bool operator==(const MaterialDelete& lhs, const MaterialDelete& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

struct MaterialSelect {
    static constexpr MessageType kWireType = MessageType::MaterialSelect;
    // 0xFFFFFFFF 表示调用方未提供索引，回退按 materialHash 匹配（旧客户端兼容）。
    static constexpr std::uint32_t kInvalidPlaylistIndex = 0xFFFFFFFFu;

    AuthBlock auth;
    std::string materialHash;
    // v4.2 追加（尾部）：0=素材，1=灯光。
    std::uint8_t kind = 0;
    // 播放列表索引：素材切换以索引为准，hash 仅用于定位文件内容。
    std::uint32_t playlistIndex = kInvalidPlaylistIndex;

    auto tie() const { return std::tie(auth, materialHash, kind, playlistIndex); }
    friend bool operator==(const MaterialSelect& lhs, const MaterialSelect& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

struct MaterialOperationResult {
    static constexpr MessageType kWireType = MessageType::MaterialOperationResult;

    MaterialOperation operation = MaterialOperation::Upload;
    std::string materialHash;
    bool success = false;
    std::string message;

    auto tie() const { return std::tie(operation, materialHash, success, message); }
    friend bool operator==(const MaterialOperationResult& lhs, const MaterialOperationResult& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

struct MaterialCancel {
    static constexpr MessageType kWireType = MessageType::MaterialCancel;

    AuthBlock auth;
    std::string materialHash;

    auto tie() const { return std::tie(auth, materialHash); }
    friend bool operator==(const MaterialCancel& lhs, const MaterialCancel& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

struct MaterialBatchItem {
    std::string materialId;
    std::string materialHash;
    std::uint64_t sizeBytes = 0;

    auto tie() const { return std::tie(materialId, materialHash, sizeBytes); }
    friend bool operator==(const MaterialBatchItem& lhs, const MaterialBatchItem& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

// 主播 → 服务器：本批准备上传的素材清单（名称 + 内容哈希 + 大小）。
struct MaterialBatchManifest {
    static constexpr MessageType kWireType = MessageType::MaterialBatchManifest;

    std::vector<MaterialBatchItem> entries;

    auto tie() const { return std::tie(entries); }
    friend bool operator==(const MaterialBatchManifest& lhs, const MaterialBatchManifest& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

// 服务器 → 主播：缺少的素材哈希，主播只上传这些文件。
struct MaterialBatchPlan {
    static constexpr MessageType kWireType = MessageType::MaterialBatchPlan;

    std::uint32_t total = 0;
    std::vector<std::string> missingHashes;

    auto tie() const { return std::tie(total, missingHashes); }
    friend bool operator==(const MaterialBatchPlan& lhs, const MaterialBatchPlan& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

// 服务器退出指令的固定口令，避免误触。
inline constexpr char kShutdownMagic[] = "SyncPlayerServerShutdown";

// 单例保护：新实例连上控制端口后发送该消息，旧实例应立即退出并释放端口。
struct ShutdownRequest {
    static constexpr MessageType kWireType = MessageType::ShutdownRequest;

    std::string magic;

    auto tie() const { return std::tie(magic); }
    friend bool operator==(const ShutdownRequest& lhs, const ShutdownRequest& rhs)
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

// 房间级 Art-Net 输出配置（服务端 → 主播/分播）。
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

// 灯光库的一条明细（只读）：用于主播/分播展示关联素材与录制区间。
struct LightingLibraryEntry {
    std::string fileName;   // 灯光库文件名（= 素材 id）
    std::string name;       // 关联名称
    std::string materialId; // 关联素材 id；未关联为空
    std::uint16_t frameRateX100 = 0;
    std::vector<std::uint16_t> universes;
    std::uint64_t durationUs = 0;
    std::int64_t startPointUs = 0; // 起播点（相对素材的时间）
    std::int64_t stopPointUs = 0;  // 停止点（= 起播点 + 时长，服务端持久化）

    auto tie() const
    {
        return std::tie(fileName, name, materialId, frameRateX100, universes,
                        durationUs, startPointUs, stopPointUs);
    }
    friend bool operator==(const LightingLibraryEntry& lhs, const LightingLibraryEntry& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

// 灯光库全量列表（服务端 → 客户端）。灯光库变化或新会话加入时下发。
struct LightingLibrary {
    static constexpr MessageType kWireType = MessageType::LightingLibrary;

    std::vector<LightingLibraryEntry> entries;

    auto tie() const { return std::tie(entries); }
    friend bool operator==(const LightingLibrary& lhs, const LightingLibrary& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

// 服务端 → 单个客户端：设置该连接本地音量（逐端，不影响房间其他端）。
// 服务端不保存 token 明文，因此下行不带 AuthBlock：连接已认证即身份可信。
struct SetPortVolume {
    static constexpr MessageType kWireType = MessageType::SetPortVolume;

    std::uint8_t volume = 100;  // 0..100
    bool muted = false;

    auto tie() const { return std::tie(volume, muted); }
    friend bool operator==(const SetPortVolume& lhs, const SetPortVolume& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

// 客户端 → 服务端：回执当前实际生效的音量/静音，服务端据此刷新会话表。
struct PortVolumeReport {
    static constexpr MessageType kWireType = MessageType::PortVolumeReport;

    AuthBlock auth;
    std::uint8_t volume = 100;  // 0..100
    bool muted = false;

    auto tie() const { return std::tie(auth, volume, muted); }
    friend bool operator==(const PortVolumeReport& lhs, const PortVolumeReport& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

// 服务端 → 单个客户端：管理员将该端移出房间，随后服务端关闭连接。
// 客户端收到后不退出程序，等 3 秒重连服务器，但不得自动重新进房。
struct SessionKicked {
    static constexpr MessageType kWireType = MessageType::SessionKicked;

    // 1=管理员踢出；保留其他取值用于后续扩展。
    std::uint8_t reason = 1;

    auto tie() const { return std::tie(reason); }
    friend bool operator==(const SessionKicked& lhs, const SessionKicked& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

// 服务端 → 单个客户端（v5.4）：手动触发「灯光复位到初始状态」。
// 本协议层只承载命令，不定义复位语义；由客户端把命令转给灯光 SDK 执行。
struct LightingResetToInitialState {
    static constexpr MessageType kWireType = MessageType::LightingResetToInitialState;

    auto tie() const { return std::tie(); }
    friend bool operator==(const LightingResetToInitialState&,
                           const LightingResetToInitialState&)
    {
        return true;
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
    PlaylistUpdate,
    Ready,
    AllReady,
    Scheduled,
    Stopped,
    Timecode,
    HostCommand,
    HostCommandResult,
    ControlEvent,
    HostPlaybackSnapshot,
    MaterialBegin,
    MaterialChunk,
    MaterialEnd,
    MaterialRequest,
    MaterialData,
    MaterialListRequest,
    MaterialList,
    MaterialListChanged,
    MaterialDelete,
    MaterialSelect,
    MaterialOperationResult,
    MaterialCancel,
    MaterialBatchManifest,
    MaterialBatchPlan,
    ShutdownRequest,
    LightingConfig,
    SetPortVolume,
    PortVolumeReport,
    LightingLibrary,
    SessionKicked,
    LightingResetToInitialState,
    PlaybackFinished,
    PlaybackFinishedAck,
    HostAck>;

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
