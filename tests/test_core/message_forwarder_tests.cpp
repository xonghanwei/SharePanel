#include "message_forwarder_tests.h"

#include <algorithm>
#include <cassert>
#include <iostream>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "SharePanel/Core/BusinessPayloadCodec.h"
#include "SharePanel/Forward/MessageForwarder.h"

namespace sc::tests {
namespace {

using namespace sc::forward;

std::shared_ptr<IMessageForwarder> makeForwarder(
    std::shared_ptr<ProtocolCodec> codec,
    std::vector<Endpoint> targets,
    std::shared_ptr<IBroadcaster> broadcaster) {
    return std::make_shared<MessageForwarder>(
        std::make_shared<SystemForwardClock>(),
        std::make_shared<AtomicSequenceAllocator>(),
        std::make_shared<InMemoryLastMessageStore>(),
        std::make_shared<StableBodyComparator>(),
        std::make_shared<ServerMessageNormalizer>(codec),
        std::make_shared<FunctionalTargetProvider>(
            [targets]() { return targets; }),
        broadcaster);
}

ForwardInput makeInput(std::shared_ptr<ProtocolCodec> codec,
                       std::uint32_t source,
                       std::uint32_t messageId,
                       std::uint8_t seed,
                       std::uint64_t ingressUs) {
    Message message;
    message.header.senderId = source;
    message.header.targetId = 11;
    message.header.type = static_cast<std::uint8_t>(MessageType::Data);
    message.header.delivery = static_cast<std::uint8_t>(DeliveryMode::Unicast);
    message.header.qos = static_cast<std::uint8_t>(QosLevel::AckNack);
    message.header.seq = seed;
    message.header.timestampUs = 1;
    message.header.messageId = messageId;
    message.destination.destinationId = 11;

    Bytes body = {seed, 2, 3, 4, 5};
    message.businessPayload = BusinessPayloadCodec::makeSimple(body, PayloadEncoding::Raw);

    auto encoded = codec->encodeFullMessage(message);
    assert(encoded.ok());

    ForwardInput input;
    input.sourceEndpoint = Endpoint{"127.0.0.1", 9100};
    input.sourceClientId = source;
    input.ingressUs = ingressUs;
    input.clientWireMessage = encoded.value;
    input.decodedMessage = message;
    return input;
}

std::shared_ptr<IBroadcaster> makeRecordingBroadcaster(
    std::shared_ptr<ProtocolCodec> codec,
    std::vector<Bytes>& captured,
    int& calls) {
    return std::make_shared<FunctionalBroadcaster>(
        [codec, &captured, &calls](const std::vector<Endpoint>& targets,
                                   const Bytes& wireMessage) {
            ++calls;
            captured.push_back(wireMessage);
            std::vector<SendOutcome> outcomes;
            for (const auto& target : targets) {
                SendOutcome outcome;
                outcome.target = target;
                outcome.accepted = true;
                outcomes.push_back(outcome);
            }
            (void)codec;
            return outcomes;
        });
}

void testForwardAndDuplicate() {
    auto codec = std::make_shared<ProtocolCodec>();
    std::vector<Endpoint> targets = {
        Endpoint{"127.0.0.1", 9001},
        Endpoint{"127.0.0.1", 9002},
        Endpoint{"127.0.0.1", 9003}
    };
    std::vector<Bytes> captured;
    int calls = 0;
    auto forwarder = makeForwarder(
        codec, targets, makeRecordingBroadcaster(codec, captured, calls));

    auto input = makeInput(codec, 10, 1, 1, 1000);
    auto output = forwarder->forward(input);

    assert(output.status == ForwardStatus::Forwarded);
    assert(output.reason == ForwardReason::None);
    assert(output.serverSeq == 1);
    assert(output.serverReceiveUs == 1000);
    assert(output.targets.size() == 3);
    assert(calls == 1);

    auto decoded = codec->decodeFullMessage(captured.front());
    assert(decoded.ok());
    assert(decoded.value.header.senderId == 10);
    assert(decoded.value.header.seq == 1);
    assert(decoded.value.header.messageId == 1);
    assert(decoded.value.header.timestampUs == 1000);
    assert(decoded.value.businessPayload.sections.size() == 1);

    auto duplicate = forwarder->forward(input);
    assert(duplicate.status == ForwardStatus::SuppressedDuplicate);
    assert(duplicate.reason == ForwardReason::DuplicateLastBody);
    assert(duplicate.serverSeq == 0);
    assert(calls == 1);
}

void testSameBodyDifferentSource() {
    auto codec = std::make_shared<ProtocolCodec>();
    std::vector<Endpoint> targets = {Endpoint{"127.0.0.1", 9001}};
    std::vector<Bytes> captured;
    int calls = 0;
    auto forwarder = makeForwarder(
        codec, targets, makeRecordingBroadcaster(codec, captured, calls));

    assert(forwarder->forward(makeInput(codec, 10, 1, 1, 1000)).status ==
           ForwardStatus::Forwarded);

    auto other = makeInput(codec, 11, 1, 1, 2000);
    auto output = forwarder->forward(other);
    assert(output.status == ForwardStatus::RejectedAnomaly);
    assert(output.reason == ForwardReason::SameBodyDifferentSource);
    assert(calls == 1);
}

void testInvalidAndPartial() {
    auto codec = std::make_shared<ProtocolCodec>();
    std::vector<Endpoint> targets = {
        Endpoint{"127.0.0.1", 9001},
        Endpoint{"127.0.0.1", 9002}
    };

    auto allAccepted = std::make_shared<FunctionalBroadcaster>(
        [](const std::vector<Endpoint>& targets, const Bytes&) {
            std::vector<SendOutcome> outcomes;
            for (const auto& target : targets) {
                SendOutcome outcome;
                outcome.target = target;
                outcome.accepted = true;
                outcomes.push_back(outcome);
            }
            return outcomes;
        });
    auto forwarder = makeForwarder(codec, targets, allAccepted);

    auto invalid = makeInput(codec, 10, 1, 1, 1000);
    invalid.sourceClientId = 0;
    auto invalidOutput = forwarder->forward(invalid);
    assert(invalidOutput.status == ForwardStatus::RejectedInvalid);
    assert(invalidOutput.reason == ForwardReason::UnknownSource);
    assert(invalidOutput.serverSeq == 0);

    int secondForwarderCalls = 0;
    auto partialBroadcaster = std::make_shared<FunctionalBroadcaster>(
        [&secondForwarderCalls](const std::vector<Endpoint>& targets, const Bytes&) {
            ++secondForwarderCalls;
            std::vector<SendOutcome> outcomes;
            for (std::size_t i = 0; i < targets.size(); ++i) {
                SendOutcome outcome;
                outcome.target = targets[i];
                outcome.accepted = i == 0;
                if (!outcome.accepted) {
                    outcome.reason = ForwardReason::BroadcastFailed;
                }
                outcomes.push_back(outcome);
            }
            return outcomes;
        });
    auto partialForwarder = makeForwarder(codec, targets, partialBroadcaster);
    auto partialOutput = partialForwarder->forward(
        makeInput(codec, 10, 1, 1, 1000));
    assert(partialOutput.status == ForwardStatus::ForwardedPartial);
    assert(partialOutput.reason == ForwardReason::BroadcastFailed);
    assert(secondForwarderCalls == 1);
}

void testConcurrentOrdering() {
    auto codec = std::make_shared<ProtocolCodec>();
    std::vector<Endpoint> targets = {Endpoint{"127.0.0.1", 9001}};

    std::mutex mutex;
    std::vector<std::uint64_t> observed;
    auto broadcaster = std::make_shared<FunctionalBroadcaster>(
        [codec, &mutex, &observed](const std::vector<Endpoint>& targets,
                                   const Bytes& wireMessage) {
            auto decoded = codec->decodeFullMessage(wireMessage);
            assert(decoded.ok());
            {
                std::lock_guard<std::mutex> lock(mutex);
                observed.push_back(decoded.value.header.seq);
            }
            std::vector<SendOutcome> outcomes;
            for (const auto& target : targets) {
                SendOutcome outcome;
                outcome.target = target;
                outcome.accepted = true;
                outcomes.push_back(outcome);
            }
            return outcomes;
        });
    auto forwarder = makeForwarder(codec, targets, broadcaster);

    constexpr int count = 16;
    std::vector<std::thread> threads;
    threads.reserve(count);
    for (int i = 0; i < count; ++i) {
        threads.emplace_back([forwarder, codec, i]() {
            auto input = makeInput(codec, 20,
                                   static_cast<std::uint32_t>(i + 1),
                                   static_cast<std::uint8_t>(i + 1),
                                   static_cast<std::uint64_t>(1000 + i));
            auto output = forwarder->forward(input);
            assert(output.status == ForwardStatus::Forwarded);
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }

    assert(observed.size() == count);
    assert(std::is_sorted(observed.begin(), observed.end()));
    for (int i = 0; i < count; ++i) {
        assert(observed[static_cast<std::size_t>(i)] ==
               static_cast<std::uint64_t>(i + 1));
    }
}

} // namespace

void runMessageForwarderTests() {
    testForwardAndDuplicate();
    testSameBodyDifferentSource();
    testInvalidAndPartial();
    testConcurrentOrdering();

    std::cout << "MessageForwarder tests passed" << std::endl;
}

} // namespace sc::tests
