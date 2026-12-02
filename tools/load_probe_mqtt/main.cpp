#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QTimer>

#include "SharePanel/SDK/SharePanelSdk.h"

namespace {

struct Options {
    std::string broker = "tcp://127.0.0.1:1883";
    std::string topic = "sharepanel/mqtt/density";
    int count = 1000;
    int intervalMs = 10;
    int payloadBytes = 256;
    int drainMs = 3000;
    int qos = 1;
    int maxInFlight = 64;
    int maxQueuedPublishes = 4096;
    int ackTimeoutMs = 1000;
    std::string persistDirectory;
};

Options parseOptions(int argc, char** argv) {
    Options options;
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::string key = argv[i];
        const std::string value = argv[i + 1];
        if (key == "--broker") {
            options.broker = value;
        } else if (key == "--topic") {
            options.topic = value;
        } else if (key == "--count") {
            options.count = std::stoi(value);
        } else if (key == "--interval-ms") {
            options.intervalMs = std::stoi(value);
        } else if (key == "--payload-bytes") {
            options.payloadBytes = std::stoi(value);
        } else if (key == "--drain-ms") {
            options.drainMs = std::stoi(value);
        } else if (key == "--qos") {
            options.qos = std::stoi(value);
        } else if (key == "--max-in-flight") {
            options.maxInFlight = std::stoi(value);
        } else if (key == "--max-queued") {
            options.maxQueuedPublishes = std::stoi(value);
        } else if (key == "--ack-timeout-ms") {
            options.ackTimeoutMs = std::stoi(value);
        } else if (key == "--persist-dir") {
            options.persistDirectory = value;
        } else {
            throw std::runtime_error("unknown option " + key);
        }
    }
    options.count = std::max(1, options.count);
    options.intervalMs = std::max(0, options.intervalMs);
    options.payloadBytes = std::max(8, options.payloadBytes);
    options.drainMs = std::max(100, options.drainMs);
    options.qos = options.qos == 1 ? 1 : 0;
    options.maxInFlight = std::max(1, options.maxInFlight);
    options.maxQueuedPublishes = std::max(0, options.maxQueuedPublishes);
    options.ackTimeoutMs = std::max(100, options.ackTimeoutMs);
    if (options.persistDirectory.empty()) {
        options.persistDirectory = "build-mingw/mqtt-outbox";
    }
    return options;
}

std::uint64_t nowUs() {
    using clock = std::chrono::steady_clock;
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            clock::now().time_since_epoch())
            .count());
}

void writeLe64(unsigned char* data, std::uint64_t value) {
    for (int i = 0; i < 8; ++i) {
        data[i] = static_cast<unsigned char>((value >> (i * 8)) & 0xFF);
    }
}

