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

    ServerHandle server;
    auto serverResult = SharePanelSdk::startUdpServer({19001, 8}, &server);
    if (!serverResult.ok()) {
        std::cerr << "start server failed: " << statusName(serverResult.status)
                  << " " << serverResult.message << std::endl;
        return 1;
    }
    std::cout << "server started, port=19001, maxClients="
              << server.maxClientCount() << std::endl;

    UdpClientOptions aliceOptions;
    aliceOptions.clientId = 10;
    aliceOptions.serverPort = 19001;

    UdpClientOptions bobOptions;
    bobOptions.clientId = 11;
    bobOptions.serverPort = 19001;
    bobOptions.messageHandler = [](const sc::Message& message) {
        if (!message.businessPayload.sections.empty()) {
            std::cout << "client 11 received: "
                      << textOf(message.businessPayload.sections.front().value)
                      << std::endl;
        }
    };

    ClientHandle alice;
    ClientHandle bob;
    auto aliceResult = SharePanelSdk::connectUdpClient(aliceOptions, &alice);
    auto bobResult = SharePanelSdk::connectUdpClient(bobOptions, &bob);
    if (!aliceResult.ok() || !bobResult.ok()) {
        std::cerr << "client connect failed" << std::endl;
        return 2;
    }

    QTimer::singleShot(300, [&]() {
        auto payload = SharePanelSdk::makePayload(std::string("hello from alice"));
        auto result = alice.publish(payload,
                                    sc::DeliveryMode::Unicast,
                                    11,
                                    0,
                                    11,
                                    sc::QosLevel::AckNack,
                                    4);
        std::cout << "publish result=" << statusName(result.status) << std::endl;
    });

    QTimer::singleShot(1200, [&]() {
        std::cout << "server clients=" << server.clientCount() << std::endl;
        bob.disconnect();
        alice.disconnect();
        server.stop();
        app.quit();
    });

    return app.exec();
}
