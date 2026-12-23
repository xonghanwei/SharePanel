#include "group_tests.h"

#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include <QJsonObject>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QVariant>
#include <QString>

#include "SharePanel/Group/GroupDirectory.h"
#include "SharePanel/Group/GroupProtocol.h"
#include "SharePanel/SDK/SharePanelServerSdk.h"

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
    auto result = sdk::SharePanelServerSdk::openGroupDatabase(options, &handle);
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
    auto result = sdk::SharePanelServerSdk::openGroupDatabase(options, &handle);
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

void testProgramTypesAndAccountRoles() {
    TempDirGuard temp("sharepanel_program_type_tests");
    std::string error;
    auto directory = GroupDirectory::open(
        temp.databasePath("groups.sqlite3"), &error);
    assert(directory);

    // Program types: auto id, explicit id, validation and round-trip.
    ProgramTypeInfo androidType;
    assert(directory->createProgramType("admin", "admin", "Android",
                                        R"({"平台":"Android"})", 0,
                                        &androidType, &error));
    assert(androidType.id == 2001);
    assert(androidType.name == "Android");
    assert(androidType.attributes == R"({"平台":"Android"})");

    ProgramTypeInfo desktopType;
    assert(directory->createProgramType("admin", "admin", "Desktop",
                                        R"({"平台":"Windows"})",
                                        androidType.id + 10, &desktopType,
                                        &error));
    assert(desktopType.id == 2011);
    assert(!directory->createProgramType("admin", "admin", "BadId", {}, 50,
                                         nullptr, &error));
    assert(error.find("4-digit") != std::string::npos);
    assert(!directory->createProgramType("admin", "admin", "BadId2", {},
                                         10000, nullptr, &error));
    assert(error.find("4-digit") != std::string::npos);
    assert(!directory->createProgramType("admin", "wrong", "Bad", {}, 0,
                                         nullptr, &error));
    assert(!directory->createProgramType("admin", "admin", "", {}, 0,
                                         nullptr, &error));
    assert(!directory->createProgramType("admin", "admin", "Dup", {},
                                         androidType.id, nullptr, &error));

    std::vector<ProgramTypeInfo> types;
    assert(directory->listProgramTypes("admin", "admin", &types, &error));
    assert(types.size() == 2);
    assert(types[0].id == androidType.id);
    assert(types[1].id == desktopType.id);

    GroupInfo group;
    assert(directory->createGroup("admin", "admin", "role-group", "pw",
                                  "Role Group", 0, &group, &error,
                                  androidType.id));
    assert(group.programTypeId == androidType.id);

    // Client accounts carry program type and primary/secondary role.
    ClientAccountInfo primary;
    assert(directory->createClientAccount(
        "admin", "admin", "primary-1", "guid-primary-1", group.groupId,
        "secret", "Primary", &primary, &error, androidType.id, true));
    assert(primary.programTypeId == androidType.id);
    assert(primary.primary);

    // A group allows only one primary account; secondary accounts are fine.
    assert(!directory->createClientAccount(
        "admin", "admin", "primary-2", "guid-primary-2", group.groupId,
        "secret", "Primary 2", nullptr, &error, androidType.id, true));
    assert(error.find("already has a primary") != std::string::npos);

    ClientAccountInfo secondary;
    assert(directory->createClientAccount(
        "admin", "admin", "secondary-1", "guid-secondary-1", group.groupId,
        "secret", "Secondary", &secondary, &error, androidType.id, false));
    assert(secondary.programTypeId == androidType.id);
    assert(!secondary.primary);

    // Unknown program types are rejected.
    assert(!directory->createClientAccount(
        "admin", "admin", "bad-type", "guid-bad-type", group.groupId,
        "secret", "Bad", nullptr, &error, 424242, false));
    assert(error.find("does not match group program type") != std::string::npos);

    std::vector<ClientAccountInfo> accounts;
    assert(directory->listClientAccounts("admin", "admin", group.groupId,
                                         &accounts, &error));
    assert(accounts.size() == 2);
    assert(accounts[0].account == "primary-1" && accounts[0].primary &&
           accounts[0].programTypeId == androidType.id);
    assert(accounts[1].account == "secondary-1" && !accounts[1].primary &&
           accounts[1].programTypeId == androidType.id);

    // Program types in use cannot be deleted.
    assert(!directory->deleteProgramType("admin", "admin", androidType.id,
                                         &error));
    assert(error.find("in use") != std::string::npos);

    // SDK handle path.
    sdk::GroupServerOptions options;
    options.enabled = true;
    options.databasePath = temp.databasePath("sdk_program_types.sqlite3");
    sdk::GroupAdminHandle handle;
    auto result = sdk::SharePanelServerSdk::openGroupDatabase(options, &handle);
    assert(result.ok());
    ProgramTypeInfo sdkType;
    result = handle.createProgramType("admin", "admin", "Node",
                                      R"({"平台":"Linux"})", 0, &sdkType);
    assert(result.ok());
    assert(sdkType.id >= 1);
    GroupInfo sdkGroup;
    result = handle.createGroup("admin", "admin", "sdk-role-group", "pw",
                                "SDK Role Group", 0, &sdkGroup, sdkType.id);
    assert(result.ok());
    assert(sdkGroup.programTypeId == sdkType.id);
    std::vector<ProgramTypeInfo> sdkTypes;
    result = handle.listProgramTypes("admin", "admin", &sdkTypes);
    assert(result.ok());
    assert(sdkTypes.size() == 1);
    ClientAccountInfo sdkPrimary;
    result = handle.createClientAccount("admin", "admin", "sdk-primary",
                                        "guid-sdk-primary", sdkGroup.groupId,
                                        "secret", "SDK Primary", &sdkPrimary,
                                        sdkType.id, true);
    assert(result.ok());
    assert(sdkPrimary.primary);
    assert(sdkPrimary.programTypeId == sdkType.id);
    result = handle.createClientAccount("admin", "admin", "sdk-primary-2",
                                        "guid-sdk-primary-2", sdkGroup.groupId,
                                        "secret", "SDK Primary 2", nullptr,
                                        sdkType.id, true);
    assert(!result.ok());
    assert(result.status == sdk::Status::InvalidArgument);
    result = handle.deleteProgramType("admin", "admin", sdkType.id);
    assert(!result.ok());
    result = handle.deleteClientAccount("admin", "admin", sdkGroup.groupId,
                                        "sdk-primary");
    assert(result.ok());
    result = handle.deleteProgramType("admin", "admin", sdkType.id);
    assert(!result.ok());
    result = handle.deleteAdministrator("admin", "admin", "sdk-role-group");
    assert(result.ok());
    result = handle.deleteProgramType("admin", "admin", sdkType.id);
    assert(result.ok());
    sdkTypes.clear();
    result = handle.listProgramTypes("admin", "admin", &sdkTypes);
    assert(result.ok());
    assert(sdkTypes.empty());
}

