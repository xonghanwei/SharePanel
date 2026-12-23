#include "group_shared_state_tests.h"

#include <atomic>
#include <cassert>
#include <chrono>
#include <filesystem>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QHostAddress>
#include <QJsonObject>
#include <QString>
#include <QTcpServer>

#include "SharePanel/Group/GroupDirectory.h"
#include "SharePanel/Group/GroupProtocol.h"
#include "SharePanel/Group/GroupSharedState.h"
#include "SharePanel/SDK/SharePanelSdk.h"

namespace sc::tests {
namespace {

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

GroupRoute tcpRoute(std::uint64_t connectionId) {
    GroupRoute route;
    route.transport = GroupTransport::Tcp;
    route.tcpConnectionId = connectionId;
    return route;
}

GroupRoute udpRoute(std::uint32_t clientId) {
    GroupRoute route;
    route.transport = GroupTransport::Udp;
    route.udpClientId = clientId;
    route.host = "127.0.0.1";
    route.port = 19020;
    return route;
}

GroupSessionRecord makeSession(const std::string& guid,
                               std::uint32_t groupId,
                               const GroupRoute& route,
                               const std::string& name) {
    GroupSessionRecord session;
    session.guid = guid;
    session.groupId = groupId;
    session.account = guid + "-account";
    session.displayName = name;
    session.alias = name;
    session.transport = route.transport;
    session.route = route;
    return session;
}

void testSharedStateBasics() {
    GroupSharedState state;

    GroupSessionRecord alice = makeSession("guid-alice", 1001, tcpRoute(11), "Alice");
    GroupSessionRecord bob = makeSession("guid-bob", 1001, tcpRoute(12), "Bob");
    GroupSessionRecord carol = makeSession("guid-carol", 1002, tcpRoute(13), "Carol");

    assert(state.upsertSession(alice, nullptr));
    assert(state.upsertSession(bob, nullptr));
    assert(state.upsertSession(carol, nullptr));
    assert(state.sessionCount() == 3);
    assert(state.groupMemberCount(1001) == 2);
    assert(state.groupMemberCount(1002) == 1);
    assert(state.groupMemberCount(9999) == 0);

    GroupSessionRecord found;
    assert(state.findByGuid("guid-alice", &found));
    assert(found.groupId == 1001);
    assert(found.displayName == "Alice");
    assert(found.generation > 0);
    assert(!state.findByGuid("guid-missing", &found));

    // The group index lists the members and can hide the requester.
    const std::vector<GroupSessionRecord> members =
        state.listGroupMembers(1001, "guid-alice");
    assert(members.size() == 1);
    assert(members.front().guid == "guid-bob");

    const std::vector<GroupPeerInfo> peers = state.listGroupPeers(1001, {});
    assert(peers.size() == 2);
    for (const GroupPeerInfo& peer : peers) {
        assert(peer.online);
        assert(peer.groupId == 1001);
        assert(!peer.alias.empty());
    }

    // The connection index resolves the owner of a transport connection.
    GroupSessionRecord byConnection;
    assert(state.findByConnection(GroupTransport::Tcp, 12, &byConnection));
    assert(byConnection.guid == "guid-bob");
    assert(!state.findByConnection(GroupTransport::Tcp, 99, &byConnection));

    // Removing a session drops it from the group index as well.
    GroupSessionRecord removed;
    assert(state.removeSession("guid-bob", &removed));
    assert(removed.guid == "guid-bob");
    assert(state.sessionCount() == 2);
    assert(state.groupMemberCount(1001) == 1);
    assert(!state.removeSession("guid-bob", nullptr));
    assert(!state.findByConnection(GroupTransport::Tcp, 12, nullptr));

    // A guid without a session is rejected.
    assert(!state.upsertSession(GroupSessionRecord{}, nullptr));
}

void testSharedStateSessionReplacement() {
    GroupSharedState state;

    GroupSessionRecord first = makeSession("guid-alice", 1001, tcpRoute(11), "Alice");
    assert(state.upsertSession(first, nullptr));

    GroupSessionRecord replaced;
    GroupSessionRecord second = makeSession("guid-alice", 1001, tcpRoute(12), "Alice");
    assert(state.upsertSession(second, &replaced));
    assert(replaced.guid == "guid-alice");
    assert(replaced.route.tcpConnectionId == 11);

    // The latest session wins and the generation counter advances.
    GroupSessionRecord current;
    assert(state.findByGuid("guid-alice", &current));
    assert(current.route.tcpConnectionId == 12);
    assert(current.generation > replaced.generation);
    assert(state.sessionCount() == 1);
    assert(state.groupMemberCount(1001) == 1);

    // The stale connection no longer resolves to the guid.
    GroupSessionRecord byConnection;
    assert(!state.findByConnection(GroupTransport::Tcp, 11, &byConnection));
    assert(state.findByConnection(GroupTransport::Tcp, 12, &byConnection));

    // Moving a guid to another group keeps exactly one membership.
    GroupSessionRecord moved = makeSession("guid-alice", 2002, tcpRoute(13), "Alice");
    assert(state.upsertSession(moved, &replaced));
    assert(state.groupMemberCount(1001) == 0);
    assert(state.groupMemberCount(2002) == 1);
    assert(state.sessionCount() == 1);
}

void testSharedStateDisconnect() {
    GroupSharedState state;

    assert(state.upsertSession(
        makeSession("guid-alice", 1001, tcpRoute(11), "Alice"), nullptr));
    assert(state.upsertSession(
        makeSession("guid-bob", 1001, udpRoute(21), "Bob"), nullptr));

    // A disconnect of an unrelated connection changes nothing.
    GroupSessionRecord removed;
    assert(!state.removeSessionByConnection(GroupTransport::Tcp, 77, &removed));
    assert(state.sessionCount() == 2);

    assert(state.removeSessionByConnection(GroupTransport::Tcp, 11, &removed));
    assert(removed.guid == "guid-alice");
    assert(state.sessionCount() == 1);
    assert(state.groupMemberCount(1001) == 1);

    assert(state.removeSessionByConnection(GroupTransport::Udp, 21, &removed));
    assert(removed.guid == "guid-bob");
    assert(state.sessionCount() == 0);
    assert(state.groupMemberCount(1001) == 0);

    // Transports without a connection handle cannot be addressed.
    assert(!state.removeSessionByConnection(GroupTransport::Mqtt, 0, &removed));
}

void testSharedStatePermissionsAndGroups() {
    GroupSharedState state;

    assert(state.permissionVersion(1001) == 0);
    state.bumpPermissionVersion(1001);
    state.bumpPermissionVersion(1001);
    assert(state.permissionVersion(1001) == 2);
    assert(state.permissionVersion(1002) == 0);

    assert(state.upsertSession(
        makeSession("guid-alice", 1001, tcpRoute(11), "Alice"), nullptr));
    assert(state.upsertSession(
        makeSession("guid-bob", 1001, tcpRoute(12), "Bob"), nullptr));
    assert(state.upsertSession(
        makeSession("guid-carol", 1002, tcpRoute(13), "Carol"), nullptr));

    const std::vector<std::uint32_t> ids = state.groupIds();
    assert(ids.size() == 2);

    assert(state.removeGroupSessions(1001) == 2);
    assert(state.groupMemberCount(1001) == 0);
    assert(state.groupMemberCount(1002) == 1);
    assert(state.sessionCount() == 1);

    state.reset();
    assert(state.sessionCount() == 0);
    assert(state.groupIds().empty());
}

void testSharedStateConcurrency() {
    GroupSharedState state;
    std::atomic<int> failures{0};

    std::vector<std::thread> workers;
    for (int worker = 0; worker < 4; ++worker) {
        workers.emplace_back([&state, &failures, worker]() {
            for (int iteration = 0; iteration < 50; ++iteration) {
                const std::string guid =
                    "guid-" + std::to_string(worker) + "-" +
                    std::to_string(iteration % 5);
                // 每个 worker 使用独立的连接 ID，避免并发线程通过
                // removeSessionByConnection 误删其他线程的会话。
                const std::uint64_t connectionId =
                    static_cast<std::uint64_t>(worker) * 1000 + iteration + 1;
                GroupSessionRecord session =
                    makeSession(guid, 1001, tcpRoute(connectionId), "worker");
                if (!state.upsertSession(session, nullptr)) {
                    failures.fetch_add(1);
                }
                GroupSessionRecord found;
                if (!state.findByGuid(guid, &found)) {
                    failures.fetch_add(1);
                }
                state.listGroupMembers(1001, guid);
                state.groupMemberCount(1001);
                state.removeSessionByConnection(
                    GroupTransport::Tcp, connectionId, nullptr);
            }
        });
    }
    for (auto& worker : workers) {
        worker.join();
    }
    assert(failures.load() == 0);
}

// The group server controller keeps the shared state authoritative for the
// online members and releases the session when the transport closes.
void testGroupServerSharedStateRouting() {    TempDirGuard temp("sharepanel_group_shared_state_tests");
    std::string error;
    auto directory = GroupDirectory::open(
        temp.databasePath("groups.sqlite3"), &error);
    assert(directory);

    GroupInfo group;
    assert(directory->createGroup("admin", "admin", "shared-a", "pw-a",
                                  "Shared A", 0, &group, &error));
    assert(directory->createClientAccount("admin", "admin", "shared-a",
                                          "guid-alice", group.groupId, "pw-a",
                                          "Alice", nullptr, &error));

    auto sharedState = std::make_shared<GroupSharedState>();

    std::vector<GroupPeerInfo> delivered;
    GroupServerController server(
        directory,
        [&delivered](const GroupPeerInfo& target, const Bytes& payload) {
            delivered.push_back(target);
            return true;
        },
        sharedState);

    GroupClientConfig aliceConfig;
    aliceConfig.guid = "guid-alice";
    aliceConfig.name = "Alice";
    aliceConfig.account = "shared-a";
    aliceConfig.password = "pw-a";
    GroupClientController alice(aliceConfig);

    Bytes response;
    assert(server.handle(alice.buildAuthRequest(), tcpRoute(11), &response));
    QJsonObject authResponse;
    assert(decodeGroupControl(response, &authResponse));
    assert(authResponse.value(QStringLiteral("ok")).toBool());

    // The authentication registered the session in the shared state.
    GroupSessionRecord session;
    assert(sharedState->findByGuid("guid-alice", &session));
    assert(session.groupId == group.groupId);
    assert(session.route.tcpConnectionId == 11);
    assert(session.displayName == "Alice");
    assert(sharedState->groupMemberCount(group.groupId) == 1);

    // The peer list is answered from the shared state.
    std::vector<GroupPeerInfo> listed;
    bool listedOk = false;
    aliceConfig.peerListHandler =
        [&listed, &listedOk](const std::vector<GroupPeerInfo>& peers,
                             const std::string&) {
            listed = peers;
            listedOk = true;
        };
    GroupClientController lister(aliceConfig);
    response.clear();
    assert(server.handle(lister.buildPeerListRequest(), tcpRoute(11), &response));
    assert(lister.handle(response));
    assert(listedOk);
    assert(listed.empty());

    // The database projection knows the peer as well.
    std::vector<GroupPeerInfo> peers;
    assert(directory->listPeers(group.groupId, {}, &peers, &error));
    assert(peers.size() == 1);
    assert(peers.front().guid == "guid-alice");

    // A disconnect releases the session and the online projection.
    server.handleDisconnect(GroupTransport::Tcp, 11);
    assert(!sharedState->findByGuid("guid-alice", nullptr));
    assert(sharedState->groupMemberCount(group.groupId) == 0);
    peers.clear();
    assert(directory->listPeers(group.groupId, {}, &peers, &error));
    assert(peers.empty());

    // A request of a client that left the group is rejected.
    response.clear();
    assert(server.handle(lister.buildPeerListRequest(), tcpRoute(11), &response));
    QJsonObject listResponse;
    assert(decodeGroupControl(response, &listResponse));
    assert(!listResponse.value(QStringLiteral("ok")).toBool());
}

// Reserves a free TCP port so repeated runs cannot collide with a socket
// that is still winding down.
quint16 reserveFreePort() {
    QTcpServer probe;
    if (!probe.listen(QHostAddress::LocalHost, 0)) {
        return 0;
    }
    const quint16 port = probe.serverPort();
    probe.close();
    return port;
}

void waitFor(const std::function<bool()>& condition, int timeoutMs) {
    QElapsedTimer timer;
    timer.start();
    while (!condition() && timer.elapsed() < timeoutMs) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
    }
}

// The TCP listener notifies the group runtime when a client leaves, so the
// session disappears from the shared state and from the online projection.
void testTcpGroupSessionCleanup() {
    using namespace sc::sdk;

    TempDirGuard temp("sharepanel_group_tcp_session_tests");
    std::string error;
    auto directory = GroupDirectory::open(
        temp.databasePath("groups.sqlite3"), &error);
    assert(directory);

    GroupInfo group;
    assert(directory->createGroup("admin", "admin", "tcp-a", "pw-a",
                                  "TCP A", 0, &group, &error));
    assert(directory->createClientAccount("admin", "admin", "tcp-a",
                                          "guid-tcp-alice", group.groupId,
                                          "pw-a", "Alice", nullptr, &error));

    auto sharedState = std::make_shared<GroupSharedState>();
    sharedState->reset();

    TcpServerOptions serverOptions;
    serverOptions.port = reserveFreePort();
    assert(serverOptions.port != 0);
    serverOptions.groupServer.enabled = true;
    serverOptions.groupServer.databasePath = temp.databasePath("groups.sqlite3");
    serverOptions.groupServer.autoAssignGroupId = true;
    serverOptions.groupServer.sharedState = sharedState;

    TcpServerHandle server;
    const sdk::Result started =
        SharePanelSdk::startTcpServer(serverOptions, &server);
    assert(started.ok());

    std::atomic<bool> authenticated{false};
    TcpClientOptions clientOptions;
    clientOptions.host = "127.0.0.1";
    clientOptions.port = serverOptions.port;
    clientOptions.groupClient.guid = "guid-tcp-alice";
    clientOptions.groupClient.name = "Alice";
    clientOptions.groupClient.account = "tcp-a";
    clientOptions.groupClient.password = "pw-a";
    clientOptions.groupClient.authHandler =
        [&authenticated](bool ok, std::uint32_t, const std::string&) {
            authenticated.store(ok);
        };

    TcpClientHandle client;
    assert(SharePanelSdk::connectTcpClient(clientOptions, &client).ok());

    // Wait until the authentication reached the server.
    waitFor([&authenticated]() { return authenticated.load(); }, 10000);
    assert(authenticated.load());

    GroupSessionRecord session;
    assert(sharedState->findByGuid("guid-tcp-alice", &session));
    assert(session.groupId == group.groupId);
    assert(session.transport == GroupTransport::Tcp);
    assert(sharedState->groupMemberCount(group.groupId) == 1);

    std::vector<GroupPeerInfo> peers;
    assert(directory->listPeers(group.groupId, {}, &peers, &error));
    assert(peers.size() == 1);

    // Closing the client releases the session.
    client.close();
    waitFor([&sharedState]() {
        return !sharedState->findByGuid("guid-tcp-alice", nullptr);
    }, 10000);
    assert(!sharedState->findByGuid("guid-tcp-alice", nullptr));
    assert(sharedState->groupMemberCount(group.groupId) == 0);

    peers.clear();
    assert(directory->listPeers(group.groupId, {}, &peers, &error));
    assert(peers.empty());

    assert(server.close().ok());
}

// A new session of the same guid supersedes the old one. The old connection
// is notified and stops being the active session.
void testGroupSessionReplacementNotification() {
    TempDirGuard temp("sharepanel_group_session_replaced_tests");
    std::string error;
    auto directory = GroupDirectory::open(
        temp.databasePath("groups.sqlite3"), &error);
    assert(directory);

    GroupInfo group;
    assert(directory->createGroup("admin", "admin", "replaced-a", "pw-a",
                                  "Replaced A", 0, &group, &error));
    assert(directory->createClientAccount("admin", "admin", "replaced-a",
                                          "guid-replaced", group.groupId, "pw-a",
                                          "Replaced", nullptr, &error));

    auto sharedState = std::make_shared<GroupSharedState>();

    std::vector<std::pair<GroupPeerInfo, Bytes>> delivered;
    GroupServerController server(
        directory,
        [&delivered](const GroupPeerInfo& target, const Bytes& payload) {
            delivered.emplace_back(target, payload);
            return true;
        },
        sharedState);

    GroupClientConfig clientConfig;
    clientConfig.guid = "guid-replaced";
    clientConfig.name = "Replaced";
    clientConfig.account = "replaced-a";
    clientConfig.password = "pw-a";
    GroupClientController client(clientConfig);

    Bytes response;
    assert(server.handle(client.buildAuthRequest(), tcpRoute(21), &response));
    assert(client.handle(response));
    assert(client.state().authenticated);
    assert(delivered.empty());

    // The same guid authenticates on a second connection.
    response.clear();
    assert(server.handle(client.buildAuthRequest(), tcpRoute(22), &response));
    assert(client.handle(response));
    assert(client.state().authenticated);

    // The previous connection received the replacement notice.
    assert(delivered.size() == 1);
    assert(delivered.front().first.guid == "guid-replaced");
    assert(delivered.front().first.tcpConnectionId == 21);

    QJsonObject notice;
    assert(decodeGroupControl(delivered.front().second, &notice));
    assert(notice.value(QStringLiteral("kind")).toString() ==
           QLatin1String(kGroupSessionReplaced));
    assert(notice.value(QStringLiteral("guid")).toString().toStdString() ==
           "guid-replaced");

    // The client that receives the notice is no longer authenticated.
    assert(client.handle(delivered.front().second));
    assert(!client.state().authenticated);

    // The shared state keeps the newest connection.
    GroupSessionRecord session;
    assert(sharedState->findByGuid("guid-replaced", &session));
    assert(session.route.tcpConnectionId == 22);
    assert(sharedState->groupMemberCount(group.groupId) == 1);
}

} // namespace

void runGroupSharedStateTests() {
    testSharedStateBasics();
    testSharedStateSessionReplacement();
    testSharedStateDisconnect();
    testSharedStatePermissionsAndGroups();
    testSharedStateConcurrency();
    testGroupServerSharedStateRouting();
    testTcpGroupSessionCleanup();
    testGroupSessionReplacementNotification();
}

} // namespace sc::tests
