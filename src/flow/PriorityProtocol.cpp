#include "SharePanel/Flow/PriorityProtocol.h"

#include <algorithm>

#include "SharePanel/Core/BusinessPayloadCodec.h"
#include "../core/LittleEndian.h"

namespace sc::priority {
namespace {

std::uint16_t crc16Ccitt(const std::uint8_t* data, std::size_t size) {
    std::uint16_t crc = 0xFFFFu;
    for (std::size_t i = 0; i < size; ++i) {
        crc ^= static_cast<std::uint16_t>(static_cast<std::uint16_t>(data[i]) << 8);
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc & 0x8000u) ? static_cast<std::uint16_t>((crc << 1) ^ 0x1021u)
                                  : static_cast<std::uint16_t>(crc << 1);
        }
    }
    return crc;
}

bool findSectionValue(const Message& message,
                      PayloadSectionTag tag,
                      Bytes& value) {
    for (const auto& section : message.businessPayload.sections) {
        if (section.header.tag == static_cast<std::uint16_t>(tag)) {
            value = section.value;
            return true;
        }
    }
    return false;
}

} // namespace

bool validateBidShape(const PriorityBid& bid) {
    return bid.magic == kBidMagic && bid.version == kProtocolVersion &&
           bid.flags == 0 && bid.clientId != 0 && bid.bidSeq != 0 &&
           bid.desiredLevel <= static_cast<std::uint8_t>(PriorityLevel::Critical) &&
           bid.reserved[0] == 0 && bid.reserved[1] == 0 && bid.reserved[2] == 0;
}

bool validateResultShape(const PriorityResult& result) {
    return result.magic == kResultMagic &&
           result.reserved == 0 &&
           result.resultCode <= static_cast<std::uint8_t>(ResultCode::Deny) &&
           result.grantedLevel <= static_cast<std::uint8_t>(PriorityLevel::Critical) &&
           result.reasonCode <= static_cast<std::uint8_t>(ReasonCode::NoCapacity);
}

Result<Bytes> encodeBidControl(const PriorityBid& bid) {
    Bytes out(kBidPayloadSize, 0);
    detail::writeLe<std::uint32_t>(out.data() + 0, bid.magic);
    out[4] = bid.version;
    out[5] = bid.flags;
    detail::writeLe<std::uint32_t>(out.data() + 6, bid.clientId);
    detail::writeLe<std::uint64_t>(out.data() + 10, bid.bidSeq);
    out[18] = bid.desiredLevel;
    out[19] = bid.reserved[0];
    out[20] = bid.reserved[1];
    out[21] = bid.reserved[2];
    detail::writeLe<std::uint64_t>(out.data() + 22, bid.waitHintUs);
    detail::writeLe<std::uint32_t>(out.data() + 30, bid.dataSizeHint);
    detail::writeLe<std::uint16_t>(out.data() + 34,
                                   crc16Ccitt(out.data(), kBidPayloadSize - 2));
    return {ErrorCode::Ok, out};
}

Result<PriorityBid> decodeBidControl(const Bytes& data) {
    if (data.size() != kBidPayloadSize) {
        return {ErrorCode::InvalidPayload, {}};
    }

    PriorityBid bid;
    bid.magic = detail::readLe<std::uint32_t>(data.data() + 0);
    bid.version = data[4];
    bid.flags = data[5];
    bid.clientId = detail::readLe<std::uint32_t>(data.data() + 6);
    bid.bidSeq = detail::readLe<std::uint64_t>(data.data() + 10);
    bid.desiredLevel = data[18];
    bid.reserved[0] = data[19];
    bid.reserved[1] = data[20];
    bid.reserved[2] = data[21];
    bid.waitHintUs = detail::readLe<std::uint64_t>(data.data() + 22);
    bid.dataSizeHint = detail::readLe<std::uint32_t>(data.data() + 30);
    bid.crc16 = detail::readLe<std::uint16_t>(data.data() + 34);

    if (crc16Ccitt(data.data(), kBidPayloadSize - 2) != bid.crc16) {
        return {ErrorCode::CrcFailed, {}};
    }
    if (!validateBidShape(bid)) {
        return {ErrorCode::InvalidPayload, {}};
    }
    return {ErrorCode::Ok, bid};
}

Result<Bytes> encodeResultControl(const PriorityResult& result) {
    Bytes out(kResultPayloadSize, 0);
    detail::writeLe<std::uint32_t>(out.data() + 0, result.magic);
    detail::writeLe<std::uint32_t>(out.data() + 4, result.clientId);
    detail::writeLe<std::uint64_t>(out.data() + 8, result.bidSeq);
    out[16] = result.resultCode;
    out[17] = result.grantedLevel;
    out[18] = result.reasonCode;
    out[19] = result.reserved;
    detail::writeLe<std::uint64_t>(out.data() + 20, result.tokenId);
    detail::writeLe<std::uint64_t>(out.data() + 28, result.windowStartUs);
    detail::writeLe<std::uint64_t>(out.data() + 36, result.windowEndUs);
    detail::writeLe<std::uint64_t>(out.data() + 44, result.nextBidUs);
    detail::writeLe<std::uint16_t>(out.data() + 52,
                                   crc16Ccitt(out.data(), kResultPayloadSize - 2));
    return {ErrorCode::Ok, out};
}

