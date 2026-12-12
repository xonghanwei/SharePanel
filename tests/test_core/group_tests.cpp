#include "group_tests.h"

#include <cassert>
#include <chrono>
#include <filesystem>
#include <string>
#include <vector>

#include <QJsonObject>

#include "SharePanel/Group/GroupDirectory.h"
#include "SharePanel/Group/GroupProtocol.h"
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

void testGroupDirectory() {
    TempDirGuard temp("sharepanel_group_directory_tests");
    std::string error;
    auto directory = GroupDirectory::open(
        temp.databasePath("groups.sqlite3"), &error);
    assert(directory);

    GroupInfo adminA;
    assert(directory->createGroup("admin", "admin", "adminA", "pw-a", "Team A",
                                  0, &adminA, &error));
    assert(adminA.groupId > 1);
    assert(adminA.account == "adminA");

    GroupInfo adminB;
    assert(directory->createGroup("admin", "admin", "adminB", "pw-b", "Team B",
                                  0, &adminB, &error));
    assert(adminB.groupId > adminA.groupId);

    GroupInfo explicitGroup;
    assert(directory->createGroup("admin", "admin", "adminC", "pw-c", "Team C",
                                  5000, &explicitGroup, &error));
    assert(explicitGroup.groupId == 5000);
    assert(!directory->createGroup("admin", "wrong", "adminD", "pw-d", "Team D",
                                   5000, nullptr, &error));
    assert(!directory->createGroup("admin", "admin", "adminA", "pw-a", "Team A2",
                                   0, nullptr, &error));

    GroupPeerInfo alice;
    assert(directory->authenticate("adminA", "pw-a", "guid-alice",
                                   "same-name", tcpRoute(11), &alice, &error));
    assert(alice.groupId == adminA.groupId);
    assert(alice.tcpConnectionId == 11);

    GroupPeerInfo bob;
    assert(directory->authenticate("adminA", "pw-a", "guid-bob",
                                   "same-name", tcpRoute(12), &bob, &error));
    assert(bob.groupId == adminA.groupId);

    GroupPeerInfo carol;
    assert(directory->authenticate("adminB", "pw-b", "guid-carol",
                                   "same-name", tcpRoute(21), &carol, &error));
    assert(carol.groupId == adminB.groupId);

    assert(!directory->authenticate("adminA", "wrong", "guid-x", "x",
                                    tcpRoute(99), nullptr, &error));

    std::vector<GroupPeerInfo> peers;
    assert(directory->listPeers(adminA.groupId, "guid-alice", &peers, &error));
    assert(peers.size() == 1);
    assert(peers.front().guid == "guid-bob");
    assert(peers.front().name == "same-name");

    GroupPeerInfo resolved;
    assert(directory->resolveTarget(adminA.groupId, "guid-bob", &resolved,
                                    &error));
    assert(resolved.tcpConnectionId == 12);
    assert(!directory->resolveTarget(adminA.groupId, "guid-carol", &resolved,
                                     &error));

    assert(directory->unregister("guid-bob", &error));
    assert(!directory->resolveTarget(adminA.groupId, "guid-bob", &resolved,
                                     &error));
    assert(directory->authSuccesses() == 3);
    assert(directory->authFailures() == 1);
}

