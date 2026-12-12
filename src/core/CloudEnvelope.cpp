#include "SharePanel/Core/CloudEnvelope.h"

#include <limits>
#include <utility>

#include "Crc32C.h"
#include "LittleEndian.h"

namespace sc {
namespace {

constexpr std::size_t kHeaderSize = 82;
constexpr std::size_t kTrailerSize = 4;
constexpr std::uint32_t kMagic = 0x45564E43u;

constexpr std::size_t kOffMagic = 0;
constexpr std::size_t kOffVersion = 4;
constexpr std::size_t kOffTransport = 5;
constexpr std::size_t kOffEnvelopeIdNum = 8;
constexpr std::size_t kOffStreamKey = 16;
constexpr std::size_t kOffSourceClientId = 24;
constexpr std::size_t kOffTargetId = 28;
constexpr std::size_t kOffGroupId = 32;
constexpr std::size_t kOffDestinationId = 36;
constexpr std::size_t kOffTimestampUs = 40;
constexpr std::size_t kOffServerSeq = 48;
constexpr std::size_t kOffPayloadEncoding = 56;
constexpr std::size_t kOffTtlUs = 60;
constexpr std::size_t kOffFlags = 68;
constexpr std::size_t kOffEnvelopeIdLen = 72;
constexpr std::size_t kOffPayloadLen = 74;
constexpr std::size_t kOffHeaderCrc = 78;

bool validTransport(std::uint8_t transport) {
    return transport <= static_cast<std::uint8_t>(TransportType::Local);
}

} // namespace

Result<Bytes> encodeCloudEnvelope(const CloudEnvelope& envelope) {
    if (envelope.version == 0 || envelope.version > kCloudEnvelopeVersion) {
        return {ErrorCode::InvalidHeader, {}};
    }
    const auto transport = static_cast<std::uint8_t>(envelope.transportType);
    if (!validTransport(transport)) {
        return {ErrorCode::InvalidHeader, {}};
    }
    if (envelope.envelopeId.size() >
        static_cast<std::size_t>(std::numeric_limits<std::uint16_t>::max())) {
        return {ErrorCode::InvalidPayload, {}};
    }
    if (envelope.logicalPayload.size() >
        static_cast<std::size_t>(std::numeric_limits<std::uint32_t>::max())) {
        return {ErrorCode::InvalidPayload, {}};
    }

    Bytes header(kHeaderSize, 0);
    detail::writeLe<std::uint32_t>(header.data() + kOffMagic, kMagic);
    header[kOffVersion] = envelope.version;
    header[kOffTransport] = transport;
    detail::writeLe<std::uint64_t>(header.data() + kOffEnvelopeIdNum,
                                   envelope.envelopeIdNum);
    detail::writeLe<std::uint64_t>(header.data() + kOffStreamKey,
                                   envelope.streamKey);
    detail::writeLe<std::uint32_t>(header.data() + kOffSourceClientId,
                                   envelope.sourceClientId);
    detail::writeLe<std::uint32_t>(header.data() + kOffTargetId,
                                   envelope.targetId);
    detail::writeLe<std::uint32_t>(header.data() + kOffGroupId,
                                   envelope.groupId);
    detail::writeLe<std::uint32_t>(header.data() + kOffDestinationId,
                                   envelope.destinationId);
    detail::writeLe<std::uint64_t>(header.data() + kOffTimestampUs,
                                   envelope.timestampUs);
    detail::writeLe<std::uint64_t>(header.data() + kOffServerSeq,
                                   envelope.serverSeq);
    header[kOffPayloadEncoding] = envelope.payloadEncoding;
    detail::writeLe<std::uint64_t>(header.data() + kOffTtlUs, envelope.ttlUs);
    detail::writeLe<std::uint32_t>(header.data() + kOffFlags, envelope.flags);
    detail::writeLe<std::uint16_t>(
        header.data() + kOffEnvelopeIdLen,
        static_cast<std::uint16_t>(envelope.envelopeId.size()));
    detail::writeLe<std::uint32_t>(
        header.data() + kOffPayloadLen,
        static_cast<std::uint32_t>(envelope.logicalPayload.size()));

    const Bytes headerCrcInput(header.begin(), header.begin() + kOffHeaderCrc);
    detail::writeLe<std::uint32_t>(header.data() + kOffHeaderCrc,
                                   detail::crc32c(headerCrcInput));

    Bytes out;
    out.reserve(kHeaderSize + envelope.envelopeId.size() +
                envelope.logicalPayload.size() + kTrailerSize);
    out.insert(out.end(), header.begin(), header.end());
    out.insert(out.end(), envelope.envelopeId.begin(), envelope.envelopeId.end());
    out.insert(out.end(), envelope.logicalPayload.begin(),
               envelope.logicalPayload.end());

    out.insert(out.end(), kTrailerSize, 0);
    const Bytes crcInput(out.begin(), out.end() - kTrailerSize);
    detail::writeLe<std::uint32_t>(out.data() + out.size() - kTrailerSize,
                                   detail::crc32c(crcInput));
    return {ErrorCode::Ok, std::move(out)};
}

Result<CloudEnvelope> decodeCloudEnvelope(const Bytes& wire) {
    if (wire.size() < kHeaderSize + kTrailerSize) {
        return {ErrorCode::InvalidHeader, {}};
    }
    if (detail::readLe<std::uint32_t>(wire.data() + kOffMagic) != kMagic) {
        return {ErrorCode::InvalidHeader, {}};
    }

    const std::uint8_t version = wire[kOffVersion];
    if (version == 0 || version > kCloudEnvelopeVersion) {
        return {ErrorCode::InvalidHeader, {}};
    }
    const std::uint8_t transport = wire[kOffTransport];
    if (!validTransport(transport)) {
        return {ErrorCode::InvalidHeader, {}};
    }

    const Bytes headerCrcInput(wire.begin(), wire.begin() + kOffHeaderCrc);
    if (detail::crc32c(headerCrcInput) !=
        detail::readLe<std::uint32_t>(wire.data() + kOffHeaderCrc)) {
        return {ErrorCode::CrcFailed, {}};
    }

    const auto idLen = static_cast<std::size_t>(
        detail::readLe<std::uint16_t>(wire.data() + kOffEnvelopeIdLen));
    const auto payloadLen = static_cast<std::size_t>(
        detail::readLe<std::uint32_t>(wire.data() + kOffPayloadLen));
    const std::size_t expected =
        kHeaderSize + idLen + payloadLen + kTrailerSize;
    if (wire.size() != expected) {
        return {ErrorCode::InvalidHeader, {}};
    }

    const Bytes crcInput(wire.begin(), wire.begin() + expected - kTrailerSize);
    if (detail::crc32c(crcInput) !=
        detail::readLe<std::uint32_t>(wire.data() + expected - kTrailerSize)) {
        return {ErrorCode::CrcFailed, {}};
    }

    CloudEnvelope envelope;
    envelope.version = version;
    envelope.transportType = static_cast<TransportType>(transport);
    envelope.envelopeId.assign(
        reinterpret_cast<const char*>(wire.data() + kHeaderSize), idLen);
    envelope.envelopeIdNum =
        detail::readLe<std::uint64_t>(wire.data() + kOffEnvelopeIdNum);
    envelope.streamKey =
        detail::readLe<std::uint64_t>(wire.data() + kOffStreamKey);
    envelope.sourceClientId =
        detail::readLe<std::uint32_t>(wire.data() + kOffSourceClientId);
    envelope.targetId =
        detail::readLe<std::uint32_t>(wire.data() + kOffTargetId);
    envelope.groupId =
        detail::readLe<std::uint32_t>(wire.data() + kOffGroupId);
    envelope.destinationId =
        detail::readLe<std::uint32_t>(wire.data() + kOffDestinationId);
    envelope.timestampUs =
        detail::readLe<std::uint64_t>(wire.data() + kOffTimestampUs);
    envelope.serverSeq =
        detail::readLe<std::uint64_t>(wire.data() + kOffServerSeq);
    envelope.payloadEncoding = wire[kOffPayloadEncoding];
    envelope.logicalPayload.assign(
        wire.begin() + static_cast<std::ptrdiff_t>(kHeaderSize + idLen),
        wire.begin() +
            static_cast<std::ptrdiff_t>(kHeaderSize + idLen + payloadLen));
    envelope.ttlUs = detail::readLe<std::uint64_t>(wire.data() + kOffTtlUs);
    envelope.flags = detail::readLe<std::uint32_t>(wire.data() + kOffFlags);
    return {ErrorCode::Ok, std::move(envelope)};
}

} // namespace sc