void testGroupProgramTypeConsistency() {
    TempDirGuard temp("sharepanel_group_program_type_tests");
    std::string error;
    auto directory = GroupDirectory::open(
        temp.databasePath("groups.sqlite3"), &error);
    assert(directory);

    ProgramTypeInfo androidType;
    assert(directory->createProgramType("admin", "admin", "Android",
                                        R"({"平台":"Android"})", 0,
                                        &androidType, &error));
    assert(androidType.id == 2001);
    ProgramTypeInfo desktopType;
    assert(directory->createProgramType("admin", "admin", "Desktop",
                                        R"({"平台":"Windows"})", 0,
                                        &desktopType, &error));
    assert(desktopType.id == 2002);

    // Legacy untyped groups keep untyped accounts and reject typed accounts
    // until a group program type is assigned.
    GroupInfo legacyGroup;
    assert(directory->createGroup("admin", "admin", "legacy-group", "pw-legacy",
                                  "Legacy Group", 0, &legacyGroup, &error));
    assert(legacyGroup.programTypeId == 0);
    ClientAccountInfo legacyAccount;
    assert(directory->createClientAccount(
        "admin", "admin", "legacy-a", "guid-legacy-a", legacyGroup.groupId,
        "secret", "Legacy A", &legacyAccount, &error));
    assert(legacyAccount.programTypeId == 0);
    assert(!directory->createClientAccount(
        "admin", "admin", "legacy-b", "guid-legacy-b", legacyGroup.groupId,
        "secret", "Legacy B", nullptr, &error, androidType.id, false));
    assert(error == "client account program type does not match group program type");
    GroupPeerInfo legacyPeer;
    assert(directory->authenticate("legacy-a", "secret", "guid-legacy-a",
                                   "Legacy A", tcpRoute(30), &legacyPeer,
                                   &error));
    assert(legacyPeer.groupId == legacyGroup.groupId);
    assert(directory->setGroupProgramType("admin", "admin", legacyGroup.groupId,
                                          androidType.id, &error));
    {
        std::vector<ClientAccountInfo> legacyAccounts;
        assert(directory->listClientAccounts("admin", "admin",
                                             legacyGroup.groupId,
                                             &legacyAccounts, &error));
        assert(legacyAccounts.size() == 1);
        assert(legacyAccounts.front().programTypeId == androidType.id);
    }
    assert(directory->authenticate("legacy-a", "secret", "guid-legacy-a",
                                   "Legacy A", tcpRoute(31), &legacyPeer,
                                   &error));

    // A group carries its program type; unknown types are rejected.
    GroupInfo group;
    assert(directory->createGroup("admin", "admin", "typed-group", "pw",
                                  "Typed Group", 0, &group, &error,
                                  androidType.id));
    assert(group.programTypeId == androidType.id);
    assert(!directory->createGroup("admin", "admin", "bad-typed-group", "pw",
                                   "Bad Typed", 0, nullptr, &error, 424242));
    assert(error.find("program type not found") != std::string::npos);

    bool foundTypedGroup = false;
    for (const auto& info : directory->groups()) {
        if (info.groupId == group.groupId) {
            foundTypedGroup = true;
            assert(info.programTypeId == androidType.id);
        }
    }
    assert(foundTypedGroup);

    // Unspecified account type inherits the group type.
    ClientAccountInfo inherited;
    assert(directory->createClientAccount(
        "admin", "admin", "typed-a", "guid-typed-a", group.groupId,
        "secret", "Typed A", &inherited, &error));
    assert(inherited.programTypeId == androidType.id);
    assert(!inherited.primary);

    // Explicitly different account type is rejected and not persisted.
    assert(!directory->createClientAccount(
        "admin", "admin", "typed-b", "guid-typed-b", group.groupId,
        "secret", "Typed B", nullptr, &error, desktopType.id, false));
    assert(error == "client account program type does not match group program type");
    std::vector<ClientAccountInfo> accounts;
    assert(directory->listClientAccounts("admin", "admin", group.groupId,
                                         &accounts, &error));
    assert(accounts.size() == 1);

    // Explicit matching type is accepted; primary uniqueness still applies.
    ClientAccountInfo primary;
    assert(directory->createClientAccount(
        "admin", "admin", "typed-primary", "guid-typed-primary",
        group.groupId, "secret", "Typed Primary", &primary, &error,
        androidType.id, true));
    assert(primary.primary);
    assert(primary.programTypeId == androidType.id);
    assert(!directory->createClientAccount(
        "admin", "admin", "typed-primary-2", "guid-typed-primary-2",
        group.groupId, "secret", "Typed Primary 2", nullptr, &error,
        androidType.id, true));
    assert(error.find("already has a primary") != std::string::npos);

    // A program type referenced only by a group cannot be deleted.
    GroupInfo emptyGroup;
    assert(directory->createGroup("admin", "admin", "empty-typed-group", "pw2",
                                  "Empty Typed", 0, &emptyGroup, &error,
                                  desktopType.id));
    assert(!directory->deleteProgramType("admin", "admin", desktopType.id,
                                         &error));
    assert(error == "program type is in use by groups");

    // Reassigning a group's program type propagates to all its accounts.
    assert(directory->setGroupProgramType("admin", "admin", group.groupId,
                                          desktopType.id, &error));
    accounts.clear();
    assert(directory->listClientAccounts("admin", "admin", group.groupId,
                                         &accounts, &error));
    assert(accounts.size() == 2);
    for (const auto& account : accounts) {
        assert(account.programTypeId == desktopType.id);
    }
    assert(!directory->setGroupProgramType("admin", "admin", group.groupId,
                                           0, &error));
    assert(error == "program type must not be zero");
    assert(!directory->setGroupProgramType("admin", "admin", group.groupId,
                                           424242, &error));
    assert(error == "program type not found");
    assert(!directory->setGroupProgramType("admin", "admin", 999999,
                                           desktopType.id, &error));
    assert(error == "group not found");
    assert(!directory->setGroupProgramType("admin", "wrong", group.groupId,
                                           androidType.id, &error));

    // Matching accounts authenticate normally.
    GroupPeerInfo peer;
    assert(directory->authenticate("typed-primary", "secret",
                                   "guid-typed-primary", "Typed Primary",
                                   tcpRoute(32), &peer, &error));
    assert(peer.groupId == group.groupId);

    // Simulate a legacy/out-of-band inconsistent row: the group is Desktop
    // while one account is still Android.
    {
        const QString connectionName =
            QStringLiteral("tamper-group-program-type-connection");
        {
            QSqlDatabase db =
                QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"),
                                          connectionName);
            db.setDatabaseName(
                QString::fromStdString(temp.databasePath("groups.sqlite3")));
            assert(db.open());
            QSqlQuery query(db);
            query.prepare(
                "UPDATE client_accounts SET program_type_id = ? WHERE guid = ?");
            query.addBindValue(static_cast<qint64>(androidType.id));
            query.addBindValue(QStringLiteral("guid-typed-a"));
            assert(query.exec());
            db.close();
        }
        QSqlDatabase::removeDatabase(connectionName);
    }

    // authenticate rejects the mismatch even though the password is correct
    // and no peer is registered.
    assert(!directory->authenticate("typed-a", "secret", "guid-typed-a",
                                    "Typed A", tcpRoute(33), nullptr, &error));
    assert(error == "client program type does not match group program type");
    GroupPeerInfo rejectedPeer;
    assert(!directory->findPeerByGuid("guid-typed-a", &rejectedPeer, &error));

    // verifyClientCredentials and the SDK authenticateClient path reject the
    // same mismatch, while the matching account still succeeds.
    assert(!directory->verifyClientCredentials("typed-a", "secret",
                                               "guid-typed-a", nullptr,
                                               nullptr, &error));
    assert(error == "client program type does not match group program type");

    sdk::GroupServerOptions options;
    options.enabled = true;
    options.databasePath = temp.databasePath("groups.sqlite3");
    sdk::GroupAdminHandle handle;
    auto result = sdk::SharePanelServerSdk::openGroupDatabase(options, &handle);
    assert(result.ok());
    result = handle.authenticateClient("typed-a", "secret", "guid-typed-a");
    assert(!result.ok());
    assert(result.status == sdk::Status::PermissionDenied);
    result = handle.authenticateClient("typed-primary", "secret",
                                       "guid-typed-primary");
    assert(result.ok());
    result = handle.setGroupProgramType("admin", "admin", group.groupId,
                                        androidType.id);
    assert(result.ok());
    result = handle.authenticateClient("typed-a", "secret", "guid-typed-a");
    assert(result.ok());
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
    auto result = sdk::SharePanelServerSdk::openGroupDatabase(options, &handle);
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