void testSuperAdminManagement() {
    TempDirGuard temp("sharepanel_super_admin_tests");
    std::string error;
    auto directory = GroupDirectory::open(
        temp.databasePath("groups.sqlite3"), &error);
    assert(directory);

    assert(directory->verifySuperAdmin("admin", "admin", &error));
    assert(!directory->verifySuperAdmin("admin", "wrong", &error));
    assert(error == "invalid super admin credentials");

    assert(!directory->createGroup("admin", "wrong", "admin1", "pw", "Team",
                                   0, nullptr, &error));
    assert(!directory->createGroup("admin", "admin", "admin", "pw", "Reserved",
                                   0, nullptr, &error));

    GroupInfo admin1;
    assert(directory->createGroup("admin", "admin", "admin1", "secret",
                                  "Team One", 0, &admin1, &error));
    assert(admin1.groupId >= 1001);
    assert(!directory->createGroup("admin", "admin", "admin1", "other",
                                   "Duplicate", 0, nullptr, &error));

    std::vector<AdministratorInfo> administrators;
    assert(directory->listAdministrators("admin", "admin", &administrators,
                                         &error));
    assert(administrators.size() == 2);
    assert(administrators.front().account == "admin");
    assert(administrators.front().superAdmin);
    assert(administrators.back().account == "admin1");
    assert(!administrators.back().superAdmin);

    assert(!directory->deleteAdministrator("admin", "wrong", "admin1", &error));
    assert(!directory->deleteAdministrator("admin", "admin", "admin", &error));
    assert(directory->deleteAdministrator("admin", "admin", "admin1", &error));

    administrators.clear();
    assert(directory->listAdministrators("admin", "admin", &administrators,
                                         &error));
    assert(administrators.size() == 1);
    assert(administrators.front().account == "admin");

    GroupPeerInfo peer;
    assert(!directory->authenticate("admin1", "secret", "guid-removed",
                                    "Removed", tcpRoute(99), &peer, &error));

    assert(directory->changeSuperAdminPassword("admin", "admin", "new-secret",
                                               &error));
    assert(!directory->verifySuperAdmin("admin", "admin", &error));
    assert(directory->verifySuperAdmin("admin", "new-secret", &error));

    sdk::GroupServerOptions options;
    options.enabled = true;
    options.databasePath = temp.databasePath("sdk_groups.sqlite3");
    sdk::GroupAdminHandle handle;
    auto result = sdk::SharePanelSdk::openGroupDatabase(options, &handle);
    assert(result.ok());
    result = handle.authenticateSuperAdmin("admin", "admin");
    assert(result.ok());

    GroupInfo sdkAdmin;
    result = handle.createGroup("admin", "admin", "sdk-admin", "pw", "SDK Team",
                                0, &sdkAdmin);
    assert(result.ok());
    result = handle.deleteAdministrator("admin", "admin", "sdk-admin");
    assert(result.ok());
    assert(handle.stats().adminAuthSuccesses >= 2);
    assert(handle.stats().adminAuthFailures == 0);
}

