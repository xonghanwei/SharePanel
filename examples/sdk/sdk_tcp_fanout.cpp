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
    using namespace sc::sdk;

    TcpServerHandle server;
    TcpServerOptions serverOptions;
    serverOptions.port = 19003;
    serverOptions.maxClientCount = 35;
    serverOptions.dataHandler = [&server](std::uint64_t clientId,
                                          const sc::Bytes& payload) {
        std::cout << "server received from client " << clientId << ": "
                  << textOf(payload) << std::endl;
        server.broadcast(payload);
    };

    auto serverResult = SharePanelSdk::startTcpServer(serverOptions, &server);
    if (!serverResult.ok()) {
        std::cerr << "start tcp server failed" << std::endl;
        return 1;
    }
    std::cout << "tcp server started, maxClients="
              << server.stats().maxClientCount << std::endl;

    TcpClientOptions aliceOptions;
    aliceOptions.port = 19003;

    TcpClientOptions bobOptions;
    bobOptions.port = 19003;
    bobOptions.dataHandler = [](std::uint64_t, const sc::Bytes& payload) {
        std::cout << "bob received: " << textOf(payload) << std::endl;
    };

    TcpClientHandle alice;
    TcpClientHandle bob;
    auto r1 = SharePanelSdk::connectTcpClient(aliceOptions, &alice);
    auto r2 = SharePanelSdk::connectTcpClient(bobOptions, &bob);
    if (!r1.ok() || !r2.ok()) {
        std::cerr << "tcp client connect failed" << std::endl;
        return 2;
    }

    QTimer::singleShot(300, [&]() {
        auto payload = SharePanelSdk::makePayload(std::string("hello tcp fanout"));
        auto result = alice.send(payload);
        std::cout << "tcp send result=" << statusName(result.status) << std::endl;
    });

    QTimer::singleShot(1200, [&]() {
        std::cout << "tcp server clients=" << server.stats().clientCount
                  << " rejected=" << server.stats().rejectedConnections
                  << " slowDisconnects="
                  << server.stats().slowClientDisconnects << std::endl;
        bob.close();
        alice.close();
        server.close();
        app.quit();
    });

    return app.exec();
}
