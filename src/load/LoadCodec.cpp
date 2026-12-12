#include "SharePanel/Load/LoadCodec.h"

#include <algorithm>
#include <cstring>
#include <set>

#include "Crc32C.h"
#include "LittleEndian.h"
#include "SharePanel/Load/LoadSchemaRegistry.h"

namespace sc::load {
namespace {

using sc::detail::crc32c;
using sc::detail::readLe;
using sc::detail::writeLe;

CodecResult<EncodeOutput> encodeError(CodecStatus status,
                                      const std::string& message,
                                      std::size_t offset = 0,
                                      std::uint16_t fieldId = 0) {
    Diagnostic diagnostic;
    diagnostic.status = status;
    diagnostic.message = message;
    diagnostic.offset = offset;
    diagnostic.fieldId = fieldId;
    return {status, {}, diagnostic};
}

CodecResult<DecodeOutput> decodeError(CodecStatus status,
                                      const std::string& message,
                                      std::size_t offset = 0,
                                      std::uint16_t fieldId = 0) {
    Diagnostic diagnostic;
    diagnostic.status = status;
    diagnostic.message = message;
    diagnostic.offset = offset;
    diagnostic.fieldId = fieldId;
    return {status, {}, diagnostic};
}

std::size_t fixedFieldLength(LoadFieldType type) {
    switch (type) {
    case LoadFieldType::U8:
    case LoadFieldType::I8:
        return 1;
    case LoadFieldType::U16:
    case LoadFieldType::I16:
        return 2;
    case LoadFieldType::U32:
    case LoadFieldType::I32:
    case LoadFieldType::F32:
        return 4;
    case LoadFieldType::U64:
    case LoadFieldType::I64:
    case LoadFieldType::F64:
    case LoadFieldType::TimestampUs:
        return 8;
    case LoadFieldType::Uuid:
        return 16;
    case LoadFieldType::Bytes:
    case LoadFieldType::Utf8:
    case LoadFieldType::Custom:
        return 0;
    }
    return 0;
}

bool isKnownFieldType(std::uint8_t type) {
    switch (static_cast<LoadFieldType>(type)) {
    case LoadFieldType::U8:
    case LoadFieldType::U16:
    case LoadFieldType::U32:
    case LoadFieldType::U64:
    case LoadFieldType::I8:
    case LoadFieldType::I16:
    case LoadFieldType::I32:
    case LoadFieldType::I64:
    case LoadFieldType::F32:
    case LoadFieldType::F64:
    case LoadFieldType::TimestampUs:
    case LoadFieldType::Uuid:
    case LoadFieldType::Bytes:
    case LoadFieldType::Utf8:
    case LoadFieldType::Custom:
        return true;
    }
    return false;
}

CodecStatus validateField(const LoadField& field, std::size_t maxValueBytes) {
    if (!isKnownFieldType(static_cast<std::uint8_t>(field.type))) {
        return CodecStatus::InvalidFieldType;
    }
    if (field.value.size() > maxValueBytes) {
        return CodecStatus::FieldTooLarge;
    }

    const std::size_t expected = fixedFieldLength(field.type);
    if (expected != 0 && field.value.size() != expected) {
        return CodecStatus::ValueOutOfRange;
    }
    return CodecStatus::Ok;
}

} // namespace

LoadDataCodec::LoadDataCodec(std::shared_ptr<ILoadSchemaRegistry> schemaRegistry)
    : schemaRegistry_(std::move(schemaRegistry)) {}

void LoadDataCodec::setSchemaRegistry(std::shared_ptr<ILoadSchemaRegistry> registry) {
    schemaRegistry_ = std::move(registry);
}

bool LoadDataCodec::isValidProfile(LoadProfile profile) {
    switch (profile) {
    case LoadProfile::K1_32:
    case LoadProfile::K1_16:
    case LoadProfile::K1_8:
        return true;
    }
    return false;
}

std::uint16_t LoadDataCodec::profileCode(LoadProfile profile) {
    return static_cast<std::uint16_t>(profile);
}

LoadProfile LoadDataCodec::profileFromCode(std::uint8_t code) {
    switch (code) {
    case 0: return LoadProfile::K1_32;
    case 1: return LoadProfile::K1_16;
    case 2: return LoadProfile::K1_8;
    default: return static_cast<LoadProfile>(code);
    }
}

ProfileInfo LoadDataCodec::profileInfo(LoadProfile profile) const {
    ProfileInfo info;
    info.profile = profile;
    info.slotHeaderSize = kSlotHeaderSize;
    info.wireBytes = kWireBytes;

    switch (profile) {
    case LoadProfile::K1_32:
        info.slotCount = 32;
        info.slotSize = 32;
        info.maxFieldValueBytes = 32 - kSlotHeaderSize;
        info.maxUserBytes = 32 * info.maxFieldValueBytes;
        break;
    case LoadProfile::K1_16:
        info.slotCount = 16;
        info.slotSize = 64;
        info.maxFieldValueBytes = 64 - kSlotHeaderSize;
        info.maxUserBytes = 16 * info.maxFieldValueBytes;
        break;
    case LoadProfile::K1_8:
        info.slotCount = 8;
        info.slotSize = 128;
        info.maxFieldValueBytes = 128 - kSlotHeaderSize;
        info.maxUserBytes = 8 * info.maxFieldValueBytes;
        break;
    }

    return info;
}

CodecResult<EncodeOutput> LoadDataCodec::encode(const EncodeRequest& request) const {
    const LoadBlock& block = request.block;
    if (!isValidProfile(block.profile)) {
        return encodeError(CodecStatus::UnsupportedProfile, "unsupported load profile");
    }

    const ProfileInfo info = profileInfo(block.profile);
    if (block.fields.size() > info.slotCount) {
        return encodeError(CodecStatus::FieldCountOverflow,
                           "field count exceeds slot count");
    }

    std::set<std::uint16_t> ids;
    for (const auto& field : block.fields) {
        if (field.id == 0) {
            return encodeError(CodecStatus::InvalidArgument,
                               "field id 0 is reserved",
                               0, field.id);
        }
        if (!ids.insert(field.id).second) {
            return encodeError(CodecStatus::DuplicateFieldId,
                               "duplicate field id",
                               0, field.id);
        }
        const CodecStatus fieldStatus = validateField(field, info.maxFieldValueBytes);
        if (fieldStatus != CodecStatus::Ok) {
            return encodeError(fieldStatus, "field validation failed", 0, field.id);
        }
    }

    if (request.validateBySchema && block.schemaId != 0) {
        if (!schemaRegistry_) {
            return encodeError(CodecStatus::SchemaMismatch,
                               "schema validation requested but no registry configured");
        }
        const CodecStatus schemaStatus = schemaRegistry_->validate(block.schemaId, block);
        if (schemaStatus != CodecStatus::Ok) {
            return encodeError(schemaStatus, "schema validation failed");
        }
    }

    std::uint16_t blockFlags = block.flags;
    if (request.appendCrc) {
        blockFlags |= LoadBlockFlag::BlockHasCrc;
    } else {
        blockFlags &= ~static_cast<std::uint16_t>(LoadBlockFlag::BlockHasCrc);
    }
    if (request.validateBySchema && block.schemaId != 0) {
        blockFlags |= LoadBlockFlag::BlockSchemaChecked;
    }

    sc::Bytes out(kBlockHeaderSize + kLogicalBytes, 0);
    writeLe<std::uint16_t>(out.data() + 0, kLoadMagic);
    out[2] = kLoadVersion;
    out[3] = static_cast<std::uint8_t>(block.profile);
    writeLe<std::uint16_t>(out.data() + 4, blockFlags);
    writeLe<std::uint16_t>(out.data() + 6, 0);
    writeLe<std::uint64_t>(out.data() + 8, block.sequence);
    writeLe<std::uint64_t>(out.data() + 16, block.timestampUs);
    writeLe<std::uint32_t>(out.data() + 24, block.sourceId);
    writeLe<std::uint32_t>(out.data() + 28, block.targetId);
    writeLe<std::uint32_t>(out.data() + 32, block.schemaId);
    writeLe<std::uint16_t>(out.data() + 36, static_cast<std::uint16_t>(block.fields.size()));
    writeLe<std::uint16_t>(out.data() + 38, 0);

    std::size_t usedValueBytes = 0;
    for (std::size_t i = 0; i < block.fields.size(); ++i) {
        const auto& field = block.fields[i];
        const std::size_t base = kBlockHeaderSize + i * info.slotSize;
        writeLe<std::uint16_t>(out.data() + base + 0, field.id);
        out[base + 2] = static_cast<std::uint8_t>(field.type);
        out[base + 3] = field.flags;
        writeLe<std::uint16_t>(out.data() + base + 4,
                              static_cast<std::uint16_t>(field.value.size()));
        std::memcpy(out.data() + base + kSlotHeaderSize,
                    field.value.data(),
                    field.value.size());
        usedValueBytes += field.value.size();
    }

    if (request.appendCrc) {
        const std::uint32_t crc = crc32c(out);
        sc::Bytes crcBytes(4, 0);
        writeLe<std::uint32_t>(crcBytes.data(), crc);
        out.insert(out.end(), crcBytes.begin(), crcBytes.end());
    }

    EncodeOutput output;
    output.encoded = out;
    output.profile = block.profile;
    output.profileInfo = info;
    output.usage.usedSlots = block.fields.size();
    output.usage.usedValueBytes = usedValueBytes;
    output.usage.usedSlotBytes = block.fields.size() * info.slotSize;
    output.usage.utilization = info.maxUserBytes == 0
                                   ? 0.0
                                   : static_cast<double>(usedValueBytes) / info.maxUserBytes;

    Diagnostic diagnostic;
    diagnostic.status = CodecStatus::Ok;
    return {CodecStatus::Ok, output, diagnostic};
}

CodecResult<DecodeOutput> LoadDataCodec::decode(const DecodeRequest& request) const {
    constexpr std::size_t kMinWithoutCrc = kBlockHeaderSize + kLogicalBytes;
    if (request.data.size() < kMinWithoutCrc) {
        return decodeError(CodecStatus::TruncatedInput, "input is shorter than 1064 bytes");
    }

    const std::uint16_t magic = readLe<std::uint16_t>(request.data.data() + 0);
    const std::uint8_t version = request.data[2];
    const std::uint8_t profileCode = request.data[3];
    const std::uint16_t blockFlags = readLe<std::uint16_t>(request.data.data() + 4);

    if (magic != kLoadMagic) {
        return decodeError(CodecStatus::InvalidArgument, "invalid load magic");
    }
    if (version != kLoadVersion) {
        return decodeError(CodecStatus::VersionUnsupported, "unsupported load version");
    }

    const LoadProfile profile = profileFromCode(profileCode);
    if (!isValidProfile(profile)) {
        return decodeError(CodecStatus::UnsupportedProfile, "invalid profile code");
    }
    if (request.checkExpectedProfile && profile != request.expectedProfile) {
        return decodeError(CodecStatus::SchemaMismatch, "profile does not match expected profile");
    }

    const bool hasCrc = (blockFlags & LoadBlockFlag::BlockHasCrc) != 0;
    const std::size_t expectedSize = kMinWithoutCrc + (hasCrc ? kBlockCrcSize : 0);
    if (request.data.size() < expectedSize) {
        return decodeError(CodecStatus::TruncatedInput, "CRC is missing");
    }
    if (request.data.size() > expectedSize) {
        return decodeError(CodecStatus::TrailingBytes, "trailing bytes after load block");
    }

    if (request.verifyCrc && hasCrc) {
        const std::uint32_t storedCrc = readLe<std::uint32_t>(
            request.data.data() + kMinWithoutCrc);
        const sc::Bytes body(request.data.begin(), request.data.begin() + kMinWithoutCrc);
        if (crc32c(body) != storedCrc) {
            return decodeError(CodecStatus::CrcMismatch, "load block CRC mismatch");
        }
    }

    const ProfileInfo info = profileInfo(profile);
    const std::uint16_t fieldCount = readLe<std::uint16_t>(request.data.data() + 36);
    if (fieldCount > info.slotCount) {
        return decodeError(CodecStatus::FieldCountOverflow, "field count exceeds slot count");
    }

    LoadBlock block;
    block.profile = profile;
    block.sequence = readLe<std::uint64_t>(request.data.data() + 8);
    block.timestampUs = readLe<std::uint64_t>(request.data.data() + 16);
    block.sourceId = readLe<std::uint32_t>(request.data.data() + 24);
    block.targetId = readLe<std::uint32_t>(request.data.data() + 28);
    block.schemaId = readLe<std::uint32_t>(request.data.data() + 32);
    block.flags = blockFlags;

    std::set<std::uint16_t> ids;
    std::size_t usedValueBytes = 0;

    for (std::size_t i = 0; i < fieldCount; ++i) {
        const std::size_t base = kBlockHeaderSize + i * info.slotSize;
        LoadField field;
        field.id = readLe<std::uint16_t>(request.data.data() + base + 0);
        const std::uint8_t typeValue = request.data[base + 2];
        field.flags = request.data[base + 3];
        const std::uint16_t length = readLe<std::uint16_t>(request.data.data() + base + 4);

        if (!isKnownFieldType(typeValue)) {
            return decodeError(CodecStatus::InvalidFieldType,
                               "unknown field type", base, field.id);
        }
        if (length > info.maxFieldValueBytes) {
            return decodeError(CodecStatus::FieldTooLarge,
                               "field length exceeds slot capacity", base, field.id);
        }
        if (!ids.insert(field.id).second) {
            return decodeError(CodecStatus::DuplicateFieldId,
                               "duplicate field id", base, field.id);
        }

        field.type = static_cast<LoadFieldType>(typeValue);
        field.value.assign(request.data.begin() + static_cast<std::ptrdiff_t>(base + kSlotHeaderSize),
                           request.data.begin() + static_cast<std::ptrdiff_t>(base + kSlotHeaderSize + length));

        const CodecStatus fieldStatus = validateField(field, info.maxFieldValueBytes);
        if (fieldStatus != CodecStatus::Ok) {
            return decodeError(fieldStatus, "field validation failed", base, field.id);
        }

        usedValueBytes += length;
        block.fields.push_back(std::move(field));
    }

    if (request.validateBySchema && block.schemaId != 0) {
        if (!schemaRegistry_) {
            return decodeError(CodecStatus::SchemaMismatch,
                               "schema validation requested but no registry configured");
        }
        const CodecStatus schemaStatus = schemaRegistry_->validate(block.schemaId, block);
        if (schemaStatus != CodecStatus::Ok) {
            return decodeError(schemaStatus, "schema validation failed");
        }
    }

    DecodeOutput output;
    output.block = std::move(block);
    output.profileInfo = info;
    output.usage.usedSlots = fieldCount;
    output.usage.usedValueBytes = usedValueBytes;
    output.usage.usedSlotBytes = fieldCount * info.slotSize;
    output.usage.utilization = info.maxUserBytes == 0
                                   ? 0.0
                                   : static_cast<double>(usedValueBytes) / info.maxUserBytes;

    Diagnostic diagnostic;
    diagnostic.status = CodecStatus::Ok;
    return {CodecStatus::Ok, output, diagnostic};
}

} // namespace sc::load
