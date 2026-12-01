#include <iostream>
#include <string>

#include <QCoreApplication>
#include <QTimer>

#include "SharePanel/Core/BusinessPayloadCodec.h"
#include "SharePanel/SDK/SharePanelSdk.h"

namespace {

std::string textOf(const sc::Bytes& bytes) {
    return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

} // namespace

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    using namespace sc::sdk;

    sc::Message sample;
    sample.header.senderId = 1;
    sample.header.targetId = 0;
    sample.header.delivery = static_cast<std::uint8_t>(sc::DeliveryMode::Broadcast);
    sample.header.seq = 1;
    sample.header.messageId = 100;
    sample.header.timestampUs = 123456;
    sample.destination.destinationId = 0;
    sample.businessPayload = sc::BusinessPayloadCodec::makeSimple(
        SharePanelSdk::makePayload(std::string("encoded message")));

    const auto wire = SharePanelSdk::encodeMessage(sample);
    sc::Message decoded;
    std::string decodeError;
    if (!SharePanelSdk::decodeMessage(wire, &decoded, &decodeError)) {
        std::cerr << "decode failed: " << decodeError << std::endl;
        return 1;
    }
    std::cout << "codec roundtrip sender=" << decoded.header.senderId
              << " body="
              << textOf(decoded.businessPayload.sections.front().value)
              << std::endl;

    ServerHandle server;
    auto serverResult = SharePanelSdk::startUdpServer({19002, 8}, &server);
    if (!serverResult.ok()) {
        std::cerr << "start server failed" << std::endl;
        return 2;
    }

    auto makeClientOptions = [](std::uint32_t id) {
        UdpClientOptions options;
        options.clientId = id;
        options.serverPort = 19002;
        options.messageHandler = [id](const sc::Message& message) {
            if (!message.businessPayload.sections.empty()) {
                std::cout << "client " << id << " broadcast payload="
                          << textOf(message.businessPayload.sections.front().value)
                          << std::endl;
            }
        };
        return options;
    };

    ClientHandle sender;
    ClientHandle receiverA;
    ClientHandle receiverB;
    auto r1 = SharePanelSdk::connectUdpClient(makeClientOptions(20), &sender);
    auto r2 = SharePanelSdk::connectUdpClient(makeClientOptions(21), &receiverA);
    auto r3 = SharePanelSdk::connectUdpClient(makeClientOptions(22), &receiverB);
    if (!r1.ok() || !r2.ok() || !r3.ok()) {
        std::cerr << "client connect failed" << std::endl;
        return 3;
    }

    QTimer::singleShot(300, [&]() {
        auto payload = SharePanelSdk::makePayload(std::string("broadcast hello"));
        auto result = sender.publish(payload,
                                     sc::DeliveryMode::Broadcast,
                                     0,
                                     0,
                                     0,
                                     sc::QosLevel::AckNack,
                                     4);
        std::cout << "broadcast result=" << statusName(result.status) << std::endl;
    });

    QTimer::singleShot(1200, [&]() {
        receiverB.disconnect();
        receiverA.disconnect();
        sender.disconnect();
        server.stop();
        app.quit();
    });

    return app.exec();
}