void testGroupProtocolRoundTrip() {
    TempDirGuard temp("sharepanel_group_protocol_tests");
    std::string error;
    auto directory = GroupDirectory::open(
        temp.databasePath("groups.sqlite3"), &error);
    assert(directory);

    GroupInfo adminA;
    assert(directory->createGroup("admin", "admin", "adminA", "pw-a", "Team A",
                                  0, &adminA, &error));
    GroupInfo adminB;
    assert(directory->createGroup("admin", "admin", "adminB", "pw-b", "Team B",
                                  0, &adminB, &error));

    std::string deliveredTarget;
    Bytes deliveredPayload;
    GroupServerController server(
        directory,
        [&deliveredTarget, &deliveredPayload](const GroupPeerInfo& target,
                                              const Bytes& payload) {
            deliveredTarget = target.guid;
            deliveredPayload = payload;
            return true;
        });

    bool aliceAuthed = false;
    bool bobAuthed = false;
    bool carolAuthed = false;
    bool listDelivered = false;
    std::vector<GroupPeerInfo> listed;
    bool aliceSendResult = false;
    std::string aliceSendError;
    std::uint32_t aliceGroup = 0;
    GroupClientConfig aliceConfig;
    aliceConfig.guid = "guid-alice";
    aliceConfig.name = "same-name";
    aliceConfig.account = "adminA";
    aliceConfig.password = "pw-a";
    aliceConfig.authHandler = [&aliceAuthed, &aliceGroup](bool ok,
                                                          std::uint32_t groupId,
                                                          const std::string&) {
        aliceAuthed = ok;
        aliceGroup = groupId;
    };
    aliceConfig.peerListHandler =
        [&listDelivered, &listed](const std::vector<GroupPeerInfo>& peers,
                                  const std::string&) {
            listDelivered = true;
            listed = peers;
        };
    aliceConfig.sendResultHandler =
        [&aliceSendResult, &aliceSendError](bool ok, const std::string& error) {
            aliceSendResult = ok;
            aliceSendError = error;
        };
    GroupClientController alice(aliceConfig);

    GroupClientConfig bobConfig;
    bobConfig.guid = "guid-bob";
    bobConfig.name = "same-name";
    bobConfig.account = "adminA";
    bobConfig.password = "pw-a";
    bobConfig.authHandler = [&bobAuthed](bool ok, std::uint32_t,
                                         const std::string&) {
        bobAuthed = ok;
    };
    std::string bobReceivedSender;
    Bytes bobReceivedPayload;
    bobConfig.messageHandler =
        [&bobReceivedSender, &bobReceivedPayload](const std::string& senderGuid,
                                                  const Bytes& payload) {
            bobReceivedSender = senderGuid;
            bobReceivedPayload = payload;
        };
    GroupClientController bob(bobConfig);

    GroupClientConfig carolConfig;
    carolConfig.guid = "guid-carol";
    carolConfig.name = "carol";
    carolConfig.account = "adminB";
    carolConfig.password = "pw-b";
    carolConfig.authHandler = [&carolAuthed](bool ok, std::uint32_t,
                                             const std::string&) {
        carolAuthed = ok;
    };
    GroupClientController carol(carolConfig);

    Bytes response;
    assert(server.handle(alice.buildAuthRequest(), tcpRoute(11), &response));
    assert(alice.handle(response));
    assert(aliceAuthed);
    assert(aliceGroup == adminA.groupId);

    response.clear();
    assert(server.handle(bob.buildAuthRequest(), tcpRoute(12), &response));
    assert(bob.handle(response));
    assert(bobAuthed);

    response.clear();
    assert(server.handle(carol.buildAuthRequest(), tcpRoute(21), &response));
    assert(carol.handle(response));
    assert(carolAuthed);

    response.clear();
    assert(server.handle(alice.buildPeerListRequest(), tcpRoute(11), &response));
    assert(alice.handle(response));
    assert(listDelivered);
    assert(listed.size() == 1);
    assert(listed.front().guid == "guid-bob");
    assert(listed.front().name == "same-name");

    const Bytes applicationPayload{'h', 'i'};
    QJsonObject sendRequest;
    assert(decodeGroupControl(
        alice.buildSendRequest("guid-bob", applicationPayload), &sendRequest));
    assert(sendRequest.value(QStringLiteral("kind")).toString() ==
           QLatin1String("group.send.req"));

    response.clear();
    assert(server.handle(alice.buildSendRequest("guid-bob", applicationPayload),
                         tcpRoute(11), &response));
    assert(deliveredTarget == "guid-bob");
    assert(bob.handle(deliveredPayload));
    assert(bobReceivedSender == "guid-alice");
    assert(bobReceivedPayload == applicationPayload);

    const Bytes fileFrameBytes{'S', 'P', 'F', 'T', 1, 3, 0, 0};
    const Bytes dataRequestWire =
        alice.buildSendDataRequest("guid-bob", fileFrameBytes);
    GroupDataRouting dataRequest;
    Bytes dataRequestBody;
    assert(decodeGroupDataMessage(
        dataRequestWire, &dataRequest, &dataRequestBody));
    assert(dataRequest.kind == kGroupDataSendRequest);
    assert(dataRequest.guid == "guid-alice");
    assert(dataRequest.targetGuid == "guid-bob");
    assert(dataRequestBody == fileFrameBytes);

    bobReceivedSender.clear();
    bobReceivedPayload.clear();
    response.clear();
    assert(server.handle(dataRequestWire, tcpRoute(11), &response));
    assert(deliveredTarget == "guid-bob");
    assert(bob.handle(deliveredPayload));
    assert(bobReceivedSender == "guid-alice");
    assert(bobReceivedPayload == fileFrameBytes);
    assert(alice.handle(response));
    assert(aliceSendResult);
    assert(aliceSendError.empty());

    deliveredTarget.clear();
    response.clear();
    assert(server.handle(
        alice.buildSendRequest("guid-carol", applicationPayload),
        tcpRoute(11), &response));
    assert(deliveredTarget.empty());
    QJsonObject crossGroupResponse;
    assert(decodeGroupControl(response, &crossGroupResponse));
    assert(!crossGroupResponse.value(QStringLiteral("ok")).toBool());
}

} // namespace

void runGroupTests() {
    testGroupDirectory();
    testSuperAdminManagement();
    testGroupProtocolRoundTrip();
}

} // namespace sc::tests
