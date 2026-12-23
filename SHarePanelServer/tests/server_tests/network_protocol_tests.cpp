#include "network_protocol_tests.h"

#include <cassert>
#include <functional>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QEventLoop>

#include "SharePanel/Net/CloudTransports.h"
#include "SharePanel/Net/LocalServer.h"
#include "SharePanel/Net/TcpControlChannel.h"
#include "SharePanel/SDK/SharePanelServerSdk.h"

namespace sc::tests {
namespace {

void testTcpFrame() {
    const QByteArray frame = TcpFrame::encode(QByteArray("sharepanel"));
    assert(frame.size() == 14);
    assert(static_cast<unsigned char>(frame[0]) == 0);
    assert(static_cast<unsigned char>(frame[1]) == 0);
    assert(static_cast<unsigned char>(frame[2]) == 0);
    assert(static_cast<unsigned char>(frame[3]) == 10);
    assert(frame.mid(4) == QByteArray("sharepanel"));

    const Bytes source{0, 1, 2, 255};
    const QByteArray converted = bytesToQByteArray(source);
    assert(converted.size() == 4);
    assert(qByteArrayToBytes(converted) == source);
}

void testLoopbackCloudTransport() {
    LoopbackCloudTransport transport;
    assert(transport.connect().error == ErrorCode::Ok);
    assert(transport.healthy());

    std::vector<std::string> receivedTopics;
    std::vector<Bytes> receivedPayloads;
    assert(transport.subscribe("env/", [&](const std::string& topic,
                                           const Bytes& payload) {
        receivedTopics.push_back(topic);
        receivedPayloads.push_back(payload);
    }));

    const Bytes payload{10, 20, 30};
    const auto result = transport.publish("env/42", payload);
    assert(result.ok());
    assert(receivedTopics.size() == 1 && receivedTopics[0] == "env/42");
    assert(receivedPayloads.size() == 1 && receivedPayloads[0] == payload);

    transport.publish("other/42", payload);
    assert(receivedTopics.size() == 1);

    transport.close();
    assert(!transport.healthy());
}

void testTransportSelectorFallback() {
    auto failed = std::make_shared<UnsupportedCloudTransport>(
        CloudProtocol::Mqtt, "forced failure");
    auto local = std::make_shared<LoopbackCloudTransport>();
    assert(failed->connect().error == ErrorCode::Unsupported);
    assert(local->connect().error == ErrorCode::Ok);

    TransportSelector selector(failed, local);
    int calls = 0;
    assert(selector.subscribe("env/", [&](const std::string&, const Bytes&) {
        ++calls;
    }));

    const auto result = selector.publish("env/77", Bytes{1, 2, 3});
    assert(result.ok());
    assert(calls == 1);
    assert(selector.healthy());
    assert(selector.active() == local.get());
}

void testLocalServerWiring() {
    LocalServer server;
    assert(LocalServer::kMaxClientCount == 35);
    assert(server.maxClientCount() == 35);
    assert(server.sessionRegistry());
    assert(server.groupRegistry());
    assert(server.routeTable());
    assert(server.ackNackSnapshot().pending.empty());
    assert(server.heartbeatReplyEnabled());
}

void testFactoryAndUnsupported() {
    CloudTransportConfig config;
    config.type = CloudProtocol::Local;
    auto local = createCloudTransport(config);
    assert(local && local->protocol() == CloudProtocol::Local);

    config.type = CloudProtocol::Http;
    auto http = createCloudTransport(config);
    assert(http && http->protocol() == CloudProtocol::Http);
    assert(http->connect().error == ErrorCode::InvalidArgument);
    assert(!http->subscribe("env/", nullptr));

    UnsupportedCloudTransport unsupported(CloudProtocol::WebSocket);
    assert(unsupported.connect().error == ErrorCode::Unsupported);
    assert(unsupported.publish("env", Bytes{}).error == ErrorCode::Unsupported);
    assert(!unsupported.subscribe("env", nullptr));
    assert(!unsupported.healthy());
}

void testServerSideTypesAreAvailable() {
    using namespace sc::sdk;
    assert(SharePanelServerSdk::kMaxClientCount == 35);
    assert(std::string(SharePanelServerSdk::kRejectReasonClientLimit) ==
           "client_limit_reached");
}

} // namespace

void runNetworkProtocolTests() {
    testTcpFrame();
    testLoopbackCloudTransport();
    testTransportSelectorFallback();
    testLocalServerWiring();
    testFactoryAndUnsupported();
    testServerSideTypesAreAvailable();

    std::cout << "Network protocol tests passed" << std::endl;
}

} // namespace sc::tests
