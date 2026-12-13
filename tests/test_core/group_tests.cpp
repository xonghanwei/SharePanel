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

    // Authentication is driven by client accounts; a group only provides the
    // group identity and must be created separately. Account names are unique
    // within a group, so the two peers of Team A use distinct accounts.
    assert(directory->createClientAccount("admin", "admin", "adminA",
                                          "guid-alice", adminA.groupId, "pw-a",
                                          "same-name", nullptr, &error));
    assert(directory->createClientAccount("admin", "admin", "adminA2",
                                          "guid-bob", adminA.groupId, "pw-a",
                                          "same-name", nullptr, &error));
    assert(directory->createClientAccount("admin", "admin", "adminB",
                                          "guid-carol", adminB.groupId, "pw-b",
                                          "same-name", nullptr, &error));
    assert(directory->createClientAccount("admin", "admin", "adminA3",
                                          "guid-dave", adminA.groupId, "pw-a",
                                          "same-name", nullptr, &error));

    GroupPeerInfo alice;
    assert(directory->authenticate("adminA", "pw-a", "guid-alice",
                                   "same-name", tcpRoute(11), &alice, &error));
    assert(alice.groupId == adminA.groupId);
    assert(alice.tcpConnectionId == 11);
    assert(alice.alias == "same-name");

    GroupPeerInfo bob;
    assert(directory->authenticate("adminA2", "pw-a", "guid-bob",
                                   "same-name", tcpRoute(12), &bob, &error));
    assert(bob.groupId == adminA.groupId);
    assert(bob.name == "same-name");
    assert(!bob.alias.empty());
    assert(bob.alias != alice.alias);

    GroupPeerInfo carol;
    assert(directory->authenticate("adminB", "pw-b", "guid-carol",
                                   "same-name", tcpRoute(21), &carol, &error));
    assert(carol.groupId == adminB.groupId);
    // Names may repeat across groups.
    assert(carol.alias == "same-name");

    // Re-authentication with the same guid keeps the assigned alias.
    GroupPeerInfo bobAgain;
    assert(directory->authenticate("adminA2", "pw-a", "guid-bob",
                                   "same-name", tcpRoute(12), &bobAgain, &error));
    assert(bobAgain.alias == bob.alias);

    assert(!directory->authenticate("adminA", "wrong", "guid-x", "x",
                                    tcpRoute(99), nullptr, &error));

    // Correct account/password but a guid with no client account: rejected,
    // and no peer is registered for that guid.
    assert(!directory->authenticate("adminA", "pw-a", "guid-unknown",
                                    "same-name", tcpRoute(99), nullptr,
                                    &error));
    GroupPeerInfo unknownPeer;
    assert(!directory->findPeerByGuid("guid-unknown", &unknownPeer, &error));

    // A guid that belongs to a different account is rejected; the peer
    // already registered under that guid must be left untouched.
    assert(!directory->authenticate("adminA", "pw-a", "guid-bob", "same-name",
                                    tcpRoute(99), nullptr, &error));
    GroupPeerInfo existingBob;
    assert(directory->findPeerByGuid("guid-bob", &existingBob, &error));
    assert(existingBob.alias == bob.alias);

    // Valid account/guid pair but a wrong password: rejected, no peer written.
    assert(!directory->authenticate("adminA3", "wrong", "guid-dave",
                                    "same-name", tcpRoute(99), nullptr,
                                    &error));
    GroupPeerInfo rejectedDave;
    assert(!directory->findPeerByGuid("guid-dave", &rejectedDave, &error));

    std::vector<GroupPeerInfo> peers;
    assert(directory->listPeers(adminA.groupId, "guid-alice", &peers, &error));
    assert(peers.size() == 1);
    assert(peers.front().guid == "guid-bob");
    assert(peers.front().name == "same-name");
    assert(peers.front().alias == bob.alias);
    assert(peers.front().alias != alice.alias);

    GroupPeerInfo resolved;
    assert(directory->resolveTarget(adminA.groupId, "guid-bob", &resolved,
                                    &error));
    assert(resolved.tcpConnectionId == 12);
    assert(!directory->resolveTarget(adminA.groupId, "guid-carol", &resolved,
                                     &error));

    assert(directory->unregister("guid-bob", &error));
    assert(!directory->resolveTarget(adminA.groupId, "guid-bob", &resolved,
                                     &error));
    assert(directory->authSuccesses() == 4);
    assert(directory->authFailures() == 4);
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
    assert(directory->createClientAccount("admin", "admin", "admin1",
                                          "guid-removed", admin1.groupId,
                                          "secret", "Removed", nullptr, &error));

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

