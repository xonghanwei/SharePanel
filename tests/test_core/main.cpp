#include <algorithm>
#include <cassert>
#include <cstring>
#include <iostream>
#include <memory>
#include <string>

#include <QCoreApplication>

#include "SharePanel/Core/BodyGuardValidator.h"
#include "SharePanel/Core/BusinessPayloadCodec.h"
#include "SharePanel/Core/DestinationFilter.h"
#include "SharePanel/Core/MessageFragmenter.h"
#include "SharePanel/Core/MessageReassembler.h"
#include "SharePanel/Core/ProtocolCodec.h"
#include "client_id_tests.h"
#include "file_transfer_tests.h"
#include "group_tests.h"
#include "interval_scheduler_tests.h"
#include "load_codec_tests.h"
#include "message_forwarder_tests.h"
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

class PrefixPayloadCodec final : public IBusinessPayloadCodec {
public:
    Result<Bytes> encode(const BusinessPayload& payload) const override {
        auto sections = delegate_.encodeSections(payload);
        if (!sections.ok()) {
            return {sections.error, {}};
        }
        Bytes out = prefix();
        out.insert(out.end(), sections.value.begin(), sections.value.end());
        return {ErrorCode::Ok, std::move(out)};
    }

    Result<BusinessPayload> decode(const Bytes& wirePayload) const override {
        const Bytes magic = prefix();
        if (wirePayload.size() < magic.size() ||
            !std::equal(magic.begin(), magic.end(), wirePayload.begin())) {
            return {ErrorCode::InvalidPayload, {}};
        }
        const Bytes sections(wirePayload.begin() + magic.size(),
                             wirePayload.end());
        auto decoded = delegate_.decodeSections(sections);
        if (!decoded.ok()) {
            return {decoded.error, {}};
        }
        decoded.value.header.magic = kPayloadMagic;
        decoded.value.header.version = kPayloadVersion;
        return decoded;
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

void testCustomPayloadDatasetCodec() {
    ProtocolCodec codec;
    codec.setBusinessPayloadCodec(std::make_shared<PrefixPayloadCodec>());

    Message message;
    message.header.senderId = 40;
    message.header.targetId = 41;
    message.header.messageId = 400;
    message.businessPayload =
        BusinessPayloadCodec::makeSimple(makePayload(256), PayloadEncoding::Raw);

    const auto encoded = codec.encodeFullMessage(message);
    assert(encoded.ok());
    const auto decoded = codec.decodeFullMessage(encoded.value);
    assert(decoded.ok());
    assert(decoded.value.businessPayload.sections.size() == 1);
    assert(decoded.value.businessPayload.sections[0].value == makePayload(256));

    const Bytes prefix{'S', 'P', 'C', '1'};
    assert(decoded.value.wirePayload.size() >= prefix.size());
    assert(std::equal(prefix.begin(), prefix.end(),
                      decoded.value.wirePayload.begin()));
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
    testCustomPayloadDatasetCodec();
    sc::tests::runLoadCodecTests();
    sc::tests::runIntervalSchedulerTests();
    sc::tests::runPriorityTests();
    sc::tests::runMessageForwarderTests();
    sc::tests::runClientIdTests();
    sc::tests::runReliabilityTests();
    sc::tests::runRoutingTests();
    sc::tests::runSendQueueTests();
    sc::tests::runPersistenceTests();
    sc::tests::runGroupTests();
    sc::tests::runFileTransferTests();
    sc::tests::runNetworkProtocolTests();

    std::cout << "SharePanelCoreTests passed" << std::endl;
    return 0;
}
