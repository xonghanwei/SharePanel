#pragma once

#include <cstdint>
#include <vector>

#include "SharePanel/Core/Types.h"

namespace sc {

enum class PayloadEncoding : std::uint8_t {
    Raw = 0,
    Cbor = 1,
    Json = 2,
    Protobuf = 3,
    Custom = 255
};

enum class PayloadCompression : std::uint8_t {
    None = 0,
    Lz4 = 1,
    Zstd = 2
};

enum class PayloadEncryption : std::uint8_t {
    None = 0,
    AesGcm = 1
};

enum PayloadHeaderFlag : std::uint16_t {
    PayloadHasMeta = 1u << 0,
    PayloadHasAttachments = 1u << 1,
    PayloadCompressed = 1u << 2,
    PayloadEncrypted = 1u << 3,
    PayloadContentCrcValid = 1u << 4
};

enum class PayloadSectionTag : std::uint16_t {
    Meta = 0x0001,
    Body = 0x0002,
    Attachments = 0x0003,
    Extension = 0x0004,
    UserBegin = 0x8000
};

enum PayloadSectionFlag : std::uint16_t {
    SectionCritical = 1u << 0,
    SectionReference = 1u << 1,
    SectionEncrypted = 1u << 2,
    SectionInline = 1u << 3
};

inline constexpr std::uint16_t kPayloadMagic = 0x4250u; // "BP" little endian
inline constexpr std::uint8_t kPayloadVersion = 1;
inline constexpr std::uint32_t kMaxSectionCount = 64;

#pragma pack(push, 1)
struct PayloadHeader {
    std::uint16_t magic = kPayloadMagic;
    std::uint8_t version = kPayloadVersion;
    std::uint8_t encoding = static_cast<std::uint8_t>(PayloadEncoding::Cbor);
    std::uint8_t compression = static_cast<std::uint8_t>(PayloadCompression::None);
    std::uint8_t encryption = static_cast<std::uint8_t>(PayloadEncryption::None);
    std::uint16_t flags = PayloadContentCrcValid;
    std::uint16_t sectionCount = 0;
    std::uint16_t reserved = 0;
    std::uint32_t logicalLength = 0;
    std::uint32_t wireLength = 0;
    std::uint32_t contentCrc = 0;
    std::uint32_t headerCrc = 0;
};
static_assert(sizeof(PayloadHeader) == 28, "PayloadHeader must be 28 bytes");

struct PayloadSectionHeader {
    std::uint16_t tag = 0;
    std::uint16_t flags = 0;
    std::uint32_t length = 0;
};
static_assert(sizeof(PayloadSectionHeader) == 8, "PayloadSectionHeader must be 8 bytes");
#pragma pack(pop)

struct PayloadSection {
    PayloadSectionHeader header;
    Bytes value;
};

struct BusinessPayload {
    PayloadHeader header;
    std::vector<PayloadSection> sections;
};

} // namespace sc