std::uint64_t readLe64(const unsigned char* data) {
    std::uint64_t value = 0;
    for (int i = 0; i < 8; ++i) {
        value |= static_cast<std::uint64_t>(data[i]) << (i * 8);
    }
    return value;
}

} // namespace

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    using namespace sc::sdk;

    Options options;
    try {
        options = parseOptions(argc, argv);
    } catch (const std::exception& error) {
        std::cerr << "invalid argument: " << error.what() << std::endl;
        return 1;
    }

    std::filesystem::remove_all(options.persistDirectory + "-client");
    std::filesystem::remove_all(options.persistDirectory + "-server");

    MqttServerOptions serverOptions;
    serverOptions.brokerUri = options.broker;
    serverOptions.clientId = "sharepanel-density-server";
    serverOptions.topic = options.topic;
    serverOptions.qos = static_cast<std::uint8_t>(options.qos);
    serverOptions.maxInFlight = static_cast<std::uint16_t>(options.maxInFlight);
    serverOptions.ackTimeoutMs = options.ackTimeoutMs;
    serverOptions.persistDirectory = options.persistDirectory + "-server";

    MqttServerHandle server;
    auto serverResult = SharePanelSdk::startMqttServer(serverOptions, &server);
    if (!serverResult.ok()) {
        std::cerr << "start mqtt server endpoint failed: "
                  << serverResult.message << std::endl;
        return 2;
    }

    std::atomic<int> received{0};
    std::atomic<std::uint64_t> latencySumUs{0};
    server.setDataHandler([&](const sc::Bytes& payload) {
        if (payload.size() >= 8) {
            const auto sentUs = readLe64(payload.data());
            const auto receiveUs = nowUs();
            latencySumUs.fetch_add(receiveUs >= sentUs ? receiveUs - sentUs : 0);
        }
        received.fetch_add(1);
    });

    MqttClientOptions clientOptions;
    clientOptions.brokerUri = options.broker;
    clientOptions.clientId = "sharepanel-density-client";
    clientOptions.topic = options.topic;
    clientOptions.qos = static_cast<std::uint8_t>(options.qos);
    clientOptions.maxInFlight = static_cast<std::uint16_t>(options.maxInFlight);
    clientOptions.maxQueuedPublishes =
        static_cast<std::size_t>(options.maxQueuedPublishes);
    clientOptions.ackTimeoutMs = options.ackTimeoutMs;
    clientOptions.persistDirectory = options.persistDirectory + "-client";

    MqttClientHandle client;
    auto clientResult = SharePanelSdk::connectMqttClient(clientOptions, &client);
    if (!clientResult.ok()) {
        std::cerr << "connect mqtt client failed: " << clientResult.message
                  << std::endl;
        return 3;
    }

    QElapsedTimer timer;
    int sent = 0;
    int failed = 0;

    auto publishOne = [&]() {
        sc::Bytes payload(static_cast<std::size_t>(options.payloadBytes), 0x5A);
        writeLe64(payload.data(), nowUs());
        const auto result = client.publish(payload);
        if (result.ok()) {
            ++sent;
        } else {
            ++failed;
        }
    };

    auto finish = [&]() {
        const auto elapsedMs = std::max<qint64>(1, timer.elapsed());
        const auto serverStats = server.stats();
        const auto clientStats = client.stats();
        const auto receivedCount = received.load();
        const auto lost = std::max(0, sent - receivedCount);
        const auto avgLatencyUs = receivedCount == 0
                                      ? 0.0
                                      : static_cast<double>(
                                            latencySumUs.load()) /
                                            static_cast<double>(receivedCount);

        std::cout << "broker=" << options.broker << std::endl;
        std::cout << "topic=" << options.topic << std::endl;
        std::cout << "payloadBytes=" << options.payloadBytes << std::endl;
        std::cout << "elapsedMs=" << elapsedMs << std::endl;
        std::cout << "sent=" << sent << " failed=" << failed
                  << " received=" << receivedCount << " lost=" << lost
                  << std::endl;
        std::cout << "sendRatePerSec="
                  << static_cast<double>(sent) * 1000.0 /
                         static_cast<double>(elapsedMs)
                  << std::endl;
        std::cout << "receiveRatePerSec="
                  << static_cast<double>(receivedCount) * 1000.0 /
                         static_cast<double>(elapsedMs)
                  << std::endl;
        std::cout << "deliveryRate="
                  << (sent == 0
                          ? 0.0
                          : static_cast<double>(receivedCount) * 100.0 /
                                static_cast<double>(sent))
                  << "%" << std::endl;
        std::cout << "avgLatencyUs=" << avgLatencyUs << std::endl;
        std::cout << "qos=" << options.qos
                  << " clientAccepted=" << clientStats.accepted
                  << " clientAcked=" << clientStats.acked
                  << " clientRetransmitted=" << clientStats.retransmitted
                  << " clientRateLimited=" << clientStats.rateLimited
                  << " clientPersisted=" << clientStats.persisted
                  << " clientInFlight=" << clientStats.inFlight
                  << " clientQueued=" << clientStats.queued << std::endl;
        std::cout << "clientPublished=" << clientStats.published
                  << " clientPublishBytes=" << clientStats.publishBytes
                  << " serverReceived=" << serverStats.received
                  << " serverReceiveBytes=" << serverStats.receiveBytes
                  << " decodeFailures=" << serverStats.decodeFailures
                  << std::endl;
        std::cout << "clientHealthy=" << (clientStats.healthy ? "true" : "false")
                  << " serverHealthy="
                  << (serverStats.healthy ? "true" : "false") << std::endl;

        client.close();
        server.close();
        app.quit();
    };

    timer.start();
    if (options.intervalMs == 0) {
        QTimer::singleShot(50, [&]() {
            for (int i = 0; i < options.count; ++i) {
                publishOne();
            }
            QTimer::singleShot(options.drainMs, finish);
        });
    } else {
        QTimer* timerPtr = new QTimer(&app);
        timerPtr->setTimerType(Qt::PreciseTimer);
        QObject::connect(timerPtr, &QTimer::timeout, [&]() {
            publishOne();
            if (sent + failed >= options.count) {
                timerPtr->stop();
                QTimer::singleShot(options.drainMs, finish);
            }
        });
        timerPtr->start(options.intervalMs);
    }

    return app.exec();
}
