#include "SharePanel/Core/BusinessPayloadCodec.h"

#include <utility>

#include "lz4.h"
#include "zstd.h"

#include "Crc32C.h"
#include "LittleEndian.h"

namespace sc {
namespace {

constexpr std::uint32_t kMaxLogicalPayloadBytes = 64u * 1024u * 1024u;
constexpr int kZstdCompressionLevel = 3;

bool isSupportedCompression(std::uint8_t compression) {
    switch (static_cast<PayloadCompression>(compression)) {
    case PayloadCompression::None:
    case PayloadCompression::Lz4:
    case PayloadCompression::Zstd:
        return true;
    default:
        return false;
    }
}

Result<Bytes> compressSections(const Bytes& input, PayloadCompression compression) {
    switch (compression) {
    case PayloadCompression::None:
        return {ErrorCode::Ok, input};
    case PayloadCompression::Lz4: {
        if (input.size() > static_cast<std::size_t>(0x7FFFFFFF)) {
            return {ErrorCode::InvalidPayload, {}};
        }
        const int bound = LZ4_compressBound(static_cast<int>(input.size()));
        if (bound <= 0) {
            return {ErrorCode::InvalidPayload, {}};
        }
        Bytes out(static_cast<std::size_t>(bound));
        const int written = LZ4_compress_default(
            reinterpret_cast<const char*>(input.data()),
            reinterpret_cast<char*>(out.data()),
            static_cast<int>(input.size()), bound);
        if (written <= 0) {
            return {ErrorCode::InternalError, {}};
        }
        out.resize(static_cast<std::size_t>(written));
        return {ErrorCode::Ok, std::move(out)};
    }
    case PayloadCompression::Zstd: {
        const std::size_t bound = ZSTD_compressBound(input.size());
        if (ZSTD_isError(bound)) {
            return {ErrorCode::InternalError, {}};
        }
        Bytes out(bound);
        const std::size_t written = ZSTD_compress(
            out.data(), out.size(), input.data(), input.size(),
            kZstdCompressionLevel);
        if (ZSTD_isError(written)) {
            return {ErrorCode::InternalError, {}};
        }
        out.resize(written);
        return {ErrorCode::Ok, std::move(out)};
    }
    }
    return {ErrorCode::Unsupported, {}};
}

Result<Bytes> decompressSections(const Bytes& input,
                                 PayloadCompression compression,
                                 std::uint32_t logicalLength) {
    if (logicalLength == 0 || logicalLength > kMaxLogicalPayloadBytes) {
        return {ErrorCode::InvalidPayload, {}};
    }

    switch (compression) {
    case PayloadCompression::None:
        if (input.size() != logicalLength) {
            return {ErrorCode::InvalidPayload, {}};
        }
        return {ErrorCode::Ok, input};
    case PayloadCompression::Lz4: {
        if (input.size() > static_cast<std::size_t>(0x7FFFFFFF)) {
            return {ErrorCode::InvalidPayload, {}};
        }
        Bytes out(logicalLength);
        const int written = LZ4_decompress_safe(
            reinterpret_cast<const char*>(input.data()),
            reinterpret_cast<char*>(out.data()),
            static_cast<int>(input.size()),
            static_cast<int>(logicalLength));
        if (written < 0 || static_cast<std::uint32_t>(written) != logicalLength) {
            return {ErrorCode::InvalidPayload, {}};
        }
        return {ErrorCode::Ok, std::move(out)};
    }
    case PayloadCompression::Zstd: {
        Bytes out(logicalLength);
        const std::size_t written = ZSTD_decompress(
            out.data(), out.size(), input.data(), input.size());
        if (ZSTD_isError(written) || written != logicalLength) {
            return {ErrorCode::InvalidPayload, {}};
        }
        return {ErrorCode::Ok, std::move(out)};
    }
    }
    return {ErrorCode::Unsupported, {}};
}

Bytes encodeHeaderBytes(const PayloadHeader& header) {
    Bytes out(sizeof(PayloadHeader), 0);
    detail::writeLe<std::uint16_t>(out.data() + 0, header.magic);
    out[2] = header.version;
    out[3] = header.encoding;
    out[4] = header.compression;
    out[5] = header.encryption;
    detail::writeLe<std::uint16_t>(out.data() + 6, header.flags);
    detail::writeLe<std::uint16_t>(out.data() + 8, header.sectionCount);
    detail::writeLe<std::uint16_t>(out.data() + 10, header.reserved);
    detail::writeLe<std::uint32_t>(out.data() + 12, header.logicalLength);
    detail::writeLe<std::uint32_t>(out.data() + 16, header.wireLength);
    detail::writeLe<std::uint32_t>(out.data() + 20, header.contentCrc);
    detail::writeLe<std::uint32_t>(out.data() + 24, header.headerCrc);
    return out;
}

PayloadHeader decodeHeaderBytes(const Bytes& data) {
    PayloadHeader header;
    header.magic = detail::readLe<std::uint16_t>(data.data() + 0);
    header.version = data[2];
    header.encoding = data[3];
    header.compression = data[4];
    header.encryption = data[5];
    header.flags = detail::readLe<std::uint16_t>(data.data() + 6);
    header.sectionCount = detail::readLe<std::uint16_t>(data.data() + 8);
    header.reserved = detail::readLe<std::uint16_t>(data.data() + 10);
    header.logicalLength = detail::readLe<std::uint32_t>(data.data() + 12);
    header.wireLength = detail::readLe<std::uint32_t>(data.data() + 16);
    header.contentCrc = detail::readLe<std::uint32_t>(data.data() + 20);
    header.headerCrc = detail::readLe<std::uint32_t>(data.data() + 24);
    return header;
}

} // namespace

BusinessPayload BusinessPayloadCodec::makeSimple(const Bytes& body,
                                                 PayloadEncoding encoding) {
    BusinessPayload payload;
    payload.header.encoding = static_cast<std::uint8_t>(encoding);

    PayloadSection section;
    section.header.tag = static_cast<std::uint16_t>(PayloadSectionTag::Body);
    section.header.flags = SectionCritical | SectionInline;
    section.header.length = static_cast<std::uint32_t>(body.size());
    section.value = body;
    payload.sections.push_back(section);
    return payload;
}

Result<Bytes> BusinessPayloadCodec::encodeSections(const BusinessPayload& payload) const {
    if (payload.sections.empty() || payload.sections.size() > kMaxSectionCount) {
        return {ErrorCode::InvalidPayload, {}};
    }

    Bytes out;
    for (const auto& section : payload.sections) {
        if (section.value.size() > 0xFFFFFFFFull) {
            return {ErrorCode::InvalidPayload, {}};
        }
        Bytes header(8, 0);
        detail::writeLe<std::uint16_t>(header.data() + 0, section.header.tag);
        detail::writeLe<std::uint16_t>(header.data() + 2, section.header.flags);
        detail::writeLe<std::uint32_t>(header.data() + 4,
                                      static_cast<std::uint32_t>(section.value.size()));
        out.insert(out.end(), header.begin(), header.end());
        out.insert(out.end(), section.value.begin(), section.value.end());
    }
    return {ErrorCode::Ok, out};
}

Result<BusinessPayload> BusinessPayloadCodec::decodeSections(const Bytes& sectionsWire) const {
    BusinessPayload payload;
    std::size_t offset = 0;

    while (offset < sectionsWire.size()) {
        if (sectionsWire.size() - offset < 8) {
            return {ErrorCode::InvalidPayload, {}};
        }

        PayloadSectionHeader header;
        header.tag = detail::readLe<std::uint16_t>(sectionsWire.data() + offset);
        header.flags = detail::readLe<std::uint16_t>(sectionsWire.data() + offset + 2);
        header.length = detail::readLe<std::uint32_t>(sectionsWire.data() + offset + 4);
        offset += 8;

        if (header.length > sectionsWire.size() - offset) {
            return {ErrorCode::InvalidPayload, {}};
        }

        PayloadSection section;
        section.header = header;
        section.value.assign(sectionsWire.begin() + static_cast<std::ptrdiff_t>(offset),
                             sectionsWire.begin() + static_cast<std::ptrdiff_t>(offset + header.length));
        payload.sections.push_back(section);
        offset += header.length;

        if (payload.sections.size() > kMaxSectionCount) {
            return {ErrorCode::InvalidPayload, {}};
        }
    }

    bool hasBody = false;
    for (const auto& section : payload.sections) {
        if (section.header.tag == static_cast<std::uint16_t>(PayloadSectionTag::Body)) {
            if (hasBody) {
                return {ErrorCode::InvalidPayload, {}};
            }
            hasBody = true;
        }
    }
    if (!hasBody) {
        return {ErrorCode::InvalidPayload, {}};
    }

    payload.header.sectionCount = static_cast<std::uint16_t>(payload.sections.size());
    return {ErrorCode::Ok, payload};
}

Result<Bytes> BusinessPayloadCodec::encode(const BusinessPayload& payload) const {
    if (payload.header.encryption != static_cast<std::uint8_t>(PayloadEncryption::None) ||
        (payload.header.flags & PayloadEncrypted) != 0) {
        return {ErrorCode::Unsupported, {}};
    }
    if (!isSupportedCompression(payload.header.compression)) {
        return {ErrorCode::Unsupported, {}};
    }

    auto logicalResult = encodeSections(payload);
    if (!logicalResult.ok()) {
        return {logicalResult.error, {}};
    }

    const auto compression = static_cast<PayloadCompression>(payload.header.compression);
    auto compressedResult = compressSections(logicalResult.value, compression);
    if (!compressedResult.ok()) {
        return {compressedResult.error, {}};
    }

    PayloadHeader header = payload.header;
    header.magic = kPayloadMagic;
    header.version = kPayloadVersion;
    header.flags &= static_cast<std::uint16_t>(~PayloadCompressed);
    if (compression != PayloadCompression::None) {
        header.flags |= PayloadCompressed;
    }
    header.flags |= PayloadContentCrcValid;
    header.sectionCount = static_cast<std::uint16_t>(payload.sections.size());
    header.reserved = 0;
    header.logicalLength = static_cast<std::uint32_t>(logicalResult.value.size());
    header.wireLength = static_cast<std::uint32_t>(compressedResult.value.size());
    header.contentCrc = detail::crc32c(logicalResult.value);
    header.headerCrc = 0;

    Bytes headerBytes = encodeHeaderBytes(header);
    Bytes crcInput(headerBytes.begin(), headerBytes.begin() + 24);
    header.headerCrc = detail::crc32c(crcInput);
    headerBytes = encodeHeaderBytes(header);

    Bytes out = headerBytes;
    out.insert(out.end(), compressedResult.value.begin(), compressedResult.value.end());
    return {ErrorCode::Ok, out};
}

Result<BusinessPayload> BusinessPayloadCodec::decode(const Bytes& wirePayload) const {
    if (wirePayload.size() < sizeof(PayloadHeader)) {
        return {ErrorCode::InvalidPayload, {}};
    }

    PayloadHeader header = decodeHeaderBytes(wirePayload);
    if (header.magic != kPayloadMagic || header.version != kPayloadVersion) {
        return {ErrorCode::InvalidPayload, {}};
    }
    if (!isSupportedCompression(header.compression)) {
        return {ErrorCode::Unsupported, {}};
    }
    if (header.encryption != static_cast<std::uint8_t>(PayloadEncryption::None) ||
        (header.flags & PayloadEncrypted) != 0) {
        return {ErrorCode::Unsupported, {}};
    }

    const auto compression = static_cast<PayloadCompression>(header.compression);
    const bool compressedFlag = (header.flags & PayloadCompressed) != 0;
    if (compressedFlag != (compression != PayloadCompression::None)) {
        return {ErrorCode::InvalidPayload, {}};
    }
    if (header.logicalLength == 0 || header.logicalLength > kMaxLogicalPayloadBytes) {
        return {ErrorCode::InvalidPayload, {}};
    }

    Bytes crcInput(wirePayload.begin(), wirePayload.begin() + 24);
    if (detail::crc32c(crcInput) != header.headerCrc) {
        return {ErrorCode::CrcFailed, {}};
    }

    Bytes wireSections(wirePayload.begin() + sizeof(PayloadHeader), wirePayload.end());
    if (wireSections.size() != header.wireLength) {
        return {ErrorCode::InvalidPayload, {}};
    }

    auto logicalResult = decompressSections(wireSections, compression, header.logicalLength);
    if (!logicalResult.ok()) {
        return {logicalResult.error, {}};
    }
    if ((header.flags & PayloadContentCrcValid) &&
        detail::crc32c(logicalResult.value) != header.contentCrc) {
        return {ErrorCode::CrcFailed, {}};
    }

    auto sectionsResult = decodeSections(logicalResult.value);
    if (!sectionsResult.ok()) {
        return {sectionsResult.error, {}};
    }

    BusinessPayload payload = sectionsResult.value;
    payload.header = header;
    return {ErrorCode::Ok, payload};
}

} // namespace sc
