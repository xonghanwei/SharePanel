#include "message_forwarder_tests.h"

#include <algorithm>
#include <cassert>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "SharePanel/Core/BusinessPayloadCodec.h"
#include "SharePanel/Forward/ForwardingRule.h"
#include "SharePanel/Forward/MessageForwarder.h"

namespace sc::tests {
namespace {

using namespace sc::forward;

class VerdictRule final : public IForwardingRule {
public:
    VerdictRule(const char* name, ForwardingVerdict verdict,
                ForwardingDecision decision)
        : name_(name),
          verdict_(verdict),
          decision_(std::move(decision)) {}

    const char* name() const override { return name_; }

    ForwardingRuleResult evaluate(const ForwardingContext&,
                                  const ForwardingRequest&) const override {
        switch (verdict_) {
        case ForwardingVerdict::Pass:
            return ForwardingRuleResult::pass();
        case ForwardingVerdict::Resolve:
            return ForwardingRuleResult::resolve(decision_);
        case ForwardingVerdict::Reject:
            return ForwardingRuleResult::reject(decision_.error);
        }
        return ForwardingRuleResult::reject("unknown forwarding verdict");
    }

private:
    const char* name_ = nullptr;
    ForwardingVerdict verdict_ = ForwardingVerdict::Pass;
    ForwardingDecision decision_;
};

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

void testForwardingRuleResultFormat() {
    const auto pass = ForwardingRuleResult::pass();
    assert(pass.verdict == ForwardingVerdict::Pass);
    assert(pass.decision.action == ForwardingAction::None);

    ForwardingDecision route;
    route.action = ForwardingAction::UplinkForward;
    route.targetGuid = "member-2";
    route.groupId = 2002;
    route.error = "ignored";
    const auto resolve = ForwardingRuleResult::resolve(route);
    assert(resolve.verdict == ForwardingVerdict::Resolve);
    assert(resolve.decision.action == ForwardingAction::UplinkForward);
    assert(resolve.decision.targetGuid == "member-2");
    assert(resolve.decision.groupId == 2002);
    assert(resolve.decision.error.empty());

    ForwardingDecision invalidRoute;
    invalidRoute.action = ForwardingAction::None;
    const auto invalid = ForwardingRuleResult::resolve(invalidRoute);
    assert(invalid.verdict == ForwardingVerdict::Reject);
    assert(invalid.decision.action == ForwardingAction::Reject);

    const auto reject = ForwardingRuleResult::reject("denied");
    assert(reject.verdict == ForwardingVerdict::Reject);
    assert(reject.decision.action == ForwardingAction::Reject);
    assert(reject.decision.error == "denied");

    assert(std::string(forwardingVerdictName(ForwardingVerdict::Resolve)) ==
           "Resolve");
}

void testForwardingVerdictChain() {
    ForwardingRuleSet rules;
    ForwardingDecision firstRoute;
    firstRoute.action = ForwardingAction::LocalDeliver;
    firstRoute.targetGuid = "first";
    firstRoute.targetConnectionId = 11;
    rules.add(std::make_unique<VerdictRule>(
        "first", ForwardingVerdict::Resolve, firstRoute));
    rules.add(std::make_unique<VerdictRule>(
        "pass", ForwardingVerdict::Pass, ForwardingDecision{}));
    ForwardingDecision secondRoute;
    secondRoute.action = ForwardingAction::UplinkForward;
    secondRoute.targetGuid = "second";
    secondRoute.groupId = 2002;
    rules.add(std::make_unique<VerdictRule>(
        "second", ForwardingVerdict::Resolve, secondRoute));
    ForwardingDecision denied;
    denied.error = "blocked";
    rules.add(std::make_unique<VerdictRule>(
        "deny", ForwardingVerdict::Reject, denied));

    ForwardingContext context;
    context.groupId = 1001;
    ForwardingRequest request;
    request.targetGuid = "member-2";

    // Pass does not produce a route; the later Resolve overrides the earlier
    // one using the same uniform result format.
    rules.select({0, 1, 2});
    const auto overridden = rules.decide(context, request);
    assert(overridden.action == ForwardingAction::UplinkForward);
    assert(overridden.targetGuid == "second");
    assert(overridden.groupId == 2002);

    // Reject short-circuits the rest of the chain.
    rules.select({0, 1, 3, 2});
    const auto rejected = rules.decide(context, request);
    assert(rejected.action == ForwardingAction::Reject);
    assert(rejected.error == "blocked");

    // A chain with only Pass rules produces a deterministic rejection.
    rules.select({1});
    const auto noRoute = rules.decide(context, request);
    assert(noRoute.action == ForwardingAction::Reject);
    assert(noRoute.error == "no forwarding rule produced a route");
}

void testGuidGroupForwardingRule() {
    ForwardingRuleSet rules;
    rules.add(std::make_unique<GuidGroupForwardingRule>(
        [](const std::string& guid, ForwardingCandidate* out) {
            if (guid != "member-2") {
                return false;
            }
            if (out) {
                out->guid = guid;
                out->groupId = 1001;
                out->connectionId = 77;
                out->online = true;
            }
            return true;
        }));

    ForwardingContext context;
    context.groupId = 1001;
    context.senderGuid = "member-1";
    ForwardingRequest request;
    request.targetGuid = "member-2";
    const auto local = rules.decide(context, request);
    assert(local.action == ForwardingAction::LocalDeliver);
    assert(local.targetGuid == "member-2");
    assert(local.groupId == 1001);

    request.targetGuid = "member-in-other-group";
    const auto uplink = rules.decide(context, request);
    assert(uplink.action == ForwardingAction::UplinkForward);

    request.targetGuid.clear();
    const auto rejected = rules.decide(context, request);
    assert(rejected.action == ForwardingAction::Reject);
}

void testGroupForwardingRule() {
    ForwardingRuleSet rules;
    rules.add(std::make_unique<GroupForwardingRule>(
        [](std::uint32_t groupId, ForwardingCandidate* out) {
            if (groupId != 2002) {
                return false;
            }
            if (out) {
                out->groupId = groupId;
                out->connectionId = 88;
                out->online = true;
            }
            return true;
        }));

    ForwardingContext context;
    context.groupId = 1001;
    ForwardingRequest request;
    request.targetGroupId = 2002;
    const auto delivered = rules.decide(context, request);
    assert(delivered.action == ForwardingAction::LocalDeliver);
    assert(delivered.targetConnectionId == 88);

    request.targetGroupId = 1001;
    assert(rules.decide(context, request).action == ForwardingAction::Reject);
    request.targetGroupId = 9999;
    assert(rules.decide(context, request).action == ForwardingAction::Reject);
}

void testForwardingRuleChainSelection() {
    ForwardingRuleSet rules;
    rules.add(std::make_unique<GuidGroupForwardingRule>(
        [](const std::string& guid, ForwardingCandidate* out) {
            if (guid != "member-2") {
                return false;
            }
            if (out) {
                out->guid = guid;
                out->groupId = 1001;
                out->connectionId = 77;
                out->online = true;
            }
            return true;
        }));
    rules.add(std::make_unique<RoleForwardingRule>(
        std::vector<std::uint32_t>{10},
        std::vector<std::uint32_t>{20},
        [](const std::string& guid, ForwardingCandidate* out) {
            if (guid != "member-2") {
                return false;
            }
            if (out) {
                out->guid = guid;
                out->roleId = 20;
                out->online = true;
            }
            return true;
        }));
    rules.add(std::make_unique<GroupForwardingRule>(
        [](std::uint32_t groupId, ForwardingCandidate* out) {
            if (groupId != 2002) {
                return false;
            }
            if (out) {
                out->groupId = groupId;
                out->connectionId = 88;
                out->online = true;
            }
            return true;
        }));
    assert(rules.size() == 3);

    ForwardingContext context;
    context.groupId = 1001;
    context.senderGuid = "member-1";
    context.senderRoleId = 10;
    ForwardingRequest request;
    request.targetGuid = "member-2";

    // Chain 1,2: the guid/group rule produces the route, the role rule is a
    // condition-only rule and does not replace it.
    rules.select({0, 1});
    auto decision = rules.decide(context, request);
    assert(decision.action == ForwardingAction::LocalDeliver);
    assert(decision.targetConnectionId == 0);

    // Chain 1,3: the group rule runs later and overrides the earlier uplink
    // decision with the concrete group server connection.
    request.targetGroupId = 2002;
    rules.select({0, 2});
    decision = rules.decide(context, request);
    assert(decision.action == ForwardingAction::LocalDeliver);
    assert(decision.targetConnectionId == 88);

    // Chain 2,3: the role filter passes and the group rule provides the route.
    rules.select({1, 2});
    decision = rules.decide(context, request);
    assert(decision.action == ForwardingAction::LocalDeliver);
    assert(decision.targetConnectionId == 88);

    // If a condition rule in the chain fails, the whole chain rejects.
    context.senderRoleId = 99;
    decision = rules.decide(context, request);
    assert(decision.action == ForwardingAction::Reject);

    // No terminal rule selected means no route.
    rules.select({1});
    decision = rules.decide(context, request);
    assert(decision.action == ForwardingAction::Reject);
}

} // namespace

void runMessageForwarderTests() {
    testForwardAndDuplicate();
    testSameBodyDifferentSource();
    testInvalidAndPartial();
    testConcurrentOrdering();
    testForwardingRuleResultFormat();
    testForwardingVerdictChain();
    testGuidGroupForwardingRule();
    testGroupForwardingRule();
    testForwardingRuleChainSelection();

    std::cout << "MessageForwarder tests passed" << std::endl;
}

} // namespace sc::tests
