#include "server_sdk_tests.h"

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <iostream>
#include <string>

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QHostAddress>
#include <QTcpSocket>

#include "SharePanel/Net/TcpControlChannel.h"
#include "SharePanel/SDK/SharePanelServerSdk.h"

namespace sc::tests {
namespace {

using namespace sc::sdk;

class TempDirGuard {
public:
    explicit TempDirGuard(const std::string& prefix) {
        const auto stamp = static_cast<std::uint64_t>(
            std::chrono::steady_clock::now().time_since_epoch().count());
        path_ = std::filesystem::temp_directory_path() /
                (prefix + "_" + std::to_string(stamp));
        std::filesystem::create_directories(path_);
    }

    ~TempDirGuard() {
        std::error_code error;
        std::filesystem::remove_all(path_, error);
    }

    std::string databasePath(const std::string& name) const {
        return (path_ / name).string();
    }

private:
    std::filesystem::path path_;
};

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
    assert(std::string(SharePanelServerSdk::version()).size() > 0);

    const auto payload = SharePanelServerSdk::makePayload(std::string("hello"));
    assert(bytesText(payload) == "hello");

    Message message;
    message.header.senderId = 3;
    message.header.targetId = 4;
    message.businessPayload =
        SharePanelServerSdk::makePayloadDataset(std::string("body"));

    const auto wire = SharePanelServerSdk::encodeMessage(message);
    assert(!wire.empty());

    Message decoded;
    std::string error;
    assert(SharePanelServerSdk::decodeMessage(wire, &decoded, &error));
    assert(decoded.header.senderId == 3);

    identity::ClientGuid guid{};
    guid[0] = 0x33;
    guid[31] = 0x44;
    assert(SharePanelServerSdk::clientIdFromGuid(guid) != 0);
}

void testGroupAdminLifecycle() {
    TempDirGuard temp("sharepanel_server_sdk_group");

    GroupServerOptions options;
    options.enabled = true;
    options.databasePath = temp.databasePath("groups.sqlite3");

    GroupAdminHandle admin;
    auto result = SharePanelServerSdk::openGroupDatabase(options, &admin);
    assert(result.ok());
    assert(static_cast<bool>(admin));

    assert(admin.authenticateSuperAdmin("admin", "admin").ok());
    const auto denied = admin.authenticateSuperAdmin("admin", "wrong");
    assert(!denied.ok());
    assert(denied.status == Status::PermissionDenied);

    GroupInfo group;
    result = admin.createGroup("admin", "admin", "team-a", "pw-a", "Team A",
                                0, &group);
    assert(result.ok());
    assert(group.groupId > 0);

    ClientAccountInfo account;
    result = admin.createClientAccount("admin", "admin", "client-a",
                                       "guid-client-a", group.groupId, "pw-a",
                                       "Client A", &account);
    assert(result.ok());
    assert(account.groupId == group.groupId);

    std::vector<ClientAccountInfo> accounts;
    assert(admin.listClientAccounts("admin", "admin", group.groupId,
                                     &accounts)
               .ok());
    assert(accounts.size() == 1);

    std::vector<GroupInfo> groups;
    assert(admin.listGroups(&groups).ok());
    assert(groups.size() == 1);

    const auto stats = admin.stats();
    assert(stats.groups == 1);
    // clients counts the online peers, not the registered client accounts.
    assert(stats.clients == 0);
    assert(stats.adminAuthSuccesses >= 1);
    assert(stats.adminAuthFailures >= 1);

    assert(admin.close().ok());
}

void testTcpServerLifecycle() {
    TcpServerOptions options;
    options.port = 19561;

    std::atomic<std::uint64_t> clientId{0};
    std::string received;
    options.dataHandler = [&](std::uint64_t id, const Bytes& payload) {
        clientId.store(id);
        received = bytesText(payload);
    };

    TcpServerHandle server;
    const auto started = SharePanelServerSdk::startTcpServer(options, &server);
    assert(started.ok());
    assert(static_cast<bool>(server));

    QTcpSocket socket;
    socket.connectToHost(QHostAddress::LocalHost, options.port);
    assert(socket.waitForConnected(2000));

    socket.write(TcpFrame::encode(QByteArray("ping")));
    waitUntil([&]() { return !received.empty(); }, 2000);
    assert(received == "ping");
    assert(clientId.load() != 0);

    assert(server.sendTo(clientId.load(),
                          SharePanelServerSdk::makePayload(std::string("pong")))
               .ok());
    waitUntil([&]() { return socket.bytesAvailable() > 0; }, 2000);
    const QByteArray reply = socket.readAll();
    assert(reply.size() >= 4);
    assert(qByteArrayToBytes(reply.mid(4)) ==
           SharePanelServerSdk::makePayload(std::string("pong")));

    assert(server.stats().clientCount == 1);
    assert(!server.sendTo(9999999, SharePanelServerSdk::makePayload(
                                       std::string("missing")))
                .ok());
    assert(server.close().ok());
}

void testTcpServerRejectsInvalidPort() {
    TcpServerOptions options;
    TcpServerHandle server;
    const auto result = SharePanelServerSdk::startTcpServer(options, &server);
    assert(!result.ok());
    assert(result.status == Status::InvalidArgument);
}

void testUdpServerLifecycle() {
    UdpServerOptions options;
    options.port = 19562;

    ServerHandle server;
    const auto started = SharePanelServerSdk::startUdpServer(options, &server);
    assert(started.ok());
    assert(static_cast<bool>(server));
    assert(server.isRunning());
    assert(server.maxClientCount() == SharePanelServerSdk::kMaxClientCount);
    assert(server.stop().ok());
    assert(!server.isRunning());
}

void testWebSocketServerLifecycle() {
    WebSocketServerOptions options;
    options.url = "ws://127.0.0.1:19563";
    options.topic = "sharepanel/ws";

    WebSocketServerHandle server;
    const auto started =
        SharePanelServerSdk::startWebSocketServer(options, &server);
    assert(started.ok());
    assert(static_cast<bool>(server));
    assert(server.clientCount() == 0);
    assert(server.close().ok());
}

void testGroupDatabaseRequiresValidPath() {
    GroupServerOptions options;
    options.enabled = true;
#ifdef Q_OS_WIN
    options.databasePath = "Z:/definitely/not/writable/groups.sqlite3";
#else
    options.databasePath = "/proc/definitely/not/writable/groups.sqlite3";
#endif

    GroupAdminHandle admin;
    const auto result = SharePanelServerSdk::openGroupDatabase(options, &admin);
    assert(!result.ok());
    assert(result.status == Status::DatabaseError);
}

} // namespace

void runServerSdkTests() {
    testFacadeUtilities();
    testGroupAdminLifecycle();
    testTcpServerLifecycle();
    testTcpServerRejectsInvalidPort();
    testUdpServerLifecycle();
    testWebSocketServerLifecycle();
    testGroupDatabaseRequiresValidPath();

    std::cout << "Server SDK tests passed" << std::endl;
}

} // namespace sc::tests
