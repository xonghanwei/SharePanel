#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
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
    std::string url = "ws://127.0.0.1:19010";
    std::string topic = "sharepanel/ws/density";
    int clients = 35;
    int count = 20;
    int intervalMs = 25;
    int payloadBytes = 256;
    int drainMs = 5000;
};

Options parseOptions(int argc, char** argv) {
    Options options;
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::string key = argv[i];
        const std::string value = argv[i + 1];
        if (key == "--url") {
            options.url = value;
        } else if (key == "--topic") {
            options.topic = value;
        } else if (key == "--clients") {
            options.clients = std::stoi(value);
        } else if (key == "--count") {
            options.count = std::stoi(value);
        } else if (key == "--interval-ms") {
            options.intervalMs = std::stoi(value);
        } else if (key == "--payload-bytes") {
            options.payloadBytes = std::stoi(value);
        } else if (key == "--drain-ms") {
            options.drainMs = std::stoi(value);
        } else {
            throw std::runtime_error("unknown option " + key);
        }
    }
    options.clients = std::max(1, options.clients);
    options.count = std::max(1, options.count);
    options.intervalMs = std::max(1, options.intervalMs);
    options.payloadBytes = std::max(8, options.payloadBytes);
    options.drainMs = std::max(500, options.drainMs);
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

    WebSocketServerOptions serverOptions;
    serverOptions.url = options.url;
    serverOptions.topic = options.topic;
    serverOptions.maxClients = static_cast<std::size_t>(options.clients);
    serverOptions.timeoutMs = 5000;

    WebSocketServerHandle server;
    auto serverResult = SharePanelSdk::startWebSocketServer(serverOptions,
                                                             &server);
    if (!serverResult.ok()) {
        std::cerr << "start websocket server failed: " << serverResult.message
                  << std::endl;
        return 2;
    }

    std::atomic<int> serverReceived{0};
    server.setDataHandler([&](const sc::Bytes&) { ++serverReceived; });

    std::vector<WebSocketClientHandle> clients;
    std::vector<int> receivedPerClient(static_cast<std::size_t>(options.clients),
                                       0);
    std::atomic<std::uint64_t> latencySumUs{0};
    std::atomic<int> totalReceived{0};

    clients.reserve(static_cast<std::size_t>(options.clients));
    for (int i = 0; i < options.clients; ++i) {
        WebSocketClientOptions clientOptions;
        clientOptions.url = options.url;
        clientOptions.topic = options.topic;
        clientOptions.subscribeTopic = options.topic;
        clientOptions.timeoutMs = 5000;

        WebSocketClientHandle client;
        auto result = SharePanelSdk::connectWebSocketClient(clientOptions,
                                                             &client);
        if (!result.ok()) {
            std::cerr << "connect websocket client " << i << " failed: "
                      << result.message << std::endl;
            return 3;
        }
        const auto index = static_cast<std::size_t>(i);
        client.setDataHandler([&, index](const sc::Bytes& payload) {
            ++receivedPerClient[index];
            ++totalReceived;
            if (payload.size() >= 8) {
                const auto sentUs = readLe64(payload.data());
                const auto receiveUs = nowUs();
                latencySumUs.fetch_add(receiveUs >= sentUs ? receiveUs - sentUs
                                                            : 0);
            }
        });
        clients.push_back(client);
    }

    const int totalToSend = options.clients * options.count;
    int sent = 0;
    int failed = 0;
    int tick = 0;
    bool stopped = false;
    QElapsedTimer timer;
    QElapsedTimer sendPhase;
    qint64 sendPhaseMs = 0;

    auto publishTick = [&]() {
        for (int clientIndex = 0; clientIndex < options.clients; ++clientIndex) {
            sc::Bytes payload(static_cast<std::size_t>(options.payloadBytes),
                              0xA5);
            writeLe64(payload.data(), nowUs());
            const auto result = clients[static_cast<std::size_t>(clientIndex)]
                                    .publish(payload);
            if (result.ok()) {
                ++sent;
            } else {
                ++failed;
            }
        }
        ++tick;
    };

    std::function<void()> scheduleTick;
    scheduleTick = [&]() {
        if (stopped || tick >= options.count) {
            return;
        }
        const qint64 targetMs = static_cast<qint64>(tick) * options.intervalMs;
        const qint64 delayMs = std::max<qint64>(0, targetMs - sendPhase.elapsed());
        QTimer::singleShot(static_cast<int>(delayMs), [&]() {
            if (stopped) {
                return;
            }
            publishTick();
            if (tick >= options.count) {
                sendPhaseMs = sendPhase.elapsed();
                return;
            }
            scheduleTick();
        });
    };

    auto finish = [&]() {
        stopped = true;
        const auto elapsedMs = std::max<qint64>(1, timer.elapsed());
        const auto serverStats = server.stats();
        const auto clientStats = clients.front().stats();
        const int received = totalReceived.load();
        const int minReceived = *std::min_element(receivedPerClient.begin(),
                                                  receivedPerClient.end());
        const int maxReceived = *std::max_element(receivedPerClient.begin(),
                                                  receivedPerClient.end());
        const auto latencyUs = received == 0
                                   ? 0.0
                                   : static_cast<double>(latencySumUs.load()) /
                                         static_cast<double>(received);

        std::cout << "url=" << options.url << std::endl;
        std::cout << "topic=" << options.topic << std::endl;
        std::cout << "clients=" << options.clients
                  << " countPerClient=" << options.count
                  << " intervalMs=" << options.intervalMs
                  << " payloadBytes=" << options.payloadBytes << std::endl;
        std::cout << "elapsedMs=" << elapsedMs
                  << " sendPhaseMs=" << sendPhaseMs
                  << " actualIntervalMs="
                  << (options.count > 1
                          ? static_cast<double>(sendPhaseMs) /
                                static_cast<double>(options.count - 1)
                          : static_cast<double>(options.intervalMs))
                  << std::endl;
        std::cout << "sent=" << sent << " failed=" << failed
                  << " serverReceived=" << serverReceived.load()
                  << " totalReceived=" << received << std::endl;
        const int expectedReceived = sent * options.clients;
        std::cout << "expectedReceived=" << expectedReceived
                  << " deliveryRate="
                  << (expectedReceived == 0
                          ? 0.0
                          : static_cast<double>(received) * 100.0 /
                                static_cast<double>(expectedReceived))
                  << "%" << std::endl;
        std::cout << "receivedPerClientMin=" << minReceived
                  << " receivedPerClientMax=" << maxReceived << std::endl;
        std::cout << "sendRatePerSec="
                  << static_cast<double>(sent) * 1000.0 /
                         static_cast<double>(elapsedMs)
                  << " receiveRatePerSec="
                  << static_cast<double>(received) * 1000.0 /
                         static_cast<double>(elapsedMs)
                  << std::endl;
        std::cout << "avgLatencyUs=" << latencyUs << std::endl;
        std::cout << "serverClients=" << server.clientCount()
                  << " serverAccepted=" << serverStats.accepted
                  << " serverRejected=" << serverStats.rejected
                  << " serverPublished=" << serverStats.published
                  << " serverDecodeFailures=" << serverStats.decodeFailures
                  << " clientPublished=" << clientStats.published
                  << " clientStatsReceived=" << clientStats.received
                  << " clientDecodeFailures=" << clientStats.decodeFailures
                  << " clientHealthy="
                  << (clientStats.healthy ? "true" : "false") << std::endl;

        for (auto& client : clients) {
            client.close();
        }
        server.close();
        app.quit();
    };

    timer.start();
    QTimer::singleShot(50, [&]() {
        sendPhase.start();
        scheduleTick();
    });
    QTimer::singleShot(50 + options.count * options.intervalMs +
                           options.drainMs,
                       finish);

    return app.exec();
}