void testPostgresBackend() {
    const char* hostEnv = std::getenv("SHAREPANEL_TEST_PG_HOST");
    const char* databaseEnv = std::getenv("SHAREPANEL_TEST_PG_DATABASE");
    if (!hostEnv || !*hostEnv || !databaseEnv || !*databaseEnv) {
        // PostgreSQL integration tests are opt-in so the default test run
        // stays self-contained on SQLite.
        return;
    }
    if (!QSqlDatabase::isDriverAvailable(QStringLiteral("QPSQL"))) {
        return;
    }

    GroupStoreOptions options;
    options.driver = "postgres";
    options.autoMigrate = true;
    options.postgres.host = hostEnv;
    options.postgres.databaseName = databaseEnv;
    const char* portEnv = std::getenv("SHAREPANEL_TEST_PG_PORT");
    if (portEnv && *portEnv) {
        options.postgres.port =
            static_cast<std::uint16_t>(std::strtoul(portEnv, nullptr, 10));
    }
    const char* userEnv = std::getenv("SHAREPANEL_TEST_PG_USER");
    options.postgres.user = (userEnv && *userEnv) ? userEnv : "postgres";
    const char* passwordEnv = std::getenv("SHAREPANEL_DB_PASSWORD");
    if (!passwordEnv) {
        passwordEnv = std::getenv("SHAREPANEL_PG_PASSWORD");
    }
    if (!passwordEnv) {
        passwordEnv = std::getenv("PGPASSWORD");
    }
    options.postgres.password = passwordEnv ? passwordEnv : "";
    const char* sslEnv = std::getenv("SHAREPANEL_TEST_PG_SSLMODE");
    if (sslEnv && *sslEnv) {
        options.postgres.sslMode = sslEnv;
    }

    // Reset only the SharePanel test database tables. This test is opt-in and
    // must point at a dedicated PostgreSQL test database.
    {
        const QString connectionName = QStringLiteral("sharepanel-pg-test-reset");
        {
            QSqlDatabase db =
                QSqlDatabase::addDatabase(QStringLiteral("QPSQL"), connectionName);
            db.setHostName(QString::fromStdString(options.postgres.host));
            db.setPort(options.postgres.port);
            db.setDatabaseName(QString::fromStdString(options.postgres.databaseName));
            db.setUserName(QString::fromStdString(options.postgres.user));
            db.setPassword(QString::fromStdString(options.postgres.password));
            db.setConnectOptions(QStringLiteral("sslmode=%1")
                                     .arg(QString::fromStdString(options.postgres.sslMode)));
            assert(db.open());
            QSqlQuery query(db);
            assert(query.exec(QStringLiteral(
                "DROP TABLE IF EXISTS peers, client_accounts, administrators, "
                "groups, program_types, schema_migrations CASCADE")));
        }
        QSqlDatabase::removeDatabase(connectionName);
    }

    std::string error;
    auto directory = GroupDirectory::open(options, &error);
    assert(directory);
    assert(directory->groupCount() == 0);
    assert(directory->verifySuperAdmin("admin", "admin", &error));

    ProgramTypeInfo typeInfo;
    assert(directory->createProgramType("admin", "admin", "PG 演出服务器",
                                        "{\"kind\":\"server\"}", 0, &typeInfo,
                                        &error));
    assert(typeInfo.id >= 2001 && typeInfo.id <= 9999);
    assert(typeInfo.name == "PG 演出服务器");
    assert(typeInfo.attributes == "{\"kind\":\"server\"}");

    GroupInfo group;
    assert(directory->createGroup("admin", "admin", "pg-admin", "pg-secret",
                                  "PG 分组", 6100, &group, &error,
                                  typeInfo.id));
    assert(group.groupId == 6100);
    assert(group.programTypeId == typeInfo.id);

    ClientAccountInfo client;
    assert(directory->createClientAccount("admin", "admin", "pg-client",
                                          "guid-pg-client", 6100, "pg-client-pw",
                                          "PG 客户端", &client, &error,
                                          typeInfo.id, true));
    assert(client.primary);
    assert(client.programTypeId == typeInfo.id);

    // A second primary account in the same group is rejected, and a duplicate
    // GUID in another group is classified as a unique violation.
    assert(!directory->createClientAccount("admin", "admin", "pg-client-2",
                                           "guid-pg-client-2", 6100, "pw",
                                           "PG Client 2", nullptr, &error,
                                           typeInfo.id, true));
    GroupInfo otherGroup;
    assert(directory->createGroup("admin", "admin", "pg-admin-2", "pg-secret-2",
                                  "PG 分组 2", 6101, &otherGroup, &error,
                                  typeInfo.id));
    assert(!directory->createClientAccount("admin", "admin", "pg-client-copy",
                                           "guid-pg-client", 6101, "pw",
                                           "PG Client Copy", nullptr, &error,
                                           typeInfo.id, false));
    assert(error.find("client guid already exists") != std::string::npos);

    std::vector<ClientAccountInfo> accounts;
    assert(directory->listClientAccounts("admin", "admin", 6100, &accounts,
                                         &error));
    assert(accounts.size() == 1);
    assert(accounts[0].account == "pg-client");
    assert(accounts[0].displayName == "PG 客户端");
    assert(accounts[0].primary);

    GroupPeerInfo peer;
    assert(directory->authenticate("pg-client", "pg-client-pw", "guid-pg-client",
                                   "ignored", tcpRoute(101), &peer, &error));
    assert(peer.guid == "guid-pg-client");
    assert(peer.groupId == 6100);
    assert(peer.online);
    GroupPeerInfo resolved;
    assert(directory->resolveTarget(6100, "guid-pg-client", &resolved, &error));
    assert(resolved.groupId == 6100);
    assert(!directory->resolveTarget(6101, "guid-pg-client", &resolved, &error));
    assert(!directory->authenticate("pg-client", "wrong", "guid-pg-client",
                                    "ignored", tcpRoute(102), &peer, &error));

    std::vector<GroupPeerInfo> peers;
    assert(directory->listPeers(6100, "guid-other", &peers, &error));
    assert(peers.size() == 1);
    assert(directory->unregister("guid-pg-client", &error));
    assert(directory->listPeers(6100, "guid-other", &peers, &error));
    assert(peers.empty());

    assert(directory->changeSuperAdminPassword("admin", "admin", "pg-admin-pw",
                                                &error));
    assert(!directory->verifySuperAdmin("admin", "admin", &error));
    assert(directory->verifySuperAdmin("admin", "pg-admin-pw", &error));

    // Program type in use cannot be deleted.
    assert(!directory->deleteProgramType("admin", "pg-admin-pw", typeInfo.id,
                                         &error));

    // Concurrent workers must borrow separate per-thread connections from the
    // pool without cross-thread QSqlDatabase usage or deadlocks.
    {
        GroupStoreOptions threadedOptions = options;
        threadedOptions.postgres.poolSize = 4;
        auto threadedDirectory = GroupDirectory::open(threadedOptions, &error);
        assert(threadedDirectory);
        std::atomic<int> authFailures{0};
        std::vector<std::thread> workers;
        for (int worker = 0; worker < 8; ++worker) {
            workers.emplace_back([&threadedDirectory, &authFailures]() {
                for (int iteration = 0; iteration < 1; ++iteration) {
                    std::string localError;
                    if (!threadedDirectory->verifySuperAdmin(
                            "admin", "pg-admin-pw", &localError)) {
                        authFailures.fetch_add(1);
                    }
                    if (!threadedDirectory->verifySuperAdmin(
                            "admin", "wrong", &localError)) {
                        // expected failure
                    }
                }
            });
        }
        for (auto& worker : workers) {
            worker.join();
        }
        assert(authFailures.load() == 0);
    }

    // SDK driver selection reaches the same PostgreSQL backend.
    sdk::GroupServerOptions sdkOptions;
    sdkOptions.enabled = true;
    sdkOptions.databaseDriver = "postgres";
    sdkOptions.postgres = options.postgres;
    sdk::GroupAdminHandle handle;
    auto result = sdk::SharePanelServerSdk::openGroupDatabase(sdkOptions, &handle);
    assert(result.ok());
    std::vector<GroupInfo> groups;
    result = handle.listGroups(&groups);
    assert(result.ok());
    assert(groups.size() == 2);

    // Unknown driver is reported instead of silently falling back.
    GroupStoreOptions unknown;
    unknown.driver = "not-a-real-driver";
    assert(!GroupDirectory::open(unknown, &error));
    assert(error.find("unsupported group database driver") != std::string::npos);
}

