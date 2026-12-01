#include <iostream>

#include <QCoreApplication>
#include <QTimer>

#include "SharePanel/SDK/SharePanelSdk.h"

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    using namespace sc::sdk;

    TcpServerHandle server;
    TcpServerOptions options;
    options.port = 19004;
    options.maxClientCount = 2;
    auto serverResult = SharePanelSdk::startTcpServer(options, &server);
    if (!serverResult.ok()) {
        std::cerr << "start tcp server failed" << std::endl;
        return 1;
    }

    TcpClientOptions clientOptions;
    clientOptions.port = 19004;

    bool rejected = false;
    std::string rejectReason;
    clientOptions.rejectHandler = [&](const std::string& reason) {
        rejected = true;
        rejectReason = reason;
        std::cout << "third client rejected: " << reason << std::endl;
    };

    TcpClientHandle client1;
    TcpClientHandle client2;
    TcpClientHandle client3;
    SharePanelSdk::connectTcpClient(clientOptions, &client1);
    SharePanelSdk::connectTcpClient(clientOptions, &client2);
    SharePanelSdk::connectTcpClient(clientOptions, &client3);

    QTimer::singleShot(800, [&]() {
        const auto stats = server.stats();
        std::cout << "server clients=" << stats.clientCount
                  << " rejectedConnections=" << stats.rejectedConnections
                  << std::endl;
        std::cout << "client3 connectionRejected="
                  << (client3.connectionRejected() ? "true" : "false")
                  << " reason=" << client3.rejectionReason() << std::endl;
        if (!rejected) {
            std::cout << "reject callback not observed yet" << std::endl;
        }
        client3.close();
        client2.close();
        client1.close();
        server.close();
        app.quit();
    });

    return app.exec();
}
