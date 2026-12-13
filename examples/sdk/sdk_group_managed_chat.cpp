#include <chrono>
#include <filesystem>
#include <iostream>
#include <string>

#include <QCoreApplication>
#include <QTimer>

#include "SharePanel/SDK/SharePanelSdk.h"

namespace {

std::string textOf(const sc::Bytes& bytes) {
    return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

} // namespace

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    using namespace sc;
    using namespace sc::sdk;

    const std::string databasePath = "sharepanel_group_example.sqlite3";
    std::error_code removeError;
    std::filesystem::remove(databasePath, removeError);

    GroupServerOptions groupOptions;
    groupOptions.enabled = true;
    groupOptions.databasePath = databasePath;

    GroupAdminHandle admin;
    auto adminResult = SharePanelSdk::openGroupDatabase(groupOptions, &admin);
    if (!adminResult.ok()) {
        std::cerr << "open group database failed: " << adminResult.message
                  << std::endl;
        return 1;
    }

    GroupInfo group;
    adminResult = admin.createGroup("admin", "admin", "admin1", "secret",
                                    "Demo Group", 0, &group);
    if (!adminResult.ok()) {
        std::cerr << "create group failed: " << adminResult.message
                  << std::endl;
        return 2;
    }
    std::cout << "group created: account=admin1 id=" << group.groupId
              << std::endl;

    TcpServerHandle server;
    TcpServerOptions serverOptions;
    serverOptions.port = 19020;
    serverOptions.groupServer = groupOptions;
    auto serverResult = SharePanelSdk::startTcpServer(serverOptions, &server);
    if (!serverResult.ok()) {
        std::cerr << "start tcp server failed: " << serverResult.message
                  << std::endl;
        return 3;
    }

    const std::string aliceGuid = "guid-alice";
    const std::string bobGuid = "guid-bob";

    // Provision one client account per guid before the clients log in; the
    // server resolves the group from the guid and checks account/password/guid.
    adminResult = admin.createClientAccount(kSuperAdminAccount,
                                            kSuperAdminInitialPassword,
                                            "alice", aliceGuid, group.groupId,
                                            "alice-pass", "Alice", nullptr);
    if (!adminResult.ok()) {
        std::cerr << "create alice client account failed: "
                  << adminResult.message << std::endl;
        return 5;
    }
    adminResult = admin.createClientAccount(kSuperAdminAccount,
                                            kSuperAdminInitialPassword,
                                            "bob", bobGuid, group.groupId,
                                            "bob-pass", "Bob", nullptr);
    if (!adminResult.ok()) {
        std::cerr << "create bob client account failed: "
                  << adminResult.message << std::endl;
        return 6;
    }

    TcpClientOptions aliceOptions;
    aliceOptions.port = serverOptions.port;
    aliceOptions.groupClient.account = "alice";
    aliceOptions.groupClient.password = "alice-pass";
    aliceOptions.groupClient.guid = aliceGuid;
    aliceOptions.groupClient.name = "Alice";
    aliceOptions.groupClient.authHandler =
        [](bool ok, std::uint32_t groupId, const std::string& error) {
            std::cout << "alice auth ok=" << ok << " group=" << groupId
                      << " error=" << error << std::endl;
        };
    aliceOptions.groupClient.peerListHandler =
        [](const std::vector<GroupPeerInfo>& peers, const std::string&) {
            std::cout << "alice peer list size=" << peers.size() << std::endl;
        };
    aliceOptions.groupClient.messageHandler =
        [](const std::string& senderGuid, const sc::Bytes& payload) {
            std::cout << "alice received from " << senderGuid << ": "
                      << textOf(payload) << std::endl;
        };

    TcpClientOptions bobOptions = aliceOptions;
    bobOptions.groupClient.account = "bob";
    bobOptions.groupClient.password = "bob-pass";
    bobOptions.groupClient.guid = bobGuid;
    bobOptions.groupClient.name = "Bob";
    bobOptions.groupClient.authHandler =
        [](bool ok, std::uint32_t groupId, const std::string& error) {
            std::cout << "bob auth ok=" << ok << " group=" << groupId
                      << " error=" << error << std::endl;
        };
    bobOptions.groupClient.peerListHandler = nullptr;
    bobOptions.groupClient.messageHandler =
        [](const std::string& senderGuid, const sc::Bytes& payload) {
            std::cout << "bob received from " << senderGuid << ": "
                      << textOf(payload) << std::endl;
        };

    TcpClientHandle alice;
    TcpClientHandle bob;
    auto r1 = SharePanelSdk::connectTcpClient(aliceOptions, &alice);
    auto r2 = SharePanelSdk::connectTcpClient(bobOptions, &bob);
    if (!r1.ok() || !r2.ok()) {
        std::cerr << "tcp client connect failed" << std::endl;
        return 4;
    }

    auto timer = new QTimer(&app);
    QObject::connect(timer, &QTimer::timeout, [&]() {
        if (!alice.groupAuthState().authenticated ||
            !bob.groupAuthState().authenticated) {
            return;
        }
        timer->stop();

        auto listResult = alice.requestGroupClients();
        std::cout << "request group clients result="
                  << statusName(listResult.status) << std::endl;

        auto sendResult = alice.sendToGroupClient(
            bobGuid, SharePanelSdk::makePayload(std::string("hello group")));
        std::cout << "send to bob result=" << statusName(sendResult.status)
                  << std::endl;
    });
    timer->start(20);

    QTimer::singleShot(1500, [&]() {
        std::vector<GroupPeerInfo> clients;
        auto listResult = admin.listClients("admin1", &clients);
        std::cout << "admin listed clients=" << clients.size()
                  << " result=" << statusName(listResult.status) << std::endl;
        bob.close();
        alice.close();
        server.close();
        admin.close();
        app.quit();
    });

    return app.exec();
}
