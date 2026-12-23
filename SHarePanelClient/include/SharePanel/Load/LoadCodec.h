#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "SharePanel/Core/Types.h"

namespace sc::load {

enum class LoadProfile : std::uint8_t {
    K1_32 = 0,
    K1_16 = 1,
    K1_8  = 2
};

enum class LoadFieldType : std::uint8_t {
    U8          = 0x01,
    U16         = 0x02,
    U32         = 0x03,
    U64         = 0x04,
    I8          = 0x05,
    I16         = 0x06,
    I32         = 0x07,
    I64         = 0x08,
    F32         = 0x09,
    F64         = 0x0A,
    TimestampUs = 0x0B,
    Uuid        = 0x0C,
    Bytes       = 0x10,
    Utf8        = 0x11,
    Custom      = 0xFF
};

enum LoadFieldFlag : std::uint8_t {
    FieldCritical  = 1u << 0,
    FieldCompressed = 1u << 1,
    FieldReference = 1u << 2,
    FieldSigned    = 1u << 3,
    FieldInline    = 1u << 4
};

enum LoadBlockFlag : std::uint16_t {
    BlockHasCrc        = 1u << 0,
    BlockSchemaChecked = 1u << 1
};

inline constexpr std::uint16_t kLoadMagic = 0x444Cu; // "LD"
inline constexpr std::uint8_t kLoadVersion = 1;
inline constexpr std::uint16_t kBlockHeaderSize = 40;
inline constexpr std::uint16_t kSlotHeaderSize = 6;
inline constexpr std::uint16_t kLogicalBytes = 1024;
inline constexpr std::uint16_t kBlockCrcSize = 4;
inline constexpr std::uint16_t kWireBytes = kBlockHeaderSize + kLogicalBytes + kBlockCrcSize;

struct ProfileInfo {
    LoadProfile profile = LoadProfile::K1_16;
    std::uint16_t slotCount = 0;
    std::uint16_t slotSize = 0;
    std::uint16_t slotHeaderSize = kSlotHeaderSize;
    std::uint16_t maxFieldValueBytes = 0;
    std::uint32_t maxUserBytes = 0;
    std::uint32_t wireBytes = kWireBytes;
};

struct LoadField {
    std::uint16_t id = 0;
    LoadFieldType type = LoadFieldType::Bytes;
    std::uint8_t flags = 0;
    sc::Bytes value;
};

struct LoadBlock {
    LoadProfile profile = LoadProfile::K1_16;
    std::uint64_t sequence = 0;
    std::uint64_t timestampUs = 0;
    std::uint32_t sourceId = 0;
    std::uint32_t targetId = 0;
    std::uint32_t schemaId = 0;
    std::uint16_t flags = LoadBlockFlag::BlockHasCrc;
    std::vector<LoadField> fields;
};

struct CapacityUsage {
    std::size_t usedSlots = 0;
    std::size_t usedValueBytes = 0;
    std::size_t usedSlotBytes = 0;
    double utilization = 0.0;
};

enum class CodecStatus {
    Ok,
    InvalidArgument,
    UnsupportedProfile,
    FieldCountOverflow,
    FieldTooLarge,
    DuplicateFieldId,
    InvalidFieldType,
    ValueOutOfRange,
    SchemaMismatch,
    CrcMismatch,
    TruncatedInput,
    TrailingBytes,
    VersionUnsupported,
    UnknownField,
    InternalError
};

inline const char* codecStatusName(CodecStatus status) {
    switch (status) {
    case CodecStatus::Ok: return "Ok";
    case CodecStatus::InvalidArgument: return "InvalidArgument";
    case CodecStatus::UnsupportedProfile: return "UnsupportedProfile";
    case CodecStatus::FieldCountOverflow: return "FieldCountOverflow";
    case CodecStatus::FieldTooLarge: return "FieldTooLarge";
    case CodecStatus::DuplicateFieldId: return "DuplicateFieldId";
    case CodecStatus::InvalidFieldType: return "InvalidFieldType";
    case CodecStatus::ValueOutOfRange: return "ValueOutOfRange";
    case CodecStatus::SchemaMismatch: return "SchemaMismatch";
    case CodecStatus::CrcMismatch: return "CrcMismatch";
    case CodecStatus::TruncatedInput: return "TruncatedInput";
    case CodecStatus::TrailingBytes: return "TrailingBytes";
    case CodecStatus::VersionUnsupported: return "VersionUnsupported";
    case CodecStatus::UnknownField: return "UnknownField";
    case CodecStatus::InternalError: return "InternalError";
    }
    return "Unknown";
}

struct Diagnostic {
    CodecStatus status = CodecStatus::Ok;
    std::string message;
    std::size_t offset = 0;
    std::uint16_t fieldId = 0;
};

template <typename T>
struct CodecResult {
    CodecStatus status = CodecStatus::InternalError;
    T value{};
    Diagnostic diagnostic;

