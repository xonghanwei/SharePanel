#include "reliability_tests.h"

#include <algorithm>
#include <cassert>
#include <iostream>

#include "SharePanel/Core/AckNack.h"
#include "SharePanel/Core/CloudEnvelope.h"

namespace sc::tests {
namespace {

AckNackConfig fastConfig() {
    AckNackConfig config;
    config.retryTimeoutUs = 100;
    config.maxRetries = 2;
    config.nackWindowUs = 50;
    config.ackTimeoutUs = 10000;
    return config;
}

Bytes wireOf(std::uint8_t fill) {
    return Bytes(16, fill);
}

void testAckAndRetryLimit() {
    AckNackEngine engine(fastConfig());
    assert(engine.onMessageSent(1, wireOf(0x11), 0) == AckNackStatus::Ok);
    assert(engine.onMessageSent(1, wireOf(0x11), 1) ==
           AckNackStatus::AlreadyPending);

    assert(engine.dueRetransmissions(50).empty());

    auto due = engine.dueRetransmissions(100);
    assert(due.size() == 1 && due[0] == 1);
    assert(engine.dueRetransmissions(101).empty());

    due = engine.dueRetransmissions(200);
    assert(due.size() == 1 && due[0] == 1);

    assert(engine.dueRetransmissions(300).empty());
    assert(engine.snapshot().pending.empty());
}

void testDuplicateAck() {
    AckNackEngine engine(fastConfig());
    assert(engine.onMessageSent(2, wireOf(0x22), 0) == AckNackStatus::Ok);
    assert(engine.onAck(2, 10) == AckNackStatus::Ok);
    assert(engine.onAck(2, 20) == AckNackStatus::Duplicate);
    assert(engine.onAck(99, 20) == AckNackStatus::NotFound);
    assert(engine.dueRetransmissions(500).empty());

    const auto snap = engine.snapshot();
    assert(snap.acks.size() == 1);
    assert(snap.acks[0].messageId == 2);
    assert(snap.acks[0].count == 2);
}

void testNackAndSuppression() {
    AckNackEngine engine(fastConfig());
    assert(engine.onMessageSent(3, wireOf(0x33), 0) == AckNackStatus::Ok);

    assert(engine.onNack(3, 10) == AckNackStatus::Ok);
    auto due = engine.dueRetransmissions(10);
    assert(due.size() == 1 && due[0] == 3);

    assert(engine.onNack(3, 20) == AckNackStatus::Suppressed);
    assert(engine.dueRetransmissions(20).empty());

    assert(engine.onNack(3, 60) == AckNackStatus::Ok);
    due = engine.dueRetransmissions(60);
    assert(due.size() == 1 && due[0] == 3);

    assert(engine.onNack(3, 120) == AckNackStatus::RetriesExhausted);
}

void testDuplicateReception() {
    AckNackEngine engine(fastConfig());
    assert(engine.onMessageReceived(10, 0) == AckNackStatus::Ok);
    assert(engine.onMessageReceived(10, 5) == AckNackStatus::Duplicate);
    assert(engine.onMessageReceived(11, 5) == AckNackStatus::Ok);
    assert(engine.onMessageReceived(10, 10001) == AckNackStatus::Ok);
}

void testSourceScopedReception() {
    AckNackEngine engine(fastConfig());
    assert(engine.onMessageReceived(100, 7, 0) == AckNackStatus::Ok);
    assert(engine.onMessageReceived(101, 7, 0) == AckNackStatus::Ok);
    assert(engine.onMessageReceived(100, 7, 1) == AckNackStatus::Duplicate);
    assert(engine.onMessageReceived(101, 8, 1) == AckNackStatus::Ok);
}

void testTimeoutCleanup() {
    AckNackEngine engine(fastConfig());
    assert(engine.onMessageSent(20, wireOf(0x44), 0) == AckNackStatus::Ok);
    assert(engine.onMessageSent(21, wireOf(0x55), 0) == AckNackStatus::Ok);
    assert(engine.onAck(21, 1) == AckNackStatus::Ok);
    assert(engine.onMessageSent(22, wireOf(0x66), 0) == AckNackStatus::Ok);
    assert(engine.onNack(22, 1) == AckNackStatus::Ok);
    assert(engine.onMessageReceived(23, 1) == AckNackStatus::Ok);

    engine.cleanup(20000);
    const auto snap = engine.snapshot();
    assert(snap.pending.empty());
    assert(snap.acks.empty());
    assert(snap.nacks.empty());
    assert(snap.received.empty());
}

CloudEnvelope sampleEnvelope() {
    CloudEnvelope envelope;
    envelope.version = kCloudEnvelopeVersion;
    envelope.transportType = TransportType::Mqtt;
    envelope.envelopeId = "env-12345";
    envelope.envelopeIdNum = 987654321ull;
    envelope.streamKey = 0x1122334455667788ull;
    envelope.sourceClientId = 42;
    envelope.targetId = 43;
    envelope.groupId = 100;
    envelope.destinationId = 200;
    envelope.timestampUs = 1234567890ull;
    envelope.serverSeq = 77;
    envelope.payloadEncoding = 2;
    envelope.logicalPayload = {1, 2, 3, 4, 5, 0, 255, 128};
    envelope.ttlUs = 5000000ull;
    envelope.flags = 0xA5A5u;
    return envelope;
}

void testCloudEnvelopeRoundTrip() {
    const auto source = sampleEnvelope();
    const auto encoded = encodeCloudEnvelope(source);
    assert(encoded.ok());

    const auto decoded = decodeCloudEnvelope(encoded.value);
    assert(decoded.ok());

    const auto& value = decoded.value;
    assert(value.version == source.version);
    assert(value.transportType == source.transportType);
    assert(value.envelopeId == source.envelopeId);
    assert(value.envelopeIdNum == source.envelopeIdNum);
    assert(value.streamKey == source.streamKey);
    assert(value.sourceClientId == source.sourceClientId);
    assert(value.targetId == source.targetId);
    assert(value.groupId == source.groupId);
    assert(value.destinationId == source.destinationId);
    assert(value.timestampUs == source.timestampUs);
    assert(value.serverSeq == source.serverSeq);
    assert(value.payloadEncoding == source.payloadEncoding);
    assert(value.logicalPayload == source.logicalPayload);
    assert(value.ttlUs == source.ttlUs);
    assert(value.flags == source.flags);

    auto empty = sampleEnvelope();
    empty.envelopeId.clear();
    empty.logicalPayload.clear();
    auto emptyEncoded = encodeCloudEnvelope(empty);
    assert(emptyEncoded.ok());
    auto emptyDecoded = decodeCloudEnvelope(emptyEncoded.value);
    assert(emptyDecoded.ok());
    assert(emptyDecoded.value.envelopeId.empty());
    assert(emptyDecoded.value.logicalPayload.empty());
}

void testCloudEnvelopeCrcFailure() {
    auto encoded = encodeCloudEnvelope(sampleEnvelope());
    assert(encoded.ok());
    assert(encoded.value.size() > 5);

    encoded.value[encoded.value.size() - 5] ^= 0x01u;
    const auto decoded = decodeCloudEnvelope(encoded.value);
    assert(!decoded.ok());
    assert(decoded.error == ErrorCode::CrcFailed);
}

void testCloudEnvelopeTruncated() {
    const auto encoded = encodeCloudEnvelope(sampleEnvelope());
    assert(encoded.ok());

    Bytes truncated(encoded.value.begin(), encoded.value.end() - 3);
    const auto decoded = decodeCloudEnvelope(truncated);
    assert(!decoded.ok());
    assert(decoded.error == ErrorCode::InvalidHeader);

    const auto tooShort = decodeCloudEnvelope(Bytes{1, 2, 3});
    assert(!tooShort.ok());
    assert(tooShort.error == ErrorCode::InvalidHeader);
}

} // namespace

void runReliabilityTests() {
    testAckAndRetryLimit();
    testDuplicateAck();
    testNackAndSuppression();
    testDuplicateReception();
    testSourceScopedReception();
    testTimeoutCleanup();
    testCloudEnvelopeRoundTrip();
    testCloudEnvelopeCrcFailure();
    testCloudEnvelopeTruncated();

    std::cout << "Reliability tests passed" << std::endl;
}

} // namespace sc::tests
