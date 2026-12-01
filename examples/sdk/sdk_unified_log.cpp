#include <iostream>

#include <QCoreApplication>
#include <QTimer>

#include "SharePanel/SDK/SharePanelSdk.h"

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    using namespace sc::sdk;

    SharePanelSdk::setLogSink(
        [](LogLevel level, const std::string& component,
           const std::string& message) {
            std::cout << '[' << logLevelName(level) << "][" << component
                      << "] " << message << std::endl;
        });

    TcpServerHandle server;
    TcpServerOptions options;
    options.port = 19005;
    options.maxClientCount = 1;
    auto serverResult = SharePanelSdk::startTcpServer(options, &server);
    if (!serverResult.ok()) {
        return 1;
    }

    TcpClientOptions clientOptions;
    clientOptions.port = 19005;

    TcpClientHandle client1;
    TcpClientHandle client2;
    SharePanelSdk::connectTcpClient(clientOptions, &client1);
    SharePanelSdk::connectTcpClient(clientOptions, &client2);

    QTimer::singleShot(800, [&]() {
        const auto stats = server.stats();
        std::cout << "summary clients=" << stats.clientCount
                  << " rejected=" << stats.rejectedConnections << std::endl;
        client2.close();
        client1.close();
        server.close();
        app.quit();
    });

    return app.exec();
}
