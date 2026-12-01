#include <algorithm>
#include <atomic>
#include <cassert>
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

    std::atomic<int> received{0};

    UdpServerOptions serverOptions;
    serverOptions.port = 19008;
    serverOptions.messageHandler = [&received](const sc::Message& message,
                                               const std::string&,
                                               std::uint16_t) {
        const auto& sections = message.businessPayload.sections;
        const auto body = std::find_if(
            sections.begin(), sections.end(),
            [](const PayloadDatasetSection& section) {
                return section.header.tag ==
                       static_cast<std::uint16_t>(sc::PayloadSectionTag::Body);
            });
        if (body == sections.end() || body->value.empty()) {
            return;
        }
        ++received;
        std::cout << "server received: " << textOf(body->value) << std::endl;
    };

    ServerHandle server;
    auto serverResult = SharePanelSdk::startUdpServer(serverOptions, &server);
    if (!serverResult.ok()) {
        std::cerr << "start server failed: " << serverResult.message << std::endl;
        return 1;
    }

    UdpClientOptions clientOptions;
    clientOptions.clientId = 92;
    clientOptions.serverPort = serverOptions.port;

    ClientHandle client;
    auto clientResult = SharePanelSdk::connectUdpClient(clientOptions, &client);
    if (!clientResult.ok()) {
        std::cerr << "client connect failed: " << clientResult.message
                  << std::endl;
        return 2;
    }

    ISendQueue* queue = client.sendQueue();
    assert(queue != nullptr);

    SendQueueOptions options;
    options.count = 5;
    options.intervalMs = 300;
    options.delayMs = 100;

    const auto taskId = queue->enqueue(std::string("queued message"), options);
    if (taskId == 0) {
        std::cerr << "enqueue failed" << std::endl;
        return 3;
    }

    QTimer::singleShot(1600, [&]() {
        const auto stats = client.sendQueue()->stats();
        std::cout << "queue state=" << static_cast<int>(stats.state)
                  << " sent=" << stats.sent << " failed=" << stats.failed
                  << " pending=" << stats.pending
                  << " received=" << received.load() << std::endl;
        client.disconnect();
        server.stop();
        app.quit();
    });

    return app.exec();
}
