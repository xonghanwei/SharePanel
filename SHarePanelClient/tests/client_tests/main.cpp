#include <algorithm>
#include <cassert>
#include <cstring>
#include <initializer_list>
#include <iostream>
#include <memory>
#include <string>

#include <QCoreApplication>
#include <QJsonDocument>
#include <QJsonObject>

#include "SharePanel/Codec/ArtNetEventCodec.h"
#include "SharePanel/Codec/AvEventCodec.h"
#include "SharePanel/Core/BodyGuardValidator.h"
#include "SharePanel/Core/BusinessPayloadCodec.h"
#include "SharePanel/Core/DestinationFilter.h"
#include "SharePanel/Core/MessageFragmenter.h"
#include "SharePanel/Core/MessageReassembler.h"
#include "SharePanel/Core/ProtocolCodec.h"
#include "client_id_tests.h"
#include "file_transfer_tests.h"
#include "client_sdk_tests.h"
#include "group_client_tests.h"
#include "group_recovery_tests.h"
#include "interval_scheduler_tests.h"
#include "load_codec_tests.h"
#include "network_protocol_tests.h"
#include "persistence_tests.h"
#include "priority_tests.h"
#include "reliability_tests.h"
#include "routing_tests.h"
#include "send_queue_tests.h"

using namespace sc;

namespace {

Bytes makePayload(std::size_t size) {
    Bytes data(size);
    for (std::size_t i = 0; i < size; ++i) {
        data[i] = static_cast<std::uint8_t>(i % 251);
    }
    return data;
}

BusinessPayload makeCompressedPayload(PayloadCompression compression,
                                      std::size_t size) {
    auto payload = BusinessPayloadCodec::makeSimple(makePayload(size),
                                                    PayloadEncoding::Raw);
    payload.header.compression = static_cast<std::uint8_t>(compression);
    return payload;
}

class PrefixPayloadCodec final : public IBusinessPayloadCodec {
public:
    Result<Bytes> encode(const BusinessPayload& payload) const override {
        auto encoded = delegate_.encode(payload);
        if (!encoded.ok()) {
            return {encoded.error, {}};
        }
        Bytes out = prefix();
        out.insert(out.end(), encoded.value.begin(), encoded.value.end());
        return {ErrorCode::Ok, std::move(out)};
    }

    Result<BusinessPayload> decode(const Bytes& wirePayload) const override {
        const Bytes magic = prefix();
        if (wirePayload.size() < magic.size() ||
            !std::equal(magic.begin(), magic.end(), wirePayload.begin())) {
            return {ErrorCode::InvalidPayload, {}};
        }
        const Bytes inner(wirePayload.begin() + magic.size(), wirePayload.end());
        return delegate_.decode(inner);
    }

    Result<Bytes> encodeSections(const BusinessPayload& payload) const override {
        return delegate_.encodeSections(payload);
    }

    Result<BusinessPayload> decodeSections(const Bytes& sectionsWire) const override {
        return delegate_.decodeSections(sectionsWire);
    }

private:
    static Bytes prefix() {
        return Bytes{'S', 'P', 'C', '1'};
    }

