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
    serverOptions.port = 19006;
    serverOptions.maxClientCount = 35;
    serverOptions.dataHandler = [&server](std::uint64_t clientId,
                                          const sc::Bytes& payload) {
        std::cout << "server received from client " << clientId << ": "
                  << textOf(payload) << std::endl;
        const Result result = server.sendTo(clientId, payload);
        std::cout << "server sendTo result=" << statusName(result.status)
                  << std::endl;
    };

    auto serverResult = SharePanelSdk::startTcpServer(serverOptions, &server);
    if (!serverResult.ok()) {
        std::cerr << "start tcp server failed" << std::endl;
        return 1;
    }

    TcpClientOptions aliceOptions;
    aliceOptions.port = serverOptions.port;
    aliceOptions.dataHandler = [](std::uint64_t, const sc::Bytes& payload) {
        std::cout << "alice received: " << textOf(payload) << std::endl;
    };

    TcpClientOptions bobOptions;
    bobOptions.port = serverOptions.port;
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
        auto payload = SharePanelSdk::makePayload(std::string("hello tcp unicast"));
        auto result = alice.send(payload);
        std::cout << "tcp send result=" << statusName(result.status) << std::endl;
    });

    QTimer::singleShot(1200, [&]() {
        bob.close();
        alice.close();
        server.close();
        app.quit();
    });

    return app.exec();
}
