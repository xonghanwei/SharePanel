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

    TcpServerOptions serverOptions;
    serverOptions.port = 19009;
    serverOptions.heartbeatReplyEnabled = true;
    serverOptions.heartbeatReplySuffix = sc::Bytes{'!', '!'};

    TcpServerHandle server;
    auto serverResult = SharePanelSdk::startTcpServer(serverOptions, &server);
    if (!serverResult.ok()) {
        std::cerr << "start tcp server failed: " << serverResult.message
                  << std::endl;
        return 1;
    }

    TcpClientOptions clientOptions;
    clientOptions.host = "127.0.0.1";
    clientOptions.port = serverOptions.port;
    clientOptions.heartbeat.enabled = true;
    clientOptions.heartbeat.intervalMs = 15000;
    clientOptions.heartbeat.timeoutMultiplier = 3;
    clientOptions.heartbeat.payload = SharePanelSdk::makePayload(std::string("tcp-ping"));
    clientOptions.heartbeat.replySuffix = sc::Bytes{'!', '!'};
    clientOptions.heartbeatHandler = [](HeartbeatStatus status,
                                        const sc::Bytes& payload,
                                        std::uint64_t rttUs,
                                        std::uint32_t missed) {
        if (status == HeartbeatStatus::Reply) {
            std::cout << "tcp heartbeat reply payload=" << textOf(payload)
                      << " rttUs=" << rttUs << " missed=" << missed
                      << std::endl;
        } else {
            std::cout << "tcp heartbeat timeout missed=" << missed << std::endl;
        }
    };

    TcpClientHandle client;
    auto clientResult = SharePanelSdk::connectTcpClient(clientOptions, &client);
    if (!clientResult.ok()) {
        std::cerr << "connect tcp client failed: " << clientResult.message
                  << std::endl;
        return 2;
    }

    QTimer manualHeartbeatTimer;
    manualHeartbeatTimer.setTimerType(Qt::PreciseTimer);
    QObject::connect(&manualHeartbeatTimer, &QTimer::timeout,
                     [&]() { client.sendHeartbeatNow(); });
    manualHeartbeatTimer.start(300);

    QTimer::singleShot(1300, [&]() { manualHeartbeatTimer.stop(); });

    QTimer::singleShot(1500, [&]() {
        const auto state = client.heartbeatState();
        std::cout << "tcp heartbeat enabled="
                  << (state.enabled ? "true" : "false")
                  << " alive=" << (state.alive ? "true" : "false")
                  << " missed=" << state.missed << std::endl;
        client.close();
        server.close();
        app.quit();
    });

    return app.exec();
}
