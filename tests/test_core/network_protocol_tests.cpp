#include "network_protocol_tests.h"

#include <atomic>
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
#include "SharePanel/Net/LocalClient.h"
#include "SharePanel/Net/LocalServer.h"
#include "SharePanel/Net/TcpControlChannel.h"
#include "SharePanel/SDK/SharePanelSdk.h"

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

void testLocalStackWiring() {
    LocalServer server;
    assert(LocalServer::kMaxClientCount == 35);
    assert(server.maxClientCount() == 35);
    assert(server.sessionRegistry());
    assert(server.groupRegistry());
    assert(server.routeTable());
    assert(server.ackNackSnapshot().pending.empty());

    LocalClient client(42, {42});
    assert(client.clientId() == 42);
    assert(client.ackNackSnapshot().pending.empty());
    assert(!client.connectionRejected());
    assert(client.rejectionReason() ==
           LocalClient::ConnectionRejectReason::None);

    identity::ClientGuid guid{};
    guid[0] = 1;
    guid[31] = 2;
    const auto derived = LocalClient::clientIdFromGuid(guid);
    assert(derived != 0);
    assert(derived == LocalClient::clientIdFromGuid(guid));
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

void pumpEvents(int ms) {
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < ms) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
    }
}

std::string bytesText(const Bytes& bytes) {
    return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

void waitUntil(const std::function<bool()>& condition, int timeoutMs) {
    QElapsedTimer timer;
    timer.start();
    while (!condition() && timer.elapsed() < timeoutMs) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
    }
}

void testTcpClientLimitAndReject() {
    TcpServerChannel server;
    assert(server.maxClientCount() == kMaxClientCount);
    assert(server.start(0));

    std::vector<std::unique_ptr<TcpClientChannel>> clients;
    clients.reserve(kMaxClientCount);
    for (std::size_t i = 0; i < kMaxClientCount; ++i) {
        auto client = std::make_unique<TcpClientChannel>();
        assert(client->connectTo("127.0.0.1", server.serverPort()));
        clients.push_back(std::move(client));
        pumpEvents(1);
    }
    pumpEvents(50);
    assert(server.clientCount() == static_cast<int>(kMaxClientCount));

    std::string rejectedReason;
    TcpClientChannel rejectedClient;
    rejectedClient.setRejectHandler(
        [&rejectedReason](const std::string& reason) {
            rejectedReason = reason;
        });
    assert(rejectedClient.connectTo("127.0.0.1", server.serverPort()));

    QElapsedTimer timer;
    timer.start();
    while (rejectedReason.empty() && timer.elapsed() < 1000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
    }

    assert(rejectedReason == kRejectReasonClientLimit);
    assert(rejectedClient.connectionRejected());
    assert(rejectedClient.rejectionReason() == kRejectReasonClientLimit);

    pumpEvents(150);
    assert(server.clientCount() == static_cast<int>(kMaxClientCount));
    assert(server.rejectedConnectionCount() == 1);
}

void testTcpSlowClientIsolation() {
    TcpServerChannel server;
    server.setMaxPendingFramesPerClient(1);
    assert(server.start(0));

    TcpClientChannel client;
    assert(client.connectTo("127.0.0.1", server.serverPort()));
    pumpEvents(50);
    assert(server.clientCount() == 1);

    server.broadcast(QByteArray("first"));
    server.broadcast(QByteArray("second"));
    pumpEvents(200);

    assert(server.slowClientDisconnectCount() >= 1);
    pumpEvents(150);
    assert(server.clientCount() == 0);
}

void testTcpServerSendToClient() {
    TcpServerChannel server;
    std::atomic<quint64> senderId{0};
    server.setDataHandler([&senderId](quint64 clientId,
                                      const QByteArray& payload) {
        if (payload == QByteArray("ping")) {
            senderId.store(clientId);
        }
    });
    assert(server.start(0));

    TcpClientChannel alice;
    TcpClientChannel bob;
    QByteArray aliceReceived;
    QByteArray bobReceived;
    alice.setDataHandler(
        [&aliceReceived](quint64, const QByteArray& payload) {
            aliceReceived = payload;
        });
    bob.setDataHandler([&bobReceived](quint64, const QByteArray& payload) {
        bobReceived = payload;
    });

    assert(alice.connectTo("127.0.0.1", server.serverPort()));
    assert(bob.connectTo("127.0.0.1", server.serverPort()));
    pumpEvents(50);
    assert(server.clientCount() == 2);

    assert(alice.send(QByteArray("ping")));
    waitUntil([&senderId]() { return senderId.load() != 0; }, 1000);
    assert(senderId.load() != 0);

    assert(server.sendToClient(senderId.load(), QByteArray("unicast")));
    pumpEvents(200);
    assert(aliceReceived == QByteArray("unicast"));
    assert(bobReceived.isEmpty());
    assert(!server.sendToClient(9999999, QByteArray("missing")));

    alice.close();
    bob.close();
    server.close();
}

