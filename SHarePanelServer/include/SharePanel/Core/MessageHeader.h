#pragma once

#include <cstddef>
#include <cstdint>

namespace sc {

enum class DeliveryMode : std::uint8_t {
    Unicast = 0,
    Broadcast = 1,
    Multicast = 2
};

enum class QosLevel : std::uint8_t {
    BestEffort = 0,
    AckNack = 1,
    Reliable = 2
};

enum class MessageType : std::uint8_t {
    Data = 1,
    Register = 2,
    Heartbeat = 3,
    JoinGroup = 4,
    LeaveGroup = 5,
    Ack = 6,
    Nack = 7,
    Credit = 8,
    Error = 9,
    PriorityBid = 10,
    PriorityResult = 11
};

enum HeaderFlag : std::uint16_t {
    FlagFragmented   = 1u << 0,
    FlagCompressed   = 1u << 1,
    FlagEncrypted    = 1u << 2,
    FlagAckRequired  = 1u << 3,
    FlagOrdered      = 1u << 4,
    FlagControl      = 1u << 5,
    FlagServerFanout = 1u << 6,
    FlagHasDestination = 1u << 7,
    FlagHasBodyGuard   = 1u << 8,
    FlagPriorityGrant  = 1u << 9
};

inline constexpr std::uint32_t kMessageMagic = 0x31434853u; // "SHC1" little endian
inline constexpr std::uint8_t kMessageVersion = 2;
inline constexpr std::uint8_t kMessageHeaderSize = 72;
inline constexpr std::uint32_t kServerId = 0;
inline constexpr std::uint32_t kGroupAll = 1;
inline constexpr std::uint32_t kAllReceivers = 0;
inline constexpr const char* kRejectReasonClientLimit = "client_limit_reached";
inline constexpr std::size_t kMaxClientCount = 35;
inline constexpr std::uint8_t kTcpControlReject = 1;
inline constexpr const char* kDefaultHeartbeatReplySuffix = "!!";
inline constexpr std::uint32_t kDefaultHeartbeatIntervalMs = 15000;
inline constexpr std::uint32_t kMinHeartbeatIntervalMs = 15000;

#pragma pack(push, 1)
struct MessageHeader {
    std::uint32_t magic = kMessageMagic;
    std::uint8_t version = kMessageVersion;
    std::uint8_t headerLen = kMessageHeaderSize;
    std::uint16_t flags = FlagHasBodyGuard | FlagHasDestination;

    std::uint8_t type = static_cast<std::uint8_t>(MessageType::Data);
    std::uint8_t delivery = static_cast<std::uint8_t>(DeliveryMode::Unicast);
    std::uint8_t qos = static_cast<std::uint8_t>(QosLevel::AckNack);
    std::uint8_t priority = 4;

    std::uint64_t seq = 0;
    std::uint64_t timestampUs = 0;

    std::uint32_t senderId = 0;
    std::uint32_t targetId = 0;
    std::uint32_t groupId = 0;

    std::uint32_t payloadLen = 0;
    std::uint32_t wireLen = 0;
    std::uint32_t messageId = 0;

    std::uint16_t fragmentIndex = 0;
    std::uint16_t fragmentCount = 1;
    std::uint32_t fragmentOffset = 0;
    std::uint32_t deadlineDeltaUs = 50000;

    std::uint32_t headerCrc = 0;
    std::uint32_t payloadCrc = 0;
};
#pragma pack(pop)

static_assert(sizeof(MessageHeader) == 72, "MessageHeader must be 72 bytes");

} // namespace sc
