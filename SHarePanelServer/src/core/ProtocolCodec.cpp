#include "SharePanel/Core/ProtocolCodec.h"

#include <algorithm>
#include <cstring>

#include "SharePanel/Core/BodyGuardValidator.h"
#include "SharePanel/Core/BusinessPayloadCodec.h"
#include "Crc32C.h"
#include "LittleEndian.h"

namespace sc {
namespace {

Bytes encodeHeaderLe(const MessageHeader& h) {
    Bytes out(sizeof(MessageHeader), 0);
    detail::writeLe<std::uint32_t>(out.data() + 0, h.magic);
    out[4] = h.version;
    out[5] = h.headerLen;
    detail::writeLe<std::uint16_t>(out.data() + 6, h.flags);
    out[8] = h.type;
    out[9] = h.delivery;
    out[10] = h.qos;
    out[11] = h.priority;
    detail::writeLe<std::uint64_t>(out.data() + 12, h.seq);
    detail::writeLe<std::uint64_t>(out.data() + 20, h.timestampUs);
    detail::writeLe<std::uint32_t>(out.data() + 28, h.senderId);
    detail::writeLe<std::uint32_t>(out.data() + 32, h.targetId);
    detail::writeLe<std::uint32_t>(out.data() + 36, h.groupId);
    detail::writeLe<std::uint32_t>(out.data() + 40, h.payloadLen);
    detail::writeLe<std::uint32_t>(out.data() + 44, h.wireLen);
    detail::writeLe<std::uint32_t>(out.data() + 48, h.messageId);
    detail::writeLe<std::uint16_t>(out.data() + 52, h.fragmentIndex);
    detail::writeLe<std::uint16_t>(out.data() + 54, h.fragmentCount);
    detail::writeLe<std::uint32_t>(out.data() + 56, h.fragmentOffset);
    detail::writeLe<std::uint32_t>(out.data() + 60, h.deadlineDeltaUs);
    detail::writeLe<std::uint32_t>(out.data() + 64, h.headerCrc);
    detail::writeLe<std::uint32_t>(out.data() + 68, h.payloadCrc);
    return out;
}

MessageHeader decodeHeaderLe(const Bytes& data) {
    MessageHeader h;
    h.magic = detail::readLe<std::uint32_t>(data.data() + 0);
    h.version = data[4];
    h.headerLen = data[5];
    h.flags = detail::readLe<std::uint16_t>(data.data() + 6);
    h.type = data[8];
    h.delivery = data[9];
    h.qos = data[10];
    h.priority = data[11];
    h.seq = detail::readLe<std::uint64_t>(data.data() + 12);
    h.timestampUs = detail::readLe<std::uint64_t>(data.data() + 20);
    h.senderId = detail::readLe<std::uint32_t>(data.data() + 28);
    h.targetId = detail::readLe<std::uint32_t>(data.data() + 32);
    h.groupId = detail::readLe<std::uint32_t>(data.data() + 36);
    h.payloadLen = detail::readLe<std::uint32_t>(data.data() + 40);
    h.wireLen = detail::readLe<std::uint32_t>(data.data() + 44);
    h.messageId = detail::readLe<std::uint32_t>(data.data() + 48);
    h.fragmentIndex = detail::readLe<std::uint16_t>(data.data() + 52);
    h.fragmentCount = detail::readLe<std::uint16_t>(data.data() + 54);
    h.fragmentOffset = detail::readLe<std::uint32_t>(data.data() + 56);
    h.deadlineDeltaUs = detail::readLe<std::uint32_t>(data.data() + 60);
    h.headerCrc = detail::readLe<std::uint32_t>(data.data() + 64);
    h.payloadCrc = detail::readLe<std::uint32_t>(data.data() + 68);
    return h;
}

} // namespace

ProtocolCodec::ProtocolCodec()
    : guardValidator_(std::make_shared<BodyGuardValidator>()),
      payloadCodec_(std::make_shared<BusinessPayloadCodec>()) {}

void ProtocolCodec::setBodyGuardValidator(std::shared_ptr<IBodyGuardValidator> validator) {
    if (validator) {
        guardValidator_ = std::move(validator);
    }
}

void ProtocolCodec::setBusinessPayloadCodec(std::shared_ptr<IBusinessPayloadCodec> codec) {
    if (codec) {
        payloadCodec_ = std::move(codec);
    }
}

Result<Bytes> ProtocolCodec::encodeHeader(const MessageHeader& header) const {
    MessageHeader h = header;
    h.magic = kMessageMagic;
    h.version = kMessageVersion;
    h.headerLen = kMessageHeaderSize;
    h.headerCrc = 0;

    Bytes raw = encodeHeaderLe(h);
    Bytes crcInput(raw.begin(), raw.begin() + 64);
    h.headerCrc = detail::crc32c(crcInput);

    return {ErrorCode::Ok, encodeHeaderLe(h)};
}

Result<MessageHeader> ProtocolCodec::decodeHeader(const Bytes& data) const {
    if (data.size() < sizeof(MessageHeader)) {
        return {ErrorCode::InvalidHeader, {}};
    }

    MessageHeader h = decodeHeaderLe(data);
    if (h.magic != kMessageMagic || h.headerLen != kMessageHeaderSize) {
        return {ErrorCode::InvalidHeader, {}};
    }

    Bytes crcInput(data.begin(), data.begin() + 64);
    if (detail::crc32c(crcInput) != h.headerCrc) {
        return {ErrorCode::CrcFailed, {}};
    }

    return {ErrorCode::Ok, h};
}

Result<Bytes> ProtocolCodec::encodeMessageBody(const MessageDestination& destination,
                                               const Bytes& wirePayload) const {
    Bytes guard = guardValidator_->makeGuard();
    Bytes out;
    out.reserve(guard.size() + sizeof(MessageDestination) + wirePayload.size());
    out.insert(out.end(), guard.begin(), guard.end());

    Bytes dest(4, 0);
    detail::writeLe<std::uint32_t>(dest.data(), destination.destinationId);
    out.insert(out.end(), dest.begin(), dest.end());
    out.insert(out.end(), wirePayload.begin(), wirePayload.end());

    return {ErrorCode::Ok, out};
}

Result<std::pair<MessageDestination, Bytes>> ProtocolCodec::decodeMessageBody(
    const Bytes& body) const {
    if (body.size() < sizeof(MessageBodyGuard) + sizeof(MessageDestination)) {
        return {ErrorCode::InvalidBodyGuard, {}};
    }

    MessageBodyGuard guard;
    std::memcpy(&guard, body.data(), sizeof(guard));
    if (!guardValidator_->validate(guard)) {
        return {ErrorCode::InvalidBodyGuard, {}};
    }

    MessageDestination destination;
    destination.destinationId = detail::readLe<std::uint32_t>(
        body.data() + sizeof(MessageBodyGuard));

    Bytes wirePayload(body.begin() + sizeof(MessageBodyGuard) + sizeof(MessageDestination),
                      body.end());
    return {ErrorCode::Ok, {destination, wirePayload}};
}

Result<Bytes> ProtocolCodec::encodeFullMessage(const Message& message) const {
    auto sectionsResult = payloadCodec_->encodeSections(message.businessPayload);
    if (!sectionsResult.ok()) {
        return {sectionsResult.error, {}};
    }

    auto wireResult = payloadCodec_->encode(message.businessPayload);
    if (!wireResult.ok()) {
        return {wireResult.error, {}};
    }

    auto bodyResult = encodeMessageBody(message.destination, wireResult.value);
    if (!bodyResult.ok()) {
        return {bodyResult.error, {}};
    }

    MessageHeader header = message.header;
    header.flags |= FlagHasBodyGuard | FlagHasDestination;
    header.payloadLen = static_cast<std::uint32_t>(sizeof(PayloadHeader) + sectionsResult.value.size());
    header.wireLen = static_cast<std::uint32_t>(bodyResult.value.size());
    header.payloadCrc = detail::crc32c(bodyResult.value);
    if (header.fragmentCount == 0) {
        header.fragmentCount = 1;
    }

    auto headerResult = encodeHeader(header);
    if (!headerResult.ok()) {
        return {headerResult.error, {}};
    }

    Bytes out = headerResult.value;
    out.insert(out.end(), bodyResult.value.begin(), bodyResult.value.end());
    return {ErrorCode::Ok, out};
}

Result<Message> ProtocolCodec::decodeFullMessage(const Bytes& datagram) const {
    auto headerResult = decodeHeader(
        Bytes(datagram.begin(), datagram.begin() + std::min<std::size_t>(datagram.size(), sizeof(MessageHeader))));
    if (!headerResult.ok()) {
        return {headerResult.error, {}};
    }
    if (datagram.size() < sizeof(MessageHeader)) {
        return {ErrorCode::InvalidHeader, {}};
    }

    MessageHeader header = headerResult.value;
    Bytes body(datagram.begin() + sizeof(MessageHeader), datagram.end());
    if (body.size() != header.wireLen) {
        return {ErrorCode::InvalidPayload, {}};
    }

    auto bodyResult = decodeMessageBody(body);
    if (!bodyResult.ok()) {
        return {bodyResult.error, {}};
    }

    if (detail::crc32c(body) != header.payloadCrc) {
        return {ErrorCode::CrcFailed, {}};
    }

    auto payloadResult = payloadCodec_->decode(bodyResult.value.second);
    if (!payloadResult.ok()) {
        return {payloadResult.error, {}};
    }

    Message message;
    message.header = header;
    std::memcpy(&message.guard, body.data(), sizeof(MessageBodyGuard));
    message.destination = bodyResult.value.first;
    message.wirePayload = bodyResult.value.second;
    auto logical = payloadCodec_->encodeSections(payloadResult.value);
    if (logical.ok()) {
        message.logicalPayload = logical.value;
    }
    message.businessPayload = payloadResult.value;
    return {ErrorCode::Ok, message};
}

} // namespace sc