Result<PriorityResult> decodeResultControl(const Bytes& data) {
    if (data.size() != kResultPayloadSize) {
        return {ErrorCode::InvalidPayload, {}};
    }

    PriorityResult result;
    result.magic = detail::readLe<std::uint32_t>(data.data() + 0);
    result.clientId = detail::readLe<std::uint32_t>(data.data() + 4);
    result.bidSeq = detail::readLe<std::uint64_t>(data.data() + 8);
    result.resultCode = data[16];
    result.grantedLevel = data[17];
    result.reasonCode = data[18];
    result.reserved = data[19];
    result.tokenId = detail::readLe<std::uint64_t>(data.data() + 20);
    result.windowStartUs = detail::readLe<std::uint64_t>(data.data() + 28);
    result.windowEndUs = detail::readLe<std::uint64_t>(data.data() + 36);
    result.nextBidUs = detail::readLe<std::uint64_t>(data.data() + 44);
    result.crc16 = detail::readLe<std::uint16_t>(data.data() + 52);

    if (crc16Ccitt(data.data(), kResultPayloadSize - 2) != result.crc16) {
        return {ErrorCode::CrcFailed, {}};
    }
    if (!validateResultShape(result)) {
        return {ErrorCode::InvalidPayload, {}};
    }
    return {ErrorCode::Ok, result};
}

Result<Bytes> PriorityProtocolCodec::encodeBid(const PriorityBid& bid) const {
    return encodeBidControl(bid);
}

Result<PriorityBid> PriorityProtocolCodec::decodeBid(const Bytes& data) const {
    return decodeBidControl(data);
}

Result<Bytes> PriorityProtocolCodec::encodeResult(const PriorityResult& result) const {
    return encodeResultControl(result);
}

Result<PriorityResult> PriorityProtocolCodec::decodeResult(const Bytes& data) const {
    return decodeResultControl(data);
}

Result<Message> makeBidMessage(std::uint32_t clientId,
                               const PriorityBid& bid,
                               std::uint64_t nowUs,
                               std::uint64_t seq,
                               std::uint32_t messageId) {
    auto encoded = encodeBidControl(bid);
    if (!encoded.ok()) {
        return {encoded.error, {}};
    }

    Message message;
    message.header.senderId = clientId;
    message.header.targetId = kServerId;
    message.header.type = static_cast<std::uint8_t>(MessageType::PriorityBid);
    message.header.delivery = static_cast<std::uint8_t>(DeliveryMode::Unicast);
    message.header.qos = static_cast<std::uint8_t>(QosLevel::Reliable);
    message.header.flags |= FlagControl;
    message.header.seq = seq;
    message.header.timestampUs = nowUs;
    message.header.messageId = messageId;
    message.businessPayload = BusinessPayloadCodec::makeSimple(encoded.value, PayloadEncoding::Raw);
    return {ErrorCode::Ok, message};
}

Result<Message> makeResultMessage(std::uint32_t targetId,
                                  const PriorityResult& result,
                                  std::uint64_t nowUs,
                                  std::uint64_t seq,
                                  std::uint32_t messageId) {
    auto encoded = encodeResultControl(result);
    if (!encoded.ok()) {
        return {encoded.error, {}};
    }

    Message message;
    message.header.senderId = kServerId;
    message.header.targetId = targetId;
    message.header.type = static_cast<std::uint8_t>(MessageType::PriorityResult);
    message.header.delivery = static_cast<std::uint8_t>(DeliveryMode::Unicast);
    message.header.qos = static_cast<std::uint8_t>(QosLevel::Reliable);
    message.header.flags |= FlagControl;
    message.header.seq = seq;
    message.header.timestampUs = nowUs;
    message.header.messageId = messageId;
    message.businessPayload = BusinessPayloadCodec::makeSimple(encoded.value, PayloadEncoding::Raw);
    return {ErrorCode::Ok, message};
}

Result<PriorityBid> bidFromMessage(const Message& message) {
    Bytes value;
    if (!findSectionValue(message, PayloadSectionTag::Body, value)) {
        return {ErrorCode::InvalidPayload, {}};
    }
    return decodeBidControl(value);
}

Result<PriorityResult> resultFromMessage(const Message& message) {
    Bytes value;
    if (!findSectionValue(message, PayloadSectionTag::Body, value)) {
        return {ErrorCode::InvalidPayload, {}};
    }
    return decodeResultControl(value);
}

Bytes makeTokenSection(std::uint64_t tokenId) {
    Bytes out(8, 0);
    detail::writeLe<std::uint64_t>(out.data(), tokenId);
    return out;
}

bool tokenFromMessage(const Message& message, std::uint64_t& tokenId) {
    Bytes value;
    if (!findSectionValue(message, PayloadSectionTag::Meta, value) || value.size() != 8) {
        return false;
    }
    tokenId = detail::readLe<std::uint64_t>(value.data());
    return true;
}

} // namespace sc::priority