void testTcpSdkServerSendTo() {
    using namespace sc::sdk;

    TcpServerHandle server;
    TcpServerOptions serverOptions;
    serverOptions.port = 19403;
    std::atomic<std::uint64_t> senderId{0};
    bool unicastResult = false;
    serverOptions.dataHandler =
        [&server, &senderId, &unicastResult](std::uint64_t clientId,
                                             const Bytes& payload) {
            if (bytesText(payload) != "ping") {
                return;
            }
            senderId.store(clientId);
            const sdk::Result result =
                server.sendTo(clientId, SharePanelSdk::makePayload(
                                            std::string("sdk unicast")));
            unicastResult = result.ok();
        };

    const sdk::Result started =
        SharePanelSdk::startTcpServer(serverOptions, &server);
    assert(started.ok());

    TcpClientOptions aliceOptions;
    aliceOptions.port = serverOptions.port;
    TcpClientOptions bobOptions;
    bobOptions.port = serverOptions.port;
    std::string aliceReceived;
    std::string bobReceived;
    aliceOptions.dataHandler =
        [&aliceReceived](std::uint64_t, const Bytes& payload) {
            aliceReceived = bytesText(payload);
        };
    bobOptions.dataHandler =
        [&bobReceived](std::uint64_t, const Bytes& payload) {
            bobReceived = bytesText(payload);
        };

    TcpClientHandle alice;
    TcpClientHandle bob;
    assert(SharePanelSdk::connectTcpClient(aliceOptions, &alice).ok());
    assert(SharePanelSdk::connectTcpClient(bobOptions, &bob).ok());
    pumpEvents(50);
    assert(server.stats().clientCount == 2);

    assert(alice.send(SharePanelSdk::makePayload(std::string("ping"))).ok());
    waitUntil([&senderId]() { return senderId.load() != 0; }, 1000);
    assert(senderId.load() != 0);
    pumpEvents(200);

    assert(unicastResult);
    assert(aliceReceived == "sdk unicast");
    assert(bobReceived.empty());
    assert(!server.sendTo(9999999, SharePanelSdk::makePayload(
                                       std::string("missing"))).ok());

    alice.close();
    bob.close();
    assert(server.close().ok());
}

void testTcpHeartbeatReply() {
    TcpServerChannel server;
    std::atomic<int> businessFrames{0};
    server.setDataHandler(
        [&businessFrames](quint64, const QByteArray&) { ++businessFrames; });
    assert(server.start(19402));
    assert(server.heartbeatReplyEnabled());

    const Bytes payload{'p', 'i', 'n', 'g'};
    TcpClientChannel client;
    TcpHeartbeatOptions options;
    options.enabled = true;
    options.intervalMs = 15000;
    options.timeoutMultiplier = 3;
    options.payload = payload;
    options.replySuffix = Bytes{'!', '!'};
    client.setHeartbeatOptions(options);

    bool replied = false;
    Bytes repliedPayload;
    client.setHeartbeatHandler(
        [&replied, &repliedPayload, payload](TcpHeartbeatStatus status,
                                             const Bytes& value,
                                             std::uint64_t rttUs,
                                             std::uint32_t missed) {
            if (status == TcpHeartbeatStatus::Reply && missed == 0 &&
                value == payload) {
                replied = true;
                repliedPayload = value;
                (void)rttUs;
            }
        });

    assert(client.connectTo("127.0.0.1", server.serverPort()));
    assert(client.sendHeartbeatNow());

    QElapsedTimer timer;
    timer.start();
    while (!replied && timer.elapsed() < 1000) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
    }

    assert(replied);
    assert(repliedPayload == payload);
    const auto state = client.heartbeatState();
    assert(state.enabled);
    assert(state.alive);
    assert(state.lastSentUs != 0);
    assert(state.lastReplyUs >= state.lastSentUs);
    assert(state.missed == 0);

    pumpEvents(50);
    assert(businessFrames.load() == 0);

    client.close();
    server.close();
}

void testHeartbeatReply() {
    LocalServer server;
    assert(server.start(19401));
    assert(server.heartbeatReplyEnabled());

    const Bytes payload{'p', 'i', 'n', 'g'};
    LocalClient client(77, {77});
    LocalClient::HeartbeatOptions options;
    options.enabled = true;
    options.intervalMs = 15000;
    options.timeoutMultiplier = 3;
    options.payload = payload;
    options.replySuffix = Bytes{'!', '!'};
    client.setHeartbeatOptions(options);

    bool replied = false;
    Bytes repliedPayload;
    client.setHeartbeatHandler(
        [&replied, &repliedPayload, payload](
            LocalClient::HeartbeatStatus status,
            const Bytes& value,
            std::uint64_t,
            std::uint32_t missed) {
            if (status == LocalClient::HeartbeatStatus::Reply && missed == 0 &&
                value == payload) {
                replied = true;
                repliedPayload = value;
            }
        });

    assert(client.start());
    assert(client.connectToServer("127.0.0.1", 19401));

    assert(client.sendHeartbeatNow());
    QElapsedTimer timer;
    timer.start();
    while (!replied && timer.elapsed() < 1500) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
    }

    assert(replied);
    assert(repliedPayload == payload);
    assert(client.lastHeartbeatUs() != 0);
    assert(client.lastHeartbeatReplyUs() >= client.lastHeartbeatUs());
    assert(client.missedHeartbeats() == 0);
    assert(client.heartbeatAlive());

    client.disconnect();
    server.stop();
}

} // namespace

void runNetworkProtocolTests() {
    testTcpFrame();
    testLoopbackCloudTransport();
    testTransportSelectorFallback();
    testLocalStackWiring();
    testFactoryAndUnsupported();
    testTcpClientLimitAndReject();
    testTcpSlowClientIsolation();
    testTcpServerSendToClient();
    testTcpSdkServerSendTo();
    testTcpHeartbeatReply();
    testHeartbeatReply();

    std::cout << "Network protocol tests passed" << std::endl;
}

} // namespace sc::tests