void testGroupRolesAndClientBinding() {
    TempDirGuard temp("sharepanel_group_roles_tests");
    std::string error;
    auto directory = GroupDirectory::open(
        temp.databasePath("roles.sqlite3"), &error);
    assert(directory);

    GroupInfo group;
    assert(directory->createGroup("admin", "admin", "roles-group", "pw",
                                  "Roles Group", 0, &group, &error));

    std::vector<GroupRoleInfo> roles;
    assert(directory->listRoles("admin", "admin", group.groupId, &roles, &error));
    assert(roles.size() == 1);
    assert(roles.front().roleId == kDefaultGroupRoleId);
    assert(roles.front().name == kDefaultGroupRoleName);

    GroupRoleInfo sensor;
    assert(directory->createRole("admin", "admin", group.groupId, 10,
                                 "sensor", &sensor, &error));
    assert(sensor.roleId == 10);
    assert(directory->listRoles("admin", "admin", group.groupId, &roles, &error));
    assert(roles.size() == 2);

    assert(directory->createClientAccount(
        "admin", "admin", "sensor-client", "guid-sensor", group.groupId,
        "secret", "Sensor", nullptr, &error, 0, false, 10));
    assert(!directory->createClientAccount(
        "admin", "admin", "bad-client", "guid-bad", group.groupId,
        "secret", "Bad", nullptr, &error, 0, false, 999));

    GroupPeerInfo peer;
    assert(directory->authenticate("sensor-client", "secret", "guid-sensor",
                                   "ignored", tcpRoute(31), &peer, &error));
    assert(peer.roleId == 10);
    assert(peer.roleName == "sensor");

    GroupPeerInfo found;
    assert(directory->findPeerByGuid("guid-sensor", &found, &error));
    assert(found.roleId == 10);
    assert(found.roleName == "sensor");

    std::vector<ClientAccountInfo> accounts;
    assert(directory->listClientAccounts("admin", "admin", group.groupId,
                                         &accounts, &error));
    assert(accounts.size() == 1);
    assert(accounts.front().roleId == 10);
    assert(accounts.front().roleName == "sensor");

    // A group may have at most one account bound to the management role.
    GroupRoleInfo management;
    assert(directory->createRole("admin", "admin", group.groupId, 11,
                                 kManagementRoleName, &management, &error));
    assert(directory->createClientAccount(
        "admin", "admin", "manager-client", "guid-manager", group.groupId,
        "secret", "Manager", nullptr, &error, 0, false, 11));
    error.clear();
    assert(!directory->createClientAccount(
        "admin", "admin", "manager-client-2", "guid-manager-2", group.groupId,
        "secret", "Manager2", nullptr, &error, 0, false, 11));
    assert(error.find("management client account") != std::string::npos);

    GroupServerBindingInfo binding;
    assert(directory->setGroupServerBinding(
        "admin", "admin", group.groupId, "manager-client", "guid-manager",
        &binding, &error));
    assert(binding.groupId == group.groupId);
    assert(binding.account == "manager-client");
    assert(binding.guid == "guid-manager");
    assert(directory->isGroupServerBinding(
        group.groupId, "manager-client", "guid-manager", &error));
    assert(!directory->isGroupServerBinding(
        group.groupId, "manager-client", "guid-other", &error));

    std::vector<GroupServerBindingInfo> bindings;
    assert(directory->listGroupServerBindings(group.groupId, &bindings, &error));
    assert(bindings.size() == 1);
    assert(bindings.front().account == "manager-client");

    error.clear();
    assert(!directory->setGroupServerBinding(
        "admin", "admin", group.groupId, "sensor-client", "guid-sensor",
        nullptr, &error));
    assert(error.find("management role") != std::string::npos);

    assert(directory->clearGroupServerBinding("admin", "admin",
                                              group.groupId, &error));
    assert(!directory->isGroupServerBinding(
        group.groupId, "manager-client", "guid-manager", &error));

    assert(directory->deleteClientAccount("admin", "admin", group.groupId,
                                          "manager-client", &error));

    assert(!directory->deleteRole("admin", "admin", group.groupId, 10, &error));
    assert(directory->deleteClientAccount("admin", "admin", group.groupId,
                                          "sensor-client", &error));
    assert(directory->deleteRole("admin", "admin", group.groupId, 10, &error));
    assert(!directory->deleteRole("admin", "admin", group.groupId,
                                  kDefaultGroupRoleId, &error));
}

} // namespace

void runGroupTests() {
    testGroupDirectory();
    testSuperAdminManagement();
    testClientAccounts();
    testGroupRolesAndClientBinding();
    testProgramTypesAndAccountRoles();
    testGroupProgramTypeConsistency();
    testGroupWithoutCredentials();
    testGroupProtocolRoundTrip();
    testPostgresBackend();
}

} // namespace sc::tests
