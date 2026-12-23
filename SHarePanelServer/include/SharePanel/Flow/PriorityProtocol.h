#pragma once

#include <cstddef>
#include <cstdint>

#include "SharePanel/Core/Message.h"
#include "SharePanel/Core/Types.h"

namespace sc::priority {

inline constexpr std::uint32_t kBidMagic = 0x50424431u;    // "PBD1"
inline constexpr std::uint32_t kResultMagic = 0x50525354u; // "PRST"
inline constexpr std::uint8_t kProtocolVersion = 1;
inline constexpr std::size_t kBidPayloadSize = 36;
inline constexpr std::size_t kResultPayloadSize = 54;

enum class PriorityLevel : std::uint8_t {
    BestEffort = 0,
    Normal = 1,
    High = 2,
    Critical = 3
};

enum class ResultCode : std::uint8_t {
    Grant = 0,
    Defer = 1,
    Deny = 2
};

enum class ReasonCode : std::uint8_t {
    None = 0,
    InvalidMessage,
    ClientNotRegistered,
    IntervalViolation,
    DuplicateSequence,
    Flood,
    QuotaExceeded,
    TokenExpired,
    Banned,
    NoCapacity
};

inline const char* resultCodeName(ResultCode code) {
    switch (code) {
    case ResultCode::Grant: return "Grant";
    case ResultCode::Defer: return "Defer";
    case ResultCode::Deny: return "Deny";
    }
    return "Unknown";
}

inline const char* reasonName(ReasonCode code) {
    switch (code) {
    case ReasonCode::None: return "None";
    case ReasonCode::InvalidMessage: return "InvalidMessage";
    case ReasonCode::ClientNotRegistered: return "ClientNotRegistered";
    case ReasonCode::IntervalViolation: return "IntervalViolation";
    case ReasonCode::DuplicateSequence: return "DuplicateSequence";
    case ReasonCode::Flood: return "Flood";
    case ReasonCode::QuotaExceeded: return "QuotaExceeded";
    case ReasonCode::TokenExpired: return "TokenExpired";
    case ReasonCode::Banned: return "Banned";
    case ReasonCode::NoCapacity: return "NoCapacity";
    }
    return "Unknown";
}

struct PriorityBid {
    std::uint32_t magic = kBidMagic;
    std::uint8_t version = kProtocolVersion;
    std::uint8_t flags = 0;
    std::uint32_t clientId = 0;
    std::uint64_t bidSeq = 0;
    std::uint8_t desiredLevel = static_cast<std::uint8_t>(PriorityLevel::Normal);
    std::uint8_t reserved[3] = {0, 0, 0};
    std::uint64_t waitHintUs = 0;
    std::uint32_t dataSizeHint = 0;
    std::uint16_t crc16 = 0;
};

struct PriorityResult {
    std::uint32_t magic = kResultMagic;
    std::uint32_t clientId = 0;
    std::uint64_t bidSeq = 0;
    std::uint8_t resultCode = static_cast<std::uint8_t>(ResultCode::Deny);
    std::uint8_t grantedLevel = static_cast<std::uint8_t>(PriorityLevel::Normal);
    std::uint8_t reasonCode = static_cast<std::uint8_t>(ReasonCode::None);
    std::uint8_t reserved = 0;
    std::uint64_t tokenId = 0;
    std::uint64_t windowStartUs = 0;
    std::uint64_t windowEndUs = 0;
    std::uint64_t nextBidUs = 0;
    std::uint16_t crc16 = 0;
};

class IPriorityProtocolCodec {
public:
    virtual ~IPriorityProtocolCodec() = default;

    virtual Result<Bytes> encodeBid(const PriorityBid& bid) const = 0;
    virtual Result<PriorityBid> decodeBid(const Bytes& data) const = 0;
    virtual Result<Bytes> encodeResult(const PriorityResult& result) const = 0;
    virtual Result<PriorityResult> decodeResult(const Bytes& data) const = 0;
};

class PriorityProtocolCodec final : public IPriorityProtocolCodec {
public:
    Result<Bytes> encodeBid(const PriorityBid& bid) const override;
    Result<PriorityBid> decodeBid(const Bytes& data) const override;
    Result<Bytes> encodeResult(const PriorityResult& result) const override;
    Result<PriorityResult> decodeResult(const Bytes& data) const override;
};

bool validateBidShape(const PriorityBid& bid);
bool validateResultShape(const PriorityResult& result);

Result<Bytes> encodeBidControl(const PriorityBid& bid);
Result<PriorityBid> decodeBidControl(const Bytes& data);
Result<Bytes> encodeResultControl(const PriorityResult& result);
Result<PriorityResult> decodeResultControl(const Bytes& data);

Result<Message> makeBidMessage(std::uint32_t clientId,
                               const PriorityBid& bid,
                               std::uint64_t nowUs,
                               std::uint64_t seq,
                               std::uint32_t messageId);
Result<Message> makeResultMessage(std::uint32_t targetId,
                                  const PriorityResult& result,
                                  std::uint64_t nowUs,
                                  std::uint64_t seq,
                                  std::uint32_t messageId);

Result<PriorityBid> bidFromMessage(const Message& message);
Result<PriorityResult> resultFromMessage(const Message& message);

Bytes makeTokenSection(std::uint64_t tokenId);
bool tokenFromMessage(const Message& message, std::uint64_t& tokenId);

} // namespace sc::priority
