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

    UdpServerOptions serverOptions;
    serverOptions.port = 19006;
    serverOptions.heartbeatReplyEnabled = true;
    serverOptions.heartbeatReplySuffix = sc::Bytes{'!', '!'};

    ServerHandle server;
    auto serverResult = SharePanelSdk::startUdpServer(serverOptions, &server);
    if (!serverResult.ok()) {
        std::cerr << "start server failed" << std::endl;
        return 1;
    }

    UdpClientOptions options;
    options.clientId = 90;
    options.serverPort = 19006;
    options.heartbeat.enabled = true;
    options.heartbeat.intervalMs = 15000;
    options.heartbeat.timeoutMultiplier = 3;
    options.heartbeat.payload = SharePanelSdk::makePayload(std::string("ping"));
    options.heartbeat.replySuffix = sc::Bytes{'!', '!'};
    options.heartbeatHandler = [](HeartbeatStatus status,
                                  const sc::Bytes& payload,
                                  std::uint64_t rttUs,
                                  std::uint32_t missed) {
        if (status == HeartbeatStatus::Reply) {
            std::cout << "heartbeat reply payload=" << textOf(payload)
                      << " rttUs=" << rttUs << " missed=" << missed << std::endl;
        } else {
            std::cout << "heartbeat timeout missed=" << missed << std::endl;
        }
    };

    ClientHandle client;
    auto clientResult = SharePanelSdk::connectUdpClient(options, &client);
    if (!clientResult.ok()) {
        std::cerr << "client connect failed" << std::endl;
        return 2;
    }

    QTimer manualHeartbeatTimer;
    manualHeartbeatTimer.setTimerType(Qt::PreciseTimer);
    QObject::connect(&manualHeartbeatTimer, &QTimer::timeout,
                     [&]() { client.sendHeartbeatNow(); });
    manualHeartbeatTimer.start(200);

    QTimer::singleShot(1000, [&]() {
        const auto state = client.heartbeatState();
        std::cout << "heartbeat enabled=" << (state.enabled ? "true" : "false")
                  << " alive=" << (state.alive ? "true" : "false")
                  << " missed=" << state.missed << std::endl;
        client.disconnect();
        server.stop();
        app.quit();
    });

    return app.exec();
}