    BusinessPayloadCodec delegate_;
};

void testSizes() {
    assert(sizeof(MessageHeader) == 72);
    assert(sizeof(MessageBodyGuard) == 8);
    assert(sizeof(MessageDestination) == 4);
    assert(sizeof(PayloadHeader) == 28);
    assert(sizeof(PayloadSectionHeader) == 8);
}

void testBodyGuard() {
    BodyGuardValidator validator;
    Bytes guard = validator.makeGuard();
    assert(guard.size() == 8);

    MessageBodyGuard parsed;
    std::memcpy(&parsed, guard.data(), guard.size());
    assert(validator.validate(parsed));

    parsed.endianMark[0] = 0x04;
    assert(!validator.validate(parsed));
}

void testDestinationFilter() {
    DestinationFilter filter;
    ReceiverContext receiver;
    receiver.localClientId = 10;
    receiver.scopeIds = {10, 100};

    MessageDestination all;
    all.destinationId = 0;
    assert(filter.accepts(all, receiver));

    MessageDestination matched;
    matched.destinationId = 100;
    assert(filter.accepts(matched, receiver));

    MessageDestination unmatched;
    unmatched.destinationId = 999;
    assert(!filter.accepts(unmatched, receiver));
}

void testFullRoundTrip() {
    ProtocolCodec codec;
    Message message;
    message.header.senderId = 10;
    message.header.targetId = 11;
    message.header.delivery = static_cast<std::uint8_t>(DeliveryMode::Unicast);
    message.header.seq = 1;
    message.header.messageId = 100;
    message.header.timestampUs = 123456;
    message.destination.destinationId = 100;
    message.businessPayload = BusinessPayloadCodec::makeSimple(makePayload(1024));

    auto encoded = codec.encodeFullMessage(message);
    assert(encoded.ok());
    assert(encoded.value.size() < 1200);

    auto decoded = codec.decodeFullMessage(encoded.value);
    assert(decoded.ok());
    assert(decoded.value.header.senderId == 10);
    assert(decoded.value.destination.destinationId == 100);
    assert(decoded.value.businessPayload.sections.size() == 1);
    assert(decoded.value.businessPayload.sections[0].value == makePayload(1024));
}

void testFragmentation() {
    auto codec = std::make_shared<ProtocolCodec>();
    Message message;
    message.header.senderId = 20;
    message.header.targetId = 21;
    message.header.delivery = static_cast<std::uint8_t>(DeliveryMode::Unicast);
    message.header.seq = 2;
    message.header.messageId = 200;
    message.businessPayload = BusinessPayloadCodec::makeSimple(makePayload(4096));

    MessageFragmenter fragmenter(codec);
    auto fragments = fragmenter.fragment(message, 1200);
    assert(fragments.ok());
    assert(fragments.value.size() > 1);

    MessageReassembler reassembler(codec);
    Message assembled;
    bool completed = false;
    for (const auto& fragment : fragments.value) {
        auto result = reassembler.addFragment(fragment);
        if (result.ok() && result.value.header.messageId == 200) {
            assembled = result.value;
            completed = true;
        }
    }

    assert(completed);
    assert(assembled.businessPayload.sections[0].value == makePayload(4096));
}

void testCorruption() {
    ProtocolCodec codec;
    Message message;
    message.header.senderId = 30;
    message.header.targetId = 31;
    message.header.messageId = 300;
    message.businessPayload = BusinessPayloadCodec::makeSimple(makePayload(256));

    auto encoded = codec.encodeFullMessage(message);
    assert(encoded.ok());

    encoded.value[sizeof(MessageHeader) + 2] ^= 0x01;
    auto decoded = codec.decodeFullMessage(encoded.value);
    assert(!decoded.ok());
}

void testBusinessPayloadCodec() {
    BusinessPayloadCodec codec;
    const Bytes body = makePayload(512);
    const auto payload =
        BusinessPayloadCodec::makeSimple(body, PayloadEncoding::Raw);

    const auto wire = codec.encode(payload);
    assert(wire.ok());
    const auto decoded = codec.decode(wire.value);
    assert(decoded.ok());
    assert(decoded.value.header.magic == kPayloadMagic);
    assert(decoded.value.sections.size() == 1);
    assert(decoded.value.sections[0].value == body);

    const auto sections = codec.encodeSections(payload);
    assert(sections.ok());
    const auto decodedSections = codec.decodeSections(sections.value);
    assert(decodedSections.ok());
    assert(decodedSections.value.sections[0].value == body);

    Bytes broken = wire.value;
    broken[5] ^= 0x01;
    assert(!codec.decode(broken).ok());
}

void testBusinessPayloadCompressionRoundTrip() {
    BusinessPayloadCodec codec;
    constexpr std::size_t kBodySize = 8192;

    for (auto compression : {PayloadCompression::None, PayloadCompression::Lz4,
                             PayloadCompression::Zstd}) {
        auto payload = makeCompressedPayload(compression, kBodySize);
        const auto logical = codec.encodeSections(payload);
        assert(logical.ok());

        auto wire = codec.encode(payload);
        assert(wire.ok());
        assert(wire.value.size() > sizeof(PayloadHeader));

        auto decoded = codec.decode(wire.value);
        assert(decoded.ok());
        assert(decoded.value.header.compression ==
               static_cast<std::uint8_t>(compression));
        assert(decoded.value.header.logicalLength == logical.value.size());
        assert(decoded.value.header.wireLength ==
               static_cast<std::uint32_t>(wire.value.size() - sizeof(PayloadHeader)));
        assert(decoded.value.sections.size() == 1);
        assert(decoded.value.sections[0].value == makePayload(kBodySize));

        const bool compressed = compression != PayloadCompression::None;
        assert(((decoded.value.header.flags & PayloadCompressed) != 0) == compressed);
        if (compressed) {
            assert(decoded.value.header.wireLength <
                   decoded.value.header.logicalLength);
        } else {
            assert(decoded.value.header.wireLength ==
                   decoded.value.header.logicalLength);
        }
    }
}

void testBusinessPayloadCompressionFailures() {
    BusinessPayloadCodec codec;

    auto unsupportedPayload = makeCompressedPayload(PayloadCompression::None, 256);
    unsupportedPayload.header.compression = 99;
    assert(codec.encode(unsupportedPayload).error == ErrorCode::Unsupported);

    auto encryptedPayload = makeCompressedPayload(PayloadCompression::None, 256);
    encryptedPayload.header.encryption =
        static_cast<std::uint8_t>(PayloadEncryption::AesGcm);
    assert(codec.encode(encryptedPayload).error == ErrorCode::Unsupported);

    auto plainWire = codec.encode(makeCompressedPayload(PayloadCompression::None, 256));
    assert(plainWire.ok());

    Bytes unknown = plainWire.value;
    unknown[4] = 99;
    assert(codec.decode(unknown).error == ErrorCode::Unsupported);

    Bytes falseFlag = plainWire.value;
    falseFlag[6] = static_cast<std::uint8_t>(falseFlag[6] | PayloadCompressed);
    assert(codec.decode(falseFlag).error == ErrorCode::InvalidPayload);

    auto lz4Wire = codec.encode(makeCompressedPayload(PayloadCompression::Lz4, 8192));
    assert(lz4Wire.ok());

    Bytes missingFlag = lz4Wire.value;
    missingFlag[6] = static_cast<std::uint8_t>(missingFlag[6] & ~PayloadCompressed);
    assert(codec.decode(missingFlag).error == ErrorCode::InvalidPayload);

    Bytes badLogical = lz4Wire.value;
    badLogical[12] = 0;
    badLogical[13] = 0;
    badLogical[14] = 0;
    badLogical[15] = 0;
    assert(codec.decode(badLogical).error == ErrorCode::InvalidPayload);

    Bytes corruptLz4 = lz4Wire.value;
    corruptLz4[sizeof(PayloadHeader) + 5] ^= 0xFF;
    assert(!codec.decode(corruptLz4).ok());

    Bytes truncated = lz4Wire.value;
    truncated.resize(sizeof(PayloadHeader) + 2);
    assert(!codec.decode(truncated).ok());

    auto zstdWire = codec.encode(makeCompressedPayload(PayloadCompression::Zstd, 8192));
    assert(zstdWire.ok());
    Bytes corruptZstd = zstdWire.value;
    corruptZstd[sizeof(PayloadHeader) + 5] ^= 0xFF;
    assert(!codec.decode(corruptZstd).ok());
}

void testCustomPayloadDatasetCodec() {
    ProtocolCodec codec;
    codec.setBusinessPayloadCodec(std::make_shared<PrefixPayloadCodec>());

    for (auto compression : {PayloadCompression::None, PayloadCompression::Lz4,
                             PayloadCompression::Zstd}) {
        Message message;
        message.header.senderId = 40;
        message.header.targetId = 41;
        message.header.messageId = 400;
        message.businessPayload = makeCompressedPayload(compression, 256);

        const auto encoded = codec.encodeFullMessage(message);
        assert(encoded.ok());
        const auto decoded = codec.decodeFullMessage(encoded.value);
        assert(decoded.ok());
        assert(decoded.value.businessPayload.sections.size() == 1);
        assert(decoded.value.businessPayload.sections[0].value == makePayload(256));
        assert(decoded.value.businessPayload.header.compression ==
               static_cast<std::uint8_t>(compression));

        const Bytes prefix{'S', 'P', 'C', '1'};
        assert(decoded.value.wirePayload.size() >= prefix.size());
        assert(std::equal(prefix.begin(), prefix.end(),
                          decoded.value.wirePayload.begin()));
    }
}

void testArtNetEventCodec() {
    using namespace sc::codec;

    ArtNetEventCodec codec;
    const auto play = codec.encode(ArtNetCodecProtocol::ModbusTcp, 32, 1);
    assert(play.ok());
    assert(play.value.size() == 15);
    assert(play.value[5] == 0x09);
    assert(play.value[6] == 0x01);

    const auto decodedPlay = codec.decode(ArtNetCodecProtocol::Auto, play.value);
    assert(decodedPlay.ok());
    assert(decodedPlay.value.protocol == ArtNetCodecProtocol::ModbusTcp);
    assert(decodedPlay.value.event == 32);
    assert(decodedPlay.value.value == 1);

    codec.setEncodeOptions(ArtNetCodecEncodeOptions{0x1234, 0x07});
    const auto configured = codec.encode(ArtNetCodecProtocol::ModbusTcp, 32, 1);
    assert(configured.ok());
    assert(configured.value[0] == 0x12);
    assert(configured.value[1] == 0x34);
    assert(configured.value[6] == 0x07);
    const auto decodedConfigured = codec.decode(ArtNetCodecProtocol::Auto, configured.value);
    assert(decodedConfigured.ok());

    const auto load = codec.encode(ArtNetCodecProtocol::ModbusRtu, 42, 3);
    assert(load.ok());
    const auto decodedLoad = codec.decode(ArtNetCodecProtocol::Auto, load.value);
    assert(decodedLoad.ok());
    assert(decodedLoad.value.event == 42);
    assert(decodedLoad.value.value == 3);
    assert(decodedLoad.value.action == 2);

    const auto apiHex = codec.encode(ArtNetCodecProtocol::GenericApiHex, 32, 0);
    assert(apiHex.ok());
    const auto decodedApiHex = codec.decode(ArtNetCodecProtocol::Auto, apiHex.value);
    assert(decodedApiHex.ok());
    assert(decodedApiHex.value.event == 32);
    assert(decodedApiHex.value.value == 127);

    assert(!codec.encode(ArtNetCodecProtocol::ModbusTcp, 42, 0).ok());
}

void testAvEventCodec() {
    using namespace sc::codec;

    AvEventCodec codec;
    // 16 张 AV 卡片地址低位按十六进制 0x01..0x10 顺序编码。
    for (int event = 1; event <= 16; ++event) {
        int value = 1;
        if (event == 14) value = 66;
        else if (event == 15) value = 15;
        else if (event == 16) value = 2;
        const auto frame = codec.encode(AvCodecProtocol::ModbusTcp, event, value);
        assert(frame.ok());
        assert(frame.value.size() == 15);
        assert(frame.value[0] == 0 && frame.value[1] == 0);
        assert(frame.value[2] == 0 && frame.value[3] == 0 &&
               frame.value[4] == 0 && frame.value[5] == 0);
        assert(frame.value[6] == 1 && frame.value[7] == 0x10);
        assert(frame.value[8] == 0x00);
        assert(frame.value[9] == static_cast<std::uint8_t>(event));
        assert(frame.value[10] == 0x00 && frame.value[11] == 0x01);
        assert(frame.value[12] == 0x01 && frame.value[13] == 0x00);
        assert(frame.value[14] == static_cast<std::uint8_t>(value));

        const auto decoded = codec.decode(AvCodecProtocol::Auto, frame.value);
        assert(decoded.ok());
        assert(decoded.value.protocol == AvCodecProtocol::ModbusTcp);
        assert(decoded.value.event == event);
        assert(decoded.value.value == value);
        assert(std::string(decoded.value.cardId) == avCodecCardId(event));
        assert(std::string(decoded.value.apiName) == avCodecApiName(event));
        assert(avCodecEventFromCardId(avCodecCardId(event)) == event);
    }

    const auto load = codec.encode(AvCodecProtocol::ModbusTcp, 1, 5);
    assert(load.ok());
    const auto decodedLoad = codec.decode(AvCodecProtocol::Auto, load.value);
    assert(decodedLoad.ok() && decodedLoad.value.action == 4);

    AvCodecEncodeOptions options;
    options.standardMbap = true;
    options.transactionId = 0x1234;
    options.unitId = 3;
    codec.setEncodeOptions(options);
    const auto configured = codec.encode(AvCodecProtocol::ModbusTcp, 10, 1);
    assert(configured.ok());
    assert(configured.value[0] == 0x12 && configured.value[1] == 0x34);
    assert(configured.value[5] == 0x09 && configured.value[6] == 3);
    assert(configured.value[9] == 0x0A);
    assert(codec.decode(AvCodecProtocol::Auto, configured.value).value.event == 10);
    assert(codec.decode(AvCodecProtocol::Auto, configured.value).value.unitId == 3);
    codec.setEncodeOptions(AvCodecEncodeOptions{});

    // 从机地址对应分组编号，不固定 01。
    codec.setEncodeOptions(AvCodecEncodeOptions{0, 0x07, false});
    const auto grouped = codec.encode(AvCodecProtocol::ModbusTcp, 5, 1);
    assert(grouped.ok() && grouped.value[6] == 0x07);
    const auto decodedGrouped = codec.decode(AvCodecProtocol::Auto, grouped.value);
    assert(decodedGrouped.ok() && decodedGrouped.value.unitId == 7);
    codec.setEncodeOptions(AvCodecEncodeOptions{});

    // TCP 与 RTU 帧头/校验严格区分：TCP 有 6 字节帧头、无 CRC；RTU 无帧头、尾部 CRC16。
    assert(configured.value.size() == 15);
    assert(configured.value[4] == 0 && configured.value[5] == 0x09);

    const auto rtu = codec.encode(AvCodecProtocol::ModbusRtu, 16, 1);
    assert(rtu.ok() && rtu.value.size() == 11);
    assert(rtu.value[0] == 1 && rtu.value[1] == 0x10); // 无 MBAP 帧头
    std::uint16_t expectedCrc = 0xFFFF;
    for (int i = 0; i < 9; ++i) {
        expectedCrc ^= rtu.value[i];
        for (int bit = 0; bit < 8; ++bit) {
            expectedCrc = (expectedCrc & 1u)
                              ? static_cast<std::uint16_t>((expectedCrc >> 1) ^ 0xA001u)
                              : static_cast<std::uint16_t>(expectedCrc >> 1);
        }
    }
    assert(rtu.value[9] == static_cast<std::uint8_t>(expectedCrc & 0xFF));
    assert(rtu.value[10] == static_cast<std::uint8_t>(expectedCrc >> 8));
    const auto decodedRtu = codec.decode(AvCodecProtocol::Auto, rtu.value);
    assert(decodedRtu.ok());
    assert(decodedRtu.value.protocol == AvCodecProtocol::ModbusRtu);
    assert(decodedRtu.value.event == 16);
    assert(decodedRtu.value.value == 1);
    Bytes brokenRtu = rtu.value;
    brokenRtu[8] ^= 0x01;
    assert(codec.decode(AvCodecProtocol::ModbusRtu, brokenRtu).error == ErrorCode::CrcFailed);

    // 混用帧头/CRC 均被拒绝。
    Bytes tcpWithCrc = grouped.value;
    tcpWithCrc.push_back(0x00);
    tcpWithCrc.push_back(0x00);
    assert(!codec.decode(AvCodecProtocol::Auto, tcpWithCrc).ok());
    Bytes rtuWithMbap = rtu.value;
    rtuWithMbap.insert(rtuWithMbap.begin(), 6, 0x00);
    assert(!codec.decode(AvCodecProtocol::Auto, rtuWithMbap).ok());

    const auto hex = codec.encode(AvCodecProtocol::GenericHex, 14, 88);
    assert(hex.ok() && hex.value.size() == 2);
    const auto decodedHex = codec.decode(AvCodecProtocol::Auto, hex.value);
    assert(decodedHex.ok() && decodedHex.value.event == 14 && decodedHex.value.value == 88);

    const auto command = codec.encodeCommand("1002/guid-primary-player", 15, 20, 77, 9);
    assert(command.ok());
    const auto decodedCommand = codec.decode(AvCodecProtocol::Auto, command.value);
    assert(decodedCommand.ok());
    assert(decodedCommand.value.protocol == AvCodecProtocol::PlayerCommandJson);
    assert(decodedCommand.value.unitId == 9);
    assert(decodedCommand.value.event == 15 && decodedCommand.value.value == 20);
    assert(std::string(decodedCommand.value.cardId) == "av.cmd.speed");
    assert(std::string(decodedCommand.value.apiName) == "rate");
    {
        const QJsonObject cmd = QJsonDocument::fromJson(
            QByteArray(reinterpret_cast<const char *>(command.value.data()),
                       static_cast<int>(command.value.size()))).object();
        const QJsonObject params = cmd.value(QStringLiteral("params")).toObject();
        assert(params.value(QStringLiteral("rate")).toDouble(-1.0) == 2.0);
        assert(params.value(QStringLiteral("value")).toInt(-1) == 20);
    }
    // 16 张卡片生成的 player.command 均带语义参数与正确分组设备地址。
    for (int event = 1; event <= 16; ++event) {
        int value = 1;
        if (event == 14) value = 66;
        else if (event == 15) value = 20;
        else if (event == 16) value = 3;
        const auto cmd = codec.encodeCommand("1002/guid-primary-player", event, value, 100, 2);
        assert(cmd.ok());
        const QJsonObject obj = QJsonDocument::fromJson(
            QByteArray(reinterpret_cast<const char *>(cmd.value.data()),
                       static_cast<int>(cmd.value.size()))).object();
        const QJsonObject params = obj.value(QStringLiteral("params")).toObject();
        assert(obj.value(QStringLiteral("groupId")).toInt() == 1002);
        assert(params.value(QStringLiteral("unitId")).toInt() == 2);
        if (event == 1) {
            assert(params.value(QStringLiteral("materialId")).toString() == "av-material-1");
        } else if (event == 2) {
            assert(params.value(QStringLiteral("positionUs")).toDouble(-1.0) == 1.0);
        } else if (event == 15) {
            assert(params.value(QStringLiteral("rate")).toDouble(-1.0) == 2.0);
        }
        assert(codec.decodeCommand(cmd.value).ok());
    }

    const std::string eventJsonText =
        R"({"kind":"player.command.event","cardId":"av.cmd.volume","params":{"value":50}})";
    const Bytes eventJson(eventJsonText.begin(), eventJsonText.end());
    const auto decodedEvent = codec.decodeCommand(eventJson);
    assert(decodedEvent.ok() && decodedEvent.value.event == 14 &&
           decodedEvent.value.value == 50);

    assert(!codec.encode(AvCodecProtocol::ModbusTcp, 0, 1).ok());
    assert(!codec.encode(AvCodecProtocol::ModbusTcp, 17, 1).ok());
    assert(!codec.encode(AvCodecProtocol::ModbusTcp, 3, 2).ok());
    assert(!codec.encode(AvCodecProtocol::ModbusTcp, 14, 100).ok());
    assert(!codec.encode(AvCodecProtocol::ModbusTcp, 15, 4).ok());
    assert(!codec.encode(AvCodecProtocol::ModbusTcp, 16, 4).ok());
    assert(avCodecEventName(10) != nullptr);

    // 分组 ID（四位）↔ 卡片设备地址（1..255）转换。
    assert(avCodecUnitIdFromGroupId(1001) == 1);
    assert(avCodecUnitIdFromGroupId(1002) == 2);
    assert(avCodecUnitIdFromGroupId(1255) == 255);
    assert(avCodecGroupIdFromUnitId(1) == 1001);
    assert(avCodecGroupIdFromUnitId(2) == 1002);
    assert(avCodecGroupIdFromUnitId(255) == 1255);
    assert(avCodecGroupIdFromUnitId(0) == 0);
    assert(avCodecGroupIdFromUnitId(256) == 0);
    assert(avCodecUnitIdFromGroupId(0) == 0);
    codec.setEncodeOptions(AvCodecEncodeOptions{0, avCodecUnitIdFromGroupId(1002), false});
    const auto group1002 = codec.encode(AvCodecProtocol::ModbusTcp, 3, 1);
    assert(group1002.ok() && group1002.value[6] == 2);
    assert(codec.decode(AvCodecProtocol::Auto, group1002.value).value.unitId == 2);
}

} // namespace

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    (void)app;

    testSizes();
    testBodyGuard();
    testDestinationFilter();
    testFullRoundTrip();
    testFragmentation();
    testCorruption();
    testBusinessPayloadCodec();
    testBusinessPayloadCompressionRoundTrip();
    testBusinessPayloadCompressionFailures();
    testCustomPayloadDatasetCodec();
    testArtNetEventCodec();
    testAvEventCodec();
    sc::tests::runLoadCodecTests();
    sc::tests::runIntervalSchedulerTests();
    sc::tests::runPriorityTests();
    sc::tests::runClientIdTests();
    sc::tests::runReliabilityTests();
    sc::tests::runRoutingTests();
    sc::tests::runSendQueueTests();
    sc::tests::runPersistenceTests();
    sc::tests::runGroupClientTests();
    sc::tests::runGroupRecoveryTests();
    sc::tests::runClientSdkTests();
    sc::tests::runFileTransferTests();
    sc::tests::runNetworkProtocolTests();

    std::cout << "SharePanelClientTests passed" << std::endl;
    return 0;
}
