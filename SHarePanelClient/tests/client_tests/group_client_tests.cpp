#include "group_client_tests.h"

#include <cassert>
#include <string>
#include <vector>

#include <QJsonArray>
#include <QJsonObject>

#include "SharePanel/Group/GroupProtocol.h"

namespace sc::tests {
namespace {

GroupClientConfig makeConfig() {
    GroupClientConfig config;
    config.guid = "guid-alice";
    config.name = "alice";
    config.account = "alice-account";
    config.password = "secret";
    return config;
}

Bytes makeAuthResponse(bool ok,
                       std::uint32_t groupId,
                       const std::string& error = {}) {
    QJsonObject value;
    value.insert(QStringLiteral("kind"), QStringLiteral("group.auth.resp"));
    value.insert(QStringLiteral("requestId"), 1);
    value.insert(QStringLiteral("ok"), ok);
    value.insert(QStringLiteral("error"), QString::fromStdString(error));
    if (ok) {
        value.insert(QStringLiteral("groupId"), static_cast<int>(groupId));
        value.insert(QStringLiteral("guid"), QStringLiteral("guid-alice"));
        value.insert(QStringLiteral("name"), QStringLiteral("alice"));
        value.insert(QStringLiteral("alias"), QStringLiteral("alice-1"));
        value.insert(QStringLiteral("clientRoleId"), 10);
        value.insert(QStringLiteral("clientRoleName"),
                     QStringLiteral("sensor"));
    }

    Bytes wire;
    encodeGroupControl(value, &wire);
    return wire;
}

void testGroupControlEnvelope() {
    QJsonObject value;
    value.insert(QStringLiteral("kind"), QStringLiteral("group.ping"));

    Bytes wire;
    assert(encodeGroupControl(value, &wire));
    assert(isGroupControl(wire));

    QJsonObject decoded;
    assert(decodeGroupControl(wire, &decoded));
    assert(decoded.value(QStringLiteral("kind")).toString() ==
           QStringLiteral("group.ping"));

    const Bytes notControl{1, 2, 3};
    assert(!isGroupControl(notControl));
    assert(!decodeGroupControl(notControl, &decoded));
}

void testAuthRequest() {
    GroupClientController client(makeConfig());
    const Bytes wire = client.buildAuthRequest();
    assert(isGroupControl(wire));

    QJsonObject decoded;
    assert(decodeGroupControl(wire, &decoded));
    assert(decoded.value(QStringLiteral("kind")).toString() ==
           QStringLiteral("group.auth.req"));
    assert(decoded.value(QStringLiteral("account")).toString() ==
           QStringLiteral("alice-account"));
    assert(decoded.value(QStringLiteral("password")).toString() ==
           QStringLiteral("secret"));
    assert(decoded.value(QStringLiteral("guid")).toString() ==
           QStringLiteral("guid-alice"));
    assert(decoded.value(QStringLiteral("name")).toString() ==
           QStringLiteral("alice"));
    assert(!decoded.value(QStringLiteral("requestId")).toVariant().isNull());
}

void testAuthResponseUpdatesState() {
    bool authNotified = false;
    bool authOk = false;
    std::uint32_t authGroupId = 0;
    std::string authError;

    GroupClientConfig config = makeConfig();
    config.authHandler = [&](bool ok, std::uint32_t groupId,
                              const std::string& error) {
        authNotified = true;
        authOk = ok;
        authGroupId = groupId;
        authError = error;
    };

    GroupClientController client(config);
    assert(!client.state().authenticated);

    assert(client.handle(makeAuthResponse(true, 1001)));
    const auto state = client.state();
    assert(state.authenticated);
    assert(state.groupId == 1001);
    assert(state.guid == "guid-alice");
    assert(state.name == "alice");
    assert(state.alias == "alice-1");
    assert(state.roleId == 10);
    assert(state.roleName == "sensor");
    assert(authNotified);
    assert(authOk);
    assert(authGroupId == 1001);
}

void testAuthFailureKeepsClientUnauthenticated() {
    bool authNotified = false;
    bool authOk = true;
    std::string authError;

    GroupClientConfig config = makeConfig();
    config.authHandler = [&](bool ok, std::uint32_t, const std::string& error) {
        authNotified = true;
        authOk = ok;
        authError = error;
    };

    GroupClientController client(config);
    assert(client.handle(makeAuthResponse(false, 0, "invalid password")));
    assert(!client.state().authenticated);
    assert(authNotified);
    assert(!authOk);
    assert(authError == "invalid password");
}

void testPeerListRequest() {
    GroupClientController client(makeConfig());
    const Bytes wire = client.buildPeerListRequest();
    assert(isGroupControl(wire));

    QJsonObject decoded;
    assert(decodeGroupControl(wire, &decoded));
    assert(decoded.value(QStringLiteral("kind")).toString() ==
           QStringLiteral("group.list.req"));
    assert(decoded.value(QStringLiteral("guid")).toString() ==
           QStringLiteral("guid-alice"));
}

void testPeerListResponse() {
    std::vector<GroupPeerInfo> peers;
    bool notified = false;

    GroupClientConfig config = makeConfig();
    config.peerListHandler = [&](const std::vector<GroupPeerInfo>& list,
                                  const std::string&) {
        peers = list;
        notified = true;
    };

    GroupClientController client(config);

    QJsonObject peer;
    peer.insert(QStringLiteral("guid"), QStringLiteral("guid-bob"));
    peer.insert(QStringLiteral("name"), QStringLiteral("bob"));
    peer.insert(QStringLiteral("alias"), QStringLiteral("bob-1"));
    peer.insert(QStringLiteral("groupId"), 1001);
    peer.insert(QStringLiteral("online"), true);

    QJsonObject value;
    value.insert(QStringLiteral("kind"), QStringLiteral("group.list.resp"));
    value.insert(QStringLiteral("requestId"), 2);
    value.insert(QStringLiteral("ok"), true);
    value.insert(QStringLiteral("error"), QString());
    value.insert(QStringLiteral("clients"), QJsonArray{peer});

    Bytes wire;
    encodeGroupControl(value, &wire);
    assert(client.handle(wire));
    assert(notified);
    assert(peers.size() == 1);
    assert(peers.front().guid == "guid-bob");
    assert(peers.front().alias == "bob-1");
    assert(peers.front().online);
}

void testSendRequest() {
    GroupClientController client(makeConfig());
    const Bytes payload{'h', 'i'};
    const Bytes wire = client.buildSendRequest("guid-bob", payload);
    assert(isGroupControl(wire));

    QJsonObject decoded;
    assert(decodeGroupControl(wire, &decoded));
    assert(decoded.value(QStringLiteral("kind")).toString() ==
           QStringLiteral("group.send.req"));
    assert(decoded.value(QStringLiteral("targetGuid")).toString() ==
           QStringLiteral("guid-bob"));
    assert(decoded.value(QStringLiteral("guid")).toString() ==
           QStringLiteral("guid-alice"));
    assert(!decoded.value(QStringLiteral("payload")).toString().isEmpty());
}

void testSendDataRequestAndDelivery() {
    std::string deliveredSender;
    Bytes deliveredBody;
    bool delivered = false;

    GroupClientConfig config = makeConfig();
    config.messageHandler = [&](const std::string& sender, const Bytes& body) {
        deliveredSender = sender;
        deliveredBody = body;
        delivered = true;
    };

    GroupClientController client(config);

    const Bytes payload{'d', 'a', 't', 'a'};
    const Bytes request = client.buildSendDataRequest("guid-bob", payload);
    GroupDataRouting routing;
    Bytes body;
    assert(decodeGroupDataMessage(request, &routing, &body));
    assert(routing.kind == kGroupDataSendRequest);
    assert(routing.targetGuid == "guid-bob");
    assert(routing.guid == "guid-alice");
    assert(body == payload);

    GroupDataRouting incoming;
    incoming.kind = kGroupDataDeliver;
    incoming.senderGuid = "guid-bob";
    incoming.targetGuid = "guid-alice";
    Bytes incomingWire;
    assert(buildGroupDataMessage(incoming, payload, &incomingWire));
    assert(client.handle(incomingWire));
    assert(delivered);
    assert(deliveredSender == "guid-bob");
    assert(deliveredBody == payload);
}

void testSendResultResponse() {
    bool notified = false;
    bool resultOk = false;

    GroupClientConfig config = makeConfig();
    config.sendResultHandler = [&](bool ok, const std::string&) {
        notified = true;
        resultOk = ok;
    };

    GroupClientController client(config);

    GroupDataRouting response;
    response.kind = kGroupDataSendResponse;
    response.requestId = 7;
    response.ok = true;
    Bytes wire;
    assert(buildGroupDataMessage(response, {}, &wire));
    assert(client.handle(wire));
    assert(notified);
    assert(resultOk);
}

} // namespace

void runGroupClientTests() {
    testGroupControlEnvelope();
    testAuthRequest();
    testAuthResponseUpdatesState();
    testAuthFailureKeepsClientUnauthenticated();
    testPeerListRequest();
    testPeerListResponse();
    testSendRequest();
    testSendDataRequestAndDelivery();
    testSendResultResponse();
}

} // namespace sc::tests
