#include "routing_tests.h"

#include <algorithm>
#include <cassert>
#include <iostream>
#include <memory>
#include <vector>

#include "SharePanel/Core/Routing.h"

namespace sc::tests {
namespace {

std::shared_ptr<RouteTable> makePopulatedTable(
    std::shared_ptr<SessionRegistry>& sessions,
    std::shared_ptr<GroupRegistry>& groups) {
    sessions = std::make_shared<SessionRegistry>();
    groups = std::make_shared<GroupRegistry>();
    sessions->registerClient(10, "127.0.0.1", 9001, 1000);
    sessions->registerClient(11, "127.0.0.1", 9002, 1000);
    sessions->registerClient(12, "127.0.0.1", 9003, 1000);
    groups->joinGroup(10, 100, 1000);
    groups->joinGroup(11, 100, 1000);
    groups->joinGroup(12, 200, 1000);
    return std::make_shared<RouteTable>(sessions, groups);
}

bool containsId(const std::vector<std::uint32_t>& ids, std::uint32_t id) {
    return std::find(ids.begin(), ids.end(), id) != ids.end();
}

void testSessionRegistry() {
    SessionRegistry registry;
    assert(registry.registerClient(10, "127.0.0.1", 9001, 1000));
    assert(registry.registerClient(11, "127.0.0.1", 9002, 1000));
    assert(!registry.registerClient(10, "127.0.0.1", 9001, 1100));

    EndpointInfo endpoint;
    assert(registry.get(10, endpoint));
    assert(endpoint.host == "127.0.0.1");
    assert(endpoint.port == 9001);
    assert(endpoint.lastSeenUs == 1100);
    assert(!registry.get(99, endpoint));

    assert(registry.contains(10));
    assert(!registry.contains(99));
    assert(registry.touch(10, 2000));
    assert(!registry.touch(99, 2000));
    assert(registry.get(10, endpoint) && endpoint.lastSeenUs == 2000);

    std::vector<EndpointInfo> endpoints;
    registry.snapshot(endpoints);
    assert(endpoints.size() == 2);
    std::vector<std::uint32_t> ids;
    registry.snapshot(ids);
    assert(ids.size() == 2 && ids[0] == 10 && ids[1] == 11);

    assert(registry.pruneExpired(2300, 400) == 1);
    assert(!registry.contains(11));
    assert(registry.contains(10));
    assert(registry.pruneExpired(2399, 400) == 0);

    assert(registry.unregisterClient(10));
    assert(!registry.unregisterClient(10));
    assert(!registry.contains(10));
}

void testGroupRegistry() {
    GroupRegistry registry;
    assert(registry.joinGroup(10, 100, 1000));
    assert(!registry.joinGroup(10, 100, 1100));
    assert(registry.joinGroup(11, 100, 1000));
    assert(registry.joinGroup(12, 200, 1000));
    assert(registry.isMember(10, 100));
    assert(!registry.isMember(12, 100));

    const auto hundred = registry.members(100);
    assert(hundred.size() == 2 && hundred[0] == 10 && hundred[1] == 11);
    const auto groupsOfTen = registry.groupsOf(10);
    assert(groupsOfTen.size() == 1 && groupsOfTen[0] == 100);

    assert(registry.leaveGroup(10, 100));
    assert(!registry.leaveGroup(10, 100));
    assert(registry.members(100).size() == 1);
    assert(registry.groupsOf(10).empty());

    assert(registry.removeClient(11) == 1);
    assert(registry.members(100).empty());
    assert(registry.groupsOf(11).empty());
    assert(registry.members(200).size() == 1 &&
           registry.members(200)[0] == 12);
}

void testRouteResolution() {
    std::shared_ptr<SessionRegistry> sessions;
    std::shared_ptr<GroupRegistry> groups;
    auto table = makePopulatedTable(sessions, groups);

    RouteKey unicast;
    unicast.sourceId = 10;
    unicast.targetId = 11;
    unicast.delivery = DeliveryMode::Unicast;
    auto resolution = table->resolve(unicast);
    assert(resolution.ok && resolution.targets.size() == 1 &&
           resolution.targets[0] == 11);

    unicast.targetId = 99;
    resolution = table->resolve(unicast);
    assert(!resolution.ok && resolution.targets.empty());

    RouteKey multicast;
    multicast.sourceId = 10;
    multicast.groupId = 100;
    multicast.delivery = DeliveryMode::Multicast;
    resolution = table->resolve(multicast);
    assert(resolution.ok && resolution.targets.size() == 2 &&
           resolution.targets[0] == 10 && resolution.targets[1] == 11);

    multicast.groupId = 999;
    assert(table->resolve(multicast).targets.empty());

    RouteKey broadcast;
    broadcast.sourceId = 10;
    broadcast.delivery = DeliveryMode::Broadcast;
    resolution = table->resolve(broadcast);
    assert(resolution.ok && resolution.targets.size() == 3);

    multicast.groupId = 100;
    multicast.destinationId = 11;
    resolution = table->resolve(multicast);
    assert(resolution.ok && resolution.targets.size() == 1 &&
           resolution.targets[0] == 11);

    broadcast.destinationId = 200;
    resolution = table->resolve(broadcast);
    assert(resolution.ok && resolution.targets.size() == 1 &&
           resolution.targets[0] == 12);

    const auto filtered = table->filterByDestination({10, 11, 12}, 0);
    assert(filtered.size() == 3);
}

void testMessageRouter() {
    std::shared_ptr<SessionRegistry> sessions;
    std::shared_ptr<GroupRegistry> groups;
    auto table = makePopulatedTable(sessions, groups);
    MessageRouter router(table);

    Message message;
    message.header.senderId = 10;
    message.header.targetId = 11;
    message.header.groupId = 100;
    message.header.delivery =
        static_cast<std::uint8_t>(DeliveryMode::Broadcast);
    message.header.qos = static_cast<std::uint8_t>(QosLevel::AckNack);
    message.destination.destinationId = kAllReceivers;

    const auto targets = router.route(message);
    assert(targets.size() == 3);
    assert(containsId(targets, 10));
    assert(containsId(targets, 11));
    assert(containsId(targets, 12));

    message.header.delivery =
        static_cast<std::uint8_t>(DeliveryMode::Unicast);
    const auto unicastTargets = router.route(message);
    assert(unicastTargets.size() == 2);
    assert(containsId(unicastTargets, 10) &&
           containsId(unicastTargets, 11));

    message.header.delivery =
        static_cast<std::uint8_t>(DeliveryMode::Broadcast);
    message.destination.destinationId = 200;
    const auto scopedTargets = router.route(message);
    assert(!containsId(scopedTargets, 11));
    assert(containsId(scopedTargets, 12));
    assert(containsId(scopedTargets, 10));
}

} // namespace

void runRoutingTests() {
    testSessionRegistry();
    testGroupRegistry();
    testRouteResolution();
    testMessageRouter();

    std::cout << "Routing tests passed" << std::endl;
}

} // namespace sc::tests