    bool ok() const { return status == CodecStatus::Ok; }
};

struct EncodeRequest {
    LoadBlock block;
    bool appendCrc = true;
    bool validateBySchema = true;
};

struct EncodeOutput {
    sc::Bytes encoded;
    LoadProfile profile = LoadProfile::K1_16;
    ProfileInfo profileInfo{};
    CapacityUsage usage;
};

struct DecodeRequest {
    sc::Bytes data;
    bool verifyCrc = true;
    bool validateBySchema = true;
    LoadProfile expectedProfile = LoadProfile::K1_16;
    bool checkExpectedProfile = false;
};

struct DecodeOutput {
    LoadBlock block;
    ProfileInfo profileInfo{};
    CapacityUsage usage;
};

struct FieldDefinition {
    std::uint16_t id = 0;
    std::string name;
    LoadFieldType type = LoadFieldType::Bytes;
    bool critical = false;
    std::uint64_t minValue = 0;
    std::uint64_t maxValue = 0;
    std::size_t maxBytes = 0;
};

struct LoadSchema {
    std::uint32_t schemaId = 0;
    std::string name;
    std::vector<FieldDefinition> fields;
};

class ILoadSchemaRegistry {
public:
    virtual ~ILoadSchemaRegistry() = default;

    virtual CodecStatus registerSchema(const LoadSchema& schema) = 0;
    virtual bool hasSchema(std::uint32_t schemaId) const = 0;
    virtual CodecStatus validate(std::uint32_t schemaId,
                                 const LoadBlock& block) const = 0;
};

class ILoadDataEncoder {
public:
    virtual ~ILoadDataEncoder() = default;

    virtual CodecResult<EncodeOutput> encode(const EncodeRequest& request) const = 0;
    virtual ProfileInfo profileInfo(LoadProfile profile) const = 0;
};

class ILoadDataDecoder {
public:
    virtual ~ILoadDataDecoder() = default;

    virtual CodecResult<DecodeOutput> decode(const DecodeRequest& request) const = 0;
};

class ILoadDataCodec : public ILoadDataEncoder, public ILoadDataDecoder {
public:
    virtual ~ILoadDataCodec() = default;
};

class LoadDataCodec final : public ILoadDataCodec {
public:
    explicit LoadDataCodec(std::shared_ptr<ILoadSchemaRegistry> schemaRegistry = nullptr);

    CodecResult<EncodeOutput> encode(const EncodeRequest& request) const override;
    CodecResult<DecodeOutput> decode(const DecodeRequest& request) const override;
    ProfileInfo profileInfo(LoadProfile profile) const override;

    void setSchemaRegistry(std::shared_ptr<ILoadSchemaRegistry> registry);

    static bool isValidProfile(LoadProfile profile);
    static std::uint16_t profileCode(LoadProfile profile);
    static LoadProfile profileFromCode(std::uint8_t code);

private:
    std::shared_ptr<ILoadSchemaRegistry> schemaRegistry_;
};

} // namespace sc::load