void testClientAccounts() {
    TempDirGuard temp("sharepanel_client_account_tests");
    std::string error;
    auto directory = GroupDirectory::open(
        temp.databasePath("groups.sqlite3"), &error);
    assert(directory);

    GroupInfo group1;
    GroupInfo group2;
    assert(directory->createGroup("admin", "admin", "client-group-1", "pw-1",
                                  "Client Group 1", 0, &group1, &error));
    assert(directory->createGroup("admin", "admin", "client-group-2", "pw-2",
                                  "Client Group 2", 0, &group2, &error));
    assert(group1.groupId > 1 && group2.groupId != group1.groupId);

    ClientAccountInfo clientA;
    assert(directory->createClientAccount(
        "admin", "admin", "client-a", "guid-client-a", group1.groupId,
        "secret", "客户端甲", &clientA, &error));
    assert(clientA.account == "client-a");
    assert(clientA.guid == "guid-client-a");
    assert(clientA.groupId == group1.groupId);
    assert(clientA.displayName == "客户端甲");
    assert(clientA.enabled);

    ClientAccountInfo clientB;
    assert(directory->createClientAccount(
        "admin", "admin", "client-b", "guid-client-b", group1.groupId,
        "secret", {}, &clientB, &error));
    assert(clientB.displayName == "client-b");

    // Account uniqueness is scoped to a group.
    assert(!directory->createClientAccount(
        "admin", "admin", "client-a", "guid-client-a-dup", group1.groupId,
        "secret", {}, nullptr, &error));
    assert(error.find("already exists") != std::string::npos);
    ClientAccountInfo sameAccountElsewhere;
    assert(directory->createClientAccount(
        "admin", "admin", "client-a", "guid-client-a-elsewhere",
        group2.groupId, "secret", {}, &sameAccountElsewhere, &error));
    assert(sameAccountElsewhere.groupId == group2.groupId);

    // Guid uniqueness is global.
    assert(!directory->createClientAccount(
        "admin", "admin", "client-c", "guid-client-a", group1.groupId,
        "secret", {}, nullptr, &error));
    assert(error.find("guid") != std::string::npos);
    assert(!directory->createClientAccount(
        "admin", "admin", "中文账号", "guid-client-d", group1.groupId,
        "secret", {}, nullptr, &error));

    // Every operation is guarded by super admin credentials.
    assert(!directory->createClientAccount(
        "admin", "wrong", "client-d", "guid-client-d", group1.groupId,
        "secret", {}, nullptr, &error));
    assert(!directory->listClientAccounts(
        "admin", "wrong", group1.groupId, nullptr, &error));
    assert(!directory->deleteClientAccount(
        "admin", "wrong", group1.groupId, "client-b", &error));

    std::vector<ClientAccountInfo> accounts;
    assert(directory->listClientAccounts(
        "admin", "admin", group1.groupId, &accounts, &error));
    assert(accounts.size() == 2);
    assert(accounts[0].account == "client-a");
    assert(accounts[1].account == "client-b");
    for (const auto& account : accounts) {
        assert(account.groupId == group1.groupId);
        assert(!account.guid.empty());
        assert(!account.displayName.empty());
        assert(account.enabled);
        // ClientAccountInfo has no password fields; only identity columns are
        // selected by listClientAccounts.
        assert(account.account != "secret");
        assert(account.guid != "secret");
        assert(account.displayName != "secret");
    }

    assert(directory->deleteClientAccount(
        "admin", "admin", group1.groupId, "client-b", &error));
    accounts.clear();
    assert(directory->listClientAccounts(
        "admin", "admin", group1.groupId, &accounts, &error));
    assert(accounts.size() == 1);
    assert(accounts.front().account == "client-a");
    assert(!directory->deleteClientAccount(
        "admin", "admin", group1.groupId, "client-b", &error));

    // Deleting a group cascades to its client accounts and frees its guids.
    assert(directory->deleteAdministrator(
        "admin", "admin", "client-group-2", &error));
    accounts.clear();
    assert(directory->listClientAccounts(
        "admin", "admin", group2.groupId, &accounts, &error));
    assert(accounts.empty());
    ClientAccountInfo clientElsewhere;
    assert(directory->createClientAccount(
        "admin", "admin", "client-a-reused", "guid-client-a-elsewhere",
        group1.groupId, "secret", {}, &clientElsewhere, &error));

    sdk::GroupServerOptions options;
    options.enabled = true;
    options.databasePath = temp.databasePath("sdk_client_accounts.sqlite3");
    sdk::GroupAdminHandle handle;
    auto result = sdk::SharePanelSdk::openGroupDatabase(options, &handle);
    assert(result.ok());
    GroupInfo sdkGroup;
    result = handle.createGroup("admin", "admin", "sdk-client-group", "pw",
                                "SDK Client Group", 0, &sdkGroup);
    assert(result.ok());
    ClientAccountInfo sdkClient;
    result = handle.createClientAccount("admin", "admin", "sdk-client",
                                        "guid-sdk-client", sdkGroup.groupId,
                                        "secret", "SDK 客户端", &sdkClient);
    assert(result.ok());
    assert(sdkClient.displayName == "SDK 客户端");
    ClientAccountInfo verifiedClient;
    result = handle.authenticateClient("sdk-client", "secret", "guid-sdk-client",
                                       &verifiedClient);
    assert(result.ok());
    assert(verifiedClient.groupId == sdkGroup.groupId);
    assert(verifiedClient.displayName == "SDK 客户端");
    result = handle.authenticateClient("sdk-client", "wrong", "guid-sdk-client");
    assert(!result.ok());
    assert(result.status == sdk::Status::PermissionDenied);
    result = handle.authenticateClient("sdk-client", "secret", "guid-sdk-other");
    assert(!result.ok());
    assert(result.status == sdk::Status::PermissionDenied);
    std::vector<GroupPeerInfo> peersAfterVerify;
    result = handle.listClients("sdk-client-group", &peersAfterVerify);
    assert(result.ok());
    assert(peersAfterVerify.empty());
    result = handle.createClientAccount("admin", "admin", "sdk-client",
                                        "guid-sdk-client-2", sdkGroup.groupId,
                                        "secret");
    assert(!result.ok());
    assert(result.status == sdk::Status::AlreadyExists);
    result = handle.createClientAccount("admin", "wrong", "sdk-other",
                                        "guid-sdk-other", sdkGroup.groupId,
                                        "secret");
    assert(!result.ok());
    assert(result.status == sdk::Status::PermissionDenied);
    result = handle.createClientAccount("admin", "admin", "sdk-other",
                                        "guid-sdk-other", 424242, "secret");
    assert(!result.ok());
    assert(result.status == sdk::Status::GroupNotFound);
    std::vector<ClientAccountInfo> sdkAccounts;
    result = handle.listClientAccounts("admin", "admin", sdkGroup.groupId,
                                       &sdkAccounts);
    assert(result.ok());
    assert(sdkAccounts.size() == 1);
    result = handle.deleteClientAccount("admin", "admin", sdkGroup.groupId,
                                        "sdk-client");
    assert(result.ok());
    result = handle.listClientAccounts("admin", "admin", sdkGroup.groupId,
                                       &sdkAccounts);
    assert(result.ok());
    assert(sdkAccounts.empty());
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

    // Display names are taken from the client account records; the two Team A
    // peers share a name so the server must assign distinct group aliases.
    assert(directory->createClientAccount("admin", "admin", "adminA",
                                          "guid-alice", adminA.groupId, "pw-a",
                                          "same-name", nullptr, &error));
    assert(directory->createClientAccount("admin", "admin", "adminA2",
                                          "guid-bob", adminA.groupId, "pw-a",
                                          "same-name", nullptr, &error));
    assert(directory->createClientAccount("admin", "admin", "adminB",
                                          "guid-carol", adminB.groupId, "pw-b",
                                          "carol", nullptr, &error));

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
    bobConfig.account = "adminA2";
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
    QJsonObject aliceAuthResponse;
    assert(decodeGroupControl(response, &aliceAuthResponse));
    assert(aliceAuthResponse.value(QStringLiteral("ok")).toBool());
    const auto aliceAlias =
        aliceAuthResponse.value(QStringLiteral("alias")).toString().toStdString();
    assert(!aliceAlias.empty());
    assert(alice.handle(response));
    assert(aliceAuthed);
    assert(aliceGroup == adminA.groupId);
    assert(alice.state().alias == aliceAlias);

    response.clear();
    assert(server.handle(bob.buildAuthRequest(), tcpRoute(12), &response));
    QJsonObject bobAuthResponse;
    assert(decodeGroupControl(response, &bobAuthResponse));
    assert(bobAuthResponse.value(QStringLiteral("ok")).toBool());
    const auto bobAlias =
        bobAuthResponse.value(QStringLiteral("alias")).toString().toStdString();
    assert(!bobAlias.empty());
    assert(bobAlias != aliceAlias);
    assert(bob.handle(response));
    assert(bobAuthed);
    assert(bob.state().alias == bobAlias);

    response.clear();
    assert(server.handle(carol.buildAuthRequest(), tcpRoute(21), &response));
    assert(carol.handle(response));
    assert(carolAuthed);
    assert(carol.state().alias == "carol");

    response.clear();
    assert(server.handle(alice.buildPeerListRequest(), tcpRoute(11), &response));
    assert(alice.handle(response));
    assert(listDelivered);
    assert(listed.size() == 1);
    assert(listed.front().guid == "guid-bob");
    assert(listed.front().name == "same-name");
    assert(listed.front().alias == bobAlias);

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

void testGroupWithoutCredentials() {
    TempDirGuard temp("sharepanel_group_no_credentials_tests");
    std::string error;
    auto directory = GroupDirectory::open(temp.databasePath("groups.sqlite3"), &error);
    assert(directory);

    GroupInfo group;
    assert(directory->createGroup("admin", "admin", "", "",
                                  "No Credential Group", 0, &group, &error));
    assert(group.groupId >= 1001);
    assert(!group.account.empty());
    assert(group.account != "admin");
    assert(group.displayName == "No Credential Group");

    ClientAccountInfo client;
    assert(directory->createClientAccount("admin", "admin", "nc-client",
                                          "guid-nc-client", group.groupId,
                                          "pw", "No Credential Client",
                                          &client, &error));

    GroupPeerInfo peer;
    assert(directory->authenticate("nc-client", "pw", "guid-nc-client",
                                   "nc-peer", tcpRoute(21), &peer, &error));
    assert(peer.groupId == group.groupId);

    sdk::GroupServerOptions options;
    options.enabled = true;
    options.databasePath = temp.databasePath("sdk_no_credentials.sqlite3");
    sdk::GroupAdminHandle handle;
    auto result = sdk::SharePanelSdk::openGroupDatabase(options, &handle);
    assert(result.ok());
    GroupInfo sdkGroup;
    result = handle.createGroup("admin", "admin", "", "",
                                "SDK No Credential Group", 0, &sdkGroup);
    assert(result.ok());
    assert(!sdkGroup.account.empty());
    assert(sdkGroup.displayName == "SDK No Credential Group");

    std::vector<GroupInfo> sdkGroups;
    result = handle.listGroups(&sdkGroups);
    assert(result.ok());
    bool found = false;
    for (const auto& info : sdkGroups) {
        if (info.groupId == sdkGroup.groupId) {
            found = true;
            assert(info.displayName == sdkGroup.displayName);
        }
    }
    assert(found);
}

} // namespace

void runGroupTests() {
    testGroupDirectory();
    testSuperAdminManagement();
    testClientAccounts();
    testGroupWithoutCredentials();
    testGroupProtocolRoundTrip();
}

} // namespace sc::tests
