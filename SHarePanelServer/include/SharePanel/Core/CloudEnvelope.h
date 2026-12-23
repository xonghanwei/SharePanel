#pragma once

#include <cstdint>
#include <string>

#include "SharePanel/Core/Types.h"

namespace sc {

enum class TransportType : std::uint8_t {
    Mqtt = 0,
    WebSocket = 1,
    Http = 2,
    Local = 3
};

inline constexpr std::uint8_t kCloudEnvelopeVersion = 1;

struct CloudEnvelope {
    std::uint8_t version = kCloudEnvelopeVersion;
    TransportType transportType = TransportType::Local;

    std::string envelopeId;
    std::uint64_t envelopeIdNum = 0;

    std::uint64_t streamKey = 0;
    std::uint32_t sourceClientId = 0;
    std::uint32_t targetId = 0;
    std::uint32_t groupId = 0;
    std::uint32_t destinationId = 0;
    std::uint64_t timestampUs = 0;
    std::uint64_t serverSeq = 0;
    std::uint8_t payloadEncoding = 0;
    Bytes logicalPayload;
    std::uint64_t ttlUs = 0;
    std::uint32_t flags = 0;
};

Result<Bytes> encodeCloudEnvelope(const CloudEnvelope& envelope);
Result<CloudEnvelope> decodeCloudEnvelope(const Bytes& wire);

} // namespace sc
