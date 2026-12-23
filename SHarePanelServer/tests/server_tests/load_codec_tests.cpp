#include "load_codec_tests.h"

#include <cassert>
#include <cstring>
#include <iostream>
#include <memory>
#include <string>

#include "SharePanel/Load/LoadCodec.h"
#include "SharePanel/Load/LoadCodecRegistry.h"
#include "SharePanel/Load/LoadSchemaRegistry.h"
#include "SharePanel/SDK/SharePanelServerSdk.h"

using namespace sc::load;

namespace sc::tests {
namespace {

Bytes leBytes(std::uint64_t value, std::size_t size) {
    Bytes out(size, 0);
    for (std::size_t i = 0; i < size; ++i) {
        out[i] = static_cast<std::uint8_t>((value >> (i * 8)) & 0xFFu);
    }
    return out;
}

LoadBlock basicBlock(LoadProfile profile) {
    LoadBlock block;
    block.profile = profile;
    block.sequence = 12345;
    block.timestampUs = 987654321;
    block.sourceId = 10;
    block.targetId = 11;
    return block;
}

void testProfileInfo() {
    LoadDataCodec codec;

    auto p32 = codec.profileInfo(LoadProfile::K1_32);
    assert(p32.slotCount == 32);
    assert(p32.slotSize == 32);
    assert(p32.maxFieldValueBytes == 26);
    assert(p32.maxUserBytes == 832);
    assert(p32.wireBytes == 1068);

    auto p16 = codec.profileInfo(LoadProfile::K1_16);
    assert(p16.slotCount == 16);
    assert(p16.slotSize == 64);
    assert(p16.maxFieldValueBytes == 58);
    assert(p16.maxUserBytes == 928);

    auto p8 = codec.profileInfo(LoadProfile::K1_8);
    assert(p8.slotCount == 8);
    assert(p8.slotSize == 128);
    assert(p8.maxFieldValueBytes == 122);
    assert(p8.maxUserBytes == 976);
}

void roundTrip(LoadProfile profile, std::size_t fieldCount, std::size_t valueSize) {
    LoadDataCodec codec;
    LoadBlock block = basicBlock(profile);
    block.schemaId = 0;

    for (std::size_t i = 0; i < fieldCount; ++i) {
        LoadField field;
        field.id = static_cast<std::uint16_t>(0x1000 + i);
        field.type = LoadFieldType::Bytes;
        field.flags = FieldInline;
        field.value.assign(valueSize, static_cast<std::uint8_t>(i + 1));
        block.fields.push_back(field);
    }

    auto encoded = codec.encode({block, true, false});
    assert(encoded.ok());
    assert(encoded.value.encoded.size() == 1068);
    assert(encoded.value.usage.usedSlots == fieldCount);

    DecodeRequest request;
    request.data = encoded.value.encoded;
    request.checkExpectedProfile = true;
    request.expectedProfile = profile;
    request.validateBySchema = false;

    auto decoded = codec.decode(request);
    assert(decoded.ok());
    assert(decoded.value.block.profile == profile);
    assert(decoded.value.block.sequence == block.sequence);
    assert(decoded.value.block.fields.size() == fieldCount);
    assert(decoded.value.block.fields.front().value == block.fields.front().value);
}

void testAllProfilesRoundTrip() {
    roundTrip(LoadProfile::K1_32, 32, 26);
    roundTrip(LoadProfile::K1_16, 16, 58);
    roundTrip(LoadProfile::K1_8, 8, 122);
}

void testFieldTypes() {
    LoadDataCodec codec;
    LoadBlock block = basicBlock(LoadProfile::K1_16);

    LoadField u16;
    u16.id = 0x0001;
    u16.type = LoadFieldType::U16;
    u16.value = leBytes(0x1234, 2);
    block.fields.push_back(u16);

    LoadField u64;
    u64.id = 0x0002;
    u64.type = LoadFieldType::U64;
    u64.value = leBytes(0x0102030405060708ull, 8);
    block.fields.push_back(u64);

    LoadField i32;
    i32.id = 0x0003;
    i32.type = LoadFieldType::I32;
    std::int32_t negative = -42;
    i32.value.resize(4);
    std::memcpy(i32.value.data(), &negative, 4);
    block.fields.push_back(i32);

    LoadField utf8;
    utf8.id = 0x0004;
    utf8.type = LoadFieldType::Utf8;
    const std::string text = "hello";
    utf8.value.assign(text.begin(), text.end());
    block.fields.push_back(utf8);

    LoadField timestamp;
    timestamp.id = 0x0005;
    timestamp.type = LoadFieldType::TimestampUs;
    timestamp.value = leBytes(1700000000000000ull, 8);
    block.fields.push_back(timestamp);

    auto encoded = codec.encode({block, true, false});
    assert(encoded.ok());

    auto decoded = codec.decode({encoded.value.encoded, true, false});
    assert(decoded.ok());
    assert(decoded.value.block.fields.size() == 5);
    assert(decoded.value.block.fields[0].value == u16.value);
    assert(decoded.value.block.fields[1].value == u64.value);
    assert(decoded.value.block.fields[2].value == i32.value);
    assert(decoded.value.block.fields[3].value == utf8.value);
    assert(decoded.value.block.fields[4].value == timestamp.value);
}

void testDuplicatesAndLimits() {
    LoadDataCodec codec;

    {
        LoadBlock block = basicBlock(LoadProfile::K1_16);
        LoadField a;
        a.id = 0x1000;
        a.type = LoadFieldType::U8;
        a.value = {1};
        LoadField b = a;
        block.fields.push_back(a);
        block.fields.push_back(b);
        auto result = codec.encode({block, true, false});
        assert(result.status == CodecStatus::DuplicateFieldId);
    }

    {
        LoadBlock block = basicBlock(LoadProfile::K1_8);
        for (int i = 0; i < 9; ++i) {
            LoadField field;
            field.id = static_cast<std::uint16_t>(0x1000 + i);
            field.type = LoadFieldType::U8;
            field.value = {1};
            block.fields.push_back(field);
        }
        auto result = codec.encode({block, true, false});
        assert(result.status == CodecStatus::FieldCountOverflow);
    }

    {
        LoadBlock block = basicBlock(LoadProfile::K1_32);
        LoadField field;
        field.id = 0x1000;
        field.type = LoadFieldType::Bytes;
        field.value.assign(27, 0xAA);
        block.fields.push_back(field);
        auto result = codec.encode({block, true, false});
        assert(result.status == CodecStatus::FieldTooLarge);
    }

    {
        LoadBlock block = basicBlock(LoadProfile::K1_16);
        LoadField field;
        field.id = 0x1000;
        field.type = LoadFieldType::U32;
        field.value = {1, 2, 3};
        block.fields.push_back(field);
        auto result = codec.encode({block, true, false});
        assert(result.status == CodecStatus::ValueOutOfRange);
    }
}

void testCorruptionDetection() {
    LoadDataCodec codec;
    LoadBlock block = basicBlock(LoadProfile::K1_16);
    LoadField field;
    field.id = 0x1000;
    field.type = LoadFieldType::Bytes;
    field.value = {1, 2, 3, 4};
    block.fields.push_back(field);

    auto encoded = codec.encode({block, true, false});
    assert(encoded.ok());

    {
        auto data = encoded.value.encoded;
        data[100] ^= 0x01;
        auto result = codec.decode({data, true, false});
        assert(result.status == CodecStatus::CrcMismatch);
    }

    {
        auto data = encoded.value.encoded;
        data[0] ^= 0x01;
        auto result = codec.decode({data, true, false});
        assert(result.status == CodecStatus::InvalidArgument);
    }

    {
        auto data = encoded.value.encoded;
        data[2] = 2;
        auto result = codec.decode({data, true, false});
        assert(result.status == CodecStatus::VersionUnsupported);
    }

    {
        auto data = encoded.value.encoded;
        data.resize(data.size() - 1);
        auto result = codec.decode({data, true, false});
        assert(result.status == CodecStatus::TruncatedInput);
    }

    {
        auto data = encoded.value.encoded;
        data.push_back(0);
        auto result = codec.decode({data, true, false});
        assert(result.status == CodecStatus::TrailingBytes);
    }
}

void testSchemaRegistry() {
    auto registry = std::make_shared<LoadSchemaRegistry>();
    LoadSchema schema;
    schema.schemaId = 9001;
    schema.name = "unit-test";

    FieldDefinition required;
    required.id = 0x1000;
    required.name = "payload";
    required.type = LoadFieldType::Bytes;
    required.critical = true;
    required.maxBytes = 32;
    schema.fields.push_back(required);

    assert(registry->registerSchema(schema) == CodecStatus::Ok);
    assert(registry->registerSchema(schema) == CodecStatus::InvalidArgument);

    LoadDataCodec codec(registry);
    LoadBlock block = basicBlock(LoadProfile::K1_16);
    block.schemaId = 9001;

    LoadField field;
    field.id = 0x1000;
    field.type = LoadFieldType::Bytes;
    field.value = {1, 2, 3};
    block.fields.push_back(field);

    auto encoded = codec.encode({block, true, true});
    assert(encoded.ok());
    auto decoded = codec.decode({encoded.value.encoded, true, true});
    assert(decoded.ok());

    LoadBlock missing = block;
    missing.fields.clear();
    auto failed = codec.encode({missing, true, true});
    assert(failed.status == CodecStatus::SchemaMismatch);
}

void testCodecRegistry() {
    LoadCodecRegistry reg;
    auto codec = std::make_shared<LoadDataCodec>();

    assert(reg.registerCodec(1, "native", codec) == CodecStatus::Ok);
    assert(reg.registerCodec(1, "duplicate", codec) == CodecStatus::InvalidArgument);
    assert(reg.registerCodec(2, "", codec) == CodecStatus::InvalidArgument);
    assert(reg.registerCodec(3, "null-codec", nullptr) == CodecStatus::InvalidArgument);

    assert(reg.findCodec(1) == codec);
    assert(reg.findCodec("native") == codec);
    assert(reg.hasCodec(1));
    assert(reg.findCodec(999) == nullptr);
    assert(reg.findCodec("nope") == nullptr);
    assert(!reg.hasCodec(999));

    assert(reg.registerCodec(7, "seven", codec) == CodecStatus::Ok);
    const auto list = reg.listCodecs();
    assert(list.size() == 2);
    assert(list[0].protocolId == 1);
    assert(list[0].name == "native");
    assert(list[1].protocolId == 7);
    assert(list[1].name == "seven");

    // Codec obtained from the registry must be usable for a real roundtrip.
    auto selected = reg.findCodec(1);
    assert(selected != nullptr);
    LoadBlock block = basicBlock(LoadProfile::K1_16);
    LoadField field;
    field.id = 0x1000;
    field.type = LoadFieldType::U32;
    field.value = leBytes(0xDEADBEEFull, 4);
    block.fields.push_back(field);

    auto encoded = selected->encode({block, true, false});
    assert(encoded.ok());
    auto decoded = selected->decode({encoded.value.encoded, true, false});
    assert(decoded.ok());
    assert(decoded.value.block.fields.size() == 1);
    assert(decoded.value.block.fields[0].value == field.value);

    // SDK factories.
    auto sdkCodec = sc::sdk::SharePanelServerSdk::makeDefaultLoadCodec();
    assert(sdkCodec != nullptr);
    auto sdkAliasCodec = sc::sdk::SharePanelServerSdk::makeDefaultLoadDataCodec();
    assert(sdkAliasCodec != nullptr);
    auto sdkRegistry = sc::sdk::SharePanelServerSdk::makeDefaultLoadCodecRegistry();
    assert(sdkRegistry != nullptr);
    assert(sdkRegistry->findCodec(1) != nullptr);
    assert(sdkRegistry->findCodec("load-native-k1") != nullptr);
}

} // namespace

void runLoadCodecTests() {
    testProfileInfo();
    testAllProfilesRoundTrip();
    testFieldTypes();
    testDuplicatesAndLimits();
    testCorruptionDetection();
    testSchemaRegistry();
    testCodecRegistry();

    std::cout << "LoadCodec tests passed" << std::endl;
}

} // namespace sc::tests
