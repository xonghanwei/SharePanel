#include "priority_tests.h"

#include <cassert>
#include <iostream>

#include "SharePanel/Flow/PriorityArbiter.h"
#include "SharePanel/Flow/PriorityClient.h"
#include "SharePanel/Flow/PriorityProtocol.h"

namespace sc::tests {
namespace {

priority::PriorityBid makeBid(std::uint32_t clientId,
                              std::uint64_t seq,
                              std::uint8_t level,
                              std::uint64_t waitUs,
                              std::uint32_t bytes) {
    priority::PriorityBid bid;
    bid.clientId = clientId;
    bid.bidSeq = seq;
    bid.desiredLevel = level;
    bid.waitHintUs = waitUs;
    bid.dataSizeHint = bytes;
    return bid;
}

void testCodec() {
    auto bid = makeBid(10, 7, 2, 5000, 1024);
    auto encodedBid = priority::encodeBidControl(bid);
    assert(encodedBid.ok());
    assert(encodedBid.value.size() == priority::kBidPayloadSize);

    auto decodedBid = priority::decodeBidControl(encodedBid.value);
    assert(decodedBid.ok());
    assert(decodedBid.value.clientId == 10);
    assert(decodedBid.value.bidSeq == 7);
    assert(decodedBid.value.desiredLevel == 2);
    assert(decodedBid.value.waitHintUs == 5000);
    assert(decodedBid.value.dataSizeHint == 1024);

    encodedBid.value[0] ^= 0x01;
    assert(priority::decodeBidControl(encodedBid.value).error == ErrorCode::CrcFailed);
    assert(priority::decodeBidControl(Bytes(8, 0)).error == ErrorCode::InvalidPayload);

    priority::PriorityResult result;
    result.clientId = 10;
    result.bidSeq = 7;
    result.resultCode = static_cast<std::uint8_t>(priority::ResultCode::Grant);
    result.grantedLevel = 2;
    result.tokenId = 99;
    result.windowStartUs = 1000;
    result.windowEndUs = 6000;
    result.nextBidUs = 2000;

    auto encodedResult = priority::encodeResultControl(result);
    assert(encodedResult.ok());
    assert(encodedResult.value.size() == priority::kResultPayloadSize);

    auto decodedResult = priority::decodeResultControl(encodedResult.value);
    assert(decodedResult.ok());
    assert(decodedResult.value.tokenId == 99);
    assert(decodedResult.value.windowEndUs == 6000);
    assert(decodedResult.value.resultCode ==
           static_cast<std::uint8_t>(priority::ResultCode::Grant));

    encodedResult.value[10] ^= 0x01;
    assert(priority::decodeResultControl(encodedResult.value).error == ErrorCode::CrcFailed);
}

void testSingleClientGrant() {
    flow::PriorityArbiterConfig config;
    config.decideWindowUs = 0;
    config.minBidIntervalUs = 1000;
    config.grantWindowUs = 5000;

    flow::PriorityArbiter arbiter(config);
    assert(arbiter.observeClient(1, 0) == flow::ArbiterStatus::Ok);

    auto outcomes = arbiter.submitAndDecide(makeBid(1, 1, 1, 0, 1024), 0);
    assert(outcomes.size() == 1);
    assert(outcomes[0].result.resultCode ==
           static_cast<std::uint8_t>(priority::ResultCode::Grant));
    assert(outcomes[0].result.tokenId != 0);
    assert(outcomes[0].result.windowEndUs == 5000);
    assert(arbiter.snapshot().activeTokens == 1);

    const auto token = outcomes[0].result.tokenId;
    assert(arbiter.validateToken(token, 1, 1000, 1024));
    assert(!arbiter.validateToken(token, 2, 1000, 1024));
    assert(!arbiter.validateToken(token, 1, 6000, 1024));
    assert(arbiter.consumeToken(token));
    assert(!arbiter.consumeToken(token));
}

void testConflictRanking() {
    flow::PriorityArbiterConfig config;
    config.decideWindowUs = 1000;
    config.minBidIntervalUs = 0;
    config.maxGrantsPerWindow = 1;

    flow::PriorityArbiter arbiter(config);
    arbiter.observeClient(1, 0);
    arbiter.observeClient(2, 0);

    assert(arbiter.submit(makeBid(1, 1, 1, 1000, 512), 0) == flow::ArbiterStatus::Ok);
    assert(arbiter.submit(makeBid(2, 1, 3, 10, 512), 0) == flow::ArbiterStatus::Ok);
    assert(arbiter.decide(0).empty());
    assert(arbiter.snapshot().pendingBids == 2);

    auto outcomes = arbiter.decide(1000);
    assert(outcomes.size() == 2);

    const priority::PriorityResult* grant = nullptr;
    const priority::PriorityResult* defer = nullptr;
    for (const auto& outcome : outcomes) {
        if (outcome.result.resultCode ==
            static_cast<std::uint8_t>(priority::ResultCode::Grant)) {
            grant = &outcome.result;
        } else {
            defer = &outcome.result;
        }
    }
    assert(grant != nullptr && defer != nullptr);
    assert(grant->clientId == 2);
    assert(defer->clientId == 1);
    assert(defer->resultCode == static_cast<std::uint8_t>(priority::ResultCode::Defer));
    assert(arbiter.snapshot().pendingBids == 0);
}

void testIntervalViolationAndReject() {
    flow::PriorityArbiterConfig config;
    config.minBidIntervalUs = 1000;
    flow::PriorityArbiter arbiter(config);
    arbiter.observeClient(3, 0);

    assert(arbiter.submit(makeBid(3, 1, 1, 0, 256), 0) == flow::ArbiterStatus::Ok);
    assert(arbiter.submit(makeBid(3, 2, 1, 0, 256), 500) ==
           flow::ArbiterStatus::IntervalViolation);
    assert(arbiter.submit(makeBid(3, 1, 1, 0, 256), 2000) ==
           flow::ArbiterStatus::DuplicateSequence);
    assert(arbiter.submit(makeBid(4, 1, 1, 0, 256), 2000) ==
           flow::ArbiterStatus::ClientNotRegistered);

    auto reject = arbiter.makeRejectResult(
        makeBid(3, 9, 1, 0, 256), priority::ReasonCode::Flood, 2000);
    assert(reject.resultCode == static_cast<std::uint8_t>(priority::ResultCode::Deny));
    assert(reject.reasonCode == static_cast<std::uint8_t>(priority::ReasonCode::Flood));
}

void testClientController() {
    priority::PriorityBid captured;
    flow::PriorityClientConfig config;
    config.minBidIntervalUs = 1000;

    flow::PriorityClient client(7, [&](const priority::PriorityBid& bid) {
        captured = bid;
        return true;
    }, config);

    assert(client.requestPriority(2, 1024, 0));
    assert(captured.clientId == 7);
    assert(captured.bidSeq == 1);
    assert(captured.desiredLevel == 2);
    assert(captured.dataSizeHint == 1024);
    assert(!client.requestPriority(2, 1024, 500));

    priority::PriorityResult result;
    result.clientId = 7;
    result.bidSeq = 1;
    result.resultCode = static_cast<std::uint8_t>(priority::ResultCode::Grant);
    result.grantedLevel = 2;
    result.tokenId = 55;
    result.windowStartUs = 1000;
    result.windowEndUs = 6000;

    client.onResult(result, 600);
    assert(client.hasGrant(1000));
    auto grant = client.takeGrant(1000);
    assert(grant.tokenId == 55);
    assert(!client.hasGrant(1000));
}

} // namespace

void runPriorityTests() {
    testCodec();
    testSingleClientGrant();
    testConflictRanking();
    testIntervalViolationAndReject();
    testClientController();

    std::cout << "Priority tests passed" << std::endl;
}

} // namespace sc::tests
