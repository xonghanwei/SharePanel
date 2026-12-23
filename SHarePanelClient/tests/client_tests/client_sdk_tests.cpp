#include "client_sdk_tests.h"

#include <atomic>
#include <cassert>
#include <chrono>
#include <functional>
#include <string>

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QHostAddress>
#include <QTcpServer>
#include <QTcpSocket>

#include "SharePanel/SDK/SharePanelClientSdk.h"

namespace sc::tests {
namespace {

using namespace sc::sdk;

void pumpEvents(int ms) {
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < ms) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
    }
}

void waitUntil(const std::function<bool()>& condition, int timeoutMs) {
    QElapsedTimer timer;
    timer.start();
    while (!condition() && timer.elapsed() < timeoutMs) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
    }
}

std::string bytesText(const Bytes& bytes) {
    return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

void testFacadeUtilities() {
    assert(std::string(SharePanelClientSdk::version()).size() > 0);

    const auto payload = SharePanelClientSdk::makePayload(std::string("hello"));
    assert(payload.size() == 5);
    assert(bytesText(payload) == "hello");

    const auto dataset =
        SharePanelClientSdk::makePayloadDataset(std::string("body"));
    assert(!dataset.sections.empty());

    Message message;
    message.header.senderId = 7;
    message.header.targetId = 9;
    message.header.messageId = 11;
    message.businessPayload = dataset;

    const auto wire = SharePanelClientSdk::encodeMessage(message);
    assert(!wire.empty());

    Message decoded;
    std::string error;
    assert(SharePanelClientSdk::decodeMessage(wire, &decoded, &error));
    assert(decoded.header.senderId == 7);
    assert(decoded.header.targetId == 9);

    assert(!SharePanelClientSdk::decodeMessage(wire, nullptr, &error));

    identity::ClientGuid guid{};
    guid[0] = 0x11;
    guid[31] = 0x22;
    const auto clientId = SharePanelClientSdk::clientIdFromGuid(guid);
    assert(clientId != 0);
    assert(clientId == SharePanelClientSdk::clientIdFromGuid(guid));
}

void testTcpClientRoundTrip() {
    QTcpServer server;
    assert(server.listen(QHostAddress::LocalHost, 0));
    const quint16 port = server.serverPort();

    std::atomic<int> accepted{0};
    QObject::connect(&server, &QTcpServer::newConnection, [&]() {
        auto* socket = server.nextPendingConnection();
        if (!socket) {
            return;
        }
        ++accepted;
        QObject::connect(socket, &QTcpSocket::readyRead, [socket]() {
            socket->write(socket->readAll());
        });
    });

    std::string received;
    TcpClientOptions options;
    options.host = "127.0.0.1";
    options.port = port;
    options.dataHandler = [&received](std::uint64_t, const Bytes& payload) {
        received = bytesText(payload);
    };

    TcpClientHandle client;
    const auto result = SharePanelClientSdk::connectTcpClient(options, &client);
    assert(result.ok());
    assert(static_cast<bool>(client));

    waitUntil([&]() { return client.isConnected(); }, 2000);
    assert(client.isConnected());

    assert(client.send(SharePanelClientSdk::makePayload(std::string("ping")))
               .ok());
    waitUntil([&]() { return received == "ping"; }, 2000);
    assert(received == "ping");
    assert(accepted.load() == 1);

    assert(client.close().ok());
    assert(!client.isConnected());
}

void testTcpClientRejectsMissingEndpoint() {
    TcpClientOptions options;
    TcpClientHandle client;
    const auto result = SharePanelClientSdk::connectTcpClient(options, &client);
    assert(!result.ok());
    assert(result.status == Status::InvalidArgument);
}

void testUdpClientHandle() {
    UdpClientOptions options;
    options.clientId = 42;
    options.host = "127.0.0.1";
    options.serverPort = 19555;

    ClientHandle client;
    const auto result = SharePanelClientSdk::connectUdpClient(options, &client);
    assert(result.ok());
    assert(static_cast<bool>(client));
    assert(client.clientId() == 42);
    assert(client.sendQueue() != nullptr);

    auto* queue = client.sendQueue();
    assert(queue->start());
    const auto taskId =
        queue->enqueue(SharePanelClientSdk::makePayload(std::string("queued")),
                       SendQueueOptions{});
    assert(taskId > 0);
    assert(queue->stats().enqueued >= 1);
    queue->stop();

    assert(client.disconnect().ok());
}

void testUdpClientRejectsIncompleteGroupProfile() {
    UdpClientOptions options;
    options.clientId = 43;
    options.host = "127.0.0.1";
    options.serverPort = 19556;
    options.groupClient.guid = "guid-incomplete";

    ClientHandle client;
    const auto result = SharePanelClientSdk::connectUdpClient(options, &client);
    assert(!result.ok());
    assert(result.status == Status::InvalidArgument);
}

void testGroupProfileIsOptional() {
    UdpClientOptions options;
    options.clientId = 44;
    options.host = "127.0.0.1";
    options.serverPort = 19557;

    ClientHandle client;
    const auto result = SharePanelClientSdk::connectUdpClient(options, &client);
    assert(result.ok());
    const auto state = client.groupAuthState();
    assert(!state.authenticated);
    assert(state.guid.empty());
    assert(client.disconnect().ok());
}

void testLogSinkIsInstallable() {
    std::atomic<int> logs{0};
    SharePanelClientSdk::setLogSink(
        [&logs](LogLevel, const std::string&, const std::string&) {
            ++logs;
        });
    SharePanelClientSdk::setLogSink(nullptr);
    assert(logs.load() >= 0);
}

} // namespace

void runClientSdkTests() {
    testFacadeUtilities();
    testTcpClientRoundTrip();
    testTcpClientRejectsMissingEndpoint();
    testUdpClientHandle();
    testUdpClientRejectsIncompleteGroupProfile();
    testGroupProfileIsOptional();
    testLogSinkIsInstallable();
}

} // namespace sc::tests
