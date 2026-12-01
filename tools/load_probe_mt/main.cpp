#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QThread>
#include <QTimer>

#include "SharePanel/Net/LocalClient.h"
#include "SharePanel/Net/LocalServer.h"

namespace {

using namespace sc;

constexpr std::uint32_t kPayloadMagic = 0x544c4442u; // "BDLT"

struct Options {
    int clients = static_cast<int>(LocalServer::kMaxClientCount);
    std::size_t payloadBytes = 512;
    int intervalUs = 1000;
    int ioShards = 8;
    int durationMs = 3000;
    int drainMs = 1500;
    std::uint16_t port = 19101;
    bool heartbeatEnabled = false;
    int heartbeatIntervalMs = static_cast<int>(kDefaultHeartbeatIntervalMs);
    int heartbeatTimeoutMultiplier = 3;
    int businessWindowMs = 1000;
    int heartbeatIdleMs = static_cast<int>(kDefaultHeartbeatIntervalMs) + 5000;
};

struct SharedState {
    std::unordered_set<std::uint64_t> sentKeys;
    std::mutex sentMutex;
    std::atomic<bool> stopSending{false};
    std::atomic<std::uint64_t> unexpected{0};
    std::uint64_t startUs = 0;
    std::uint64_t durationUs = 0;
    std::atomic<std::uint64_t> stopUs{0};
};

std::uint64_t nowUs() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
}

void writeLe32(std::uint8_t* dst, std::uint32_t value) {
    for (int i = 0; i < 4; ++i) {
        dst[i] = static_cast<std::uint8_t>((value >> (i * 8)) & 0xFFu);
    }
}

void writeLe64(std::uint8_t* dst, std::uint64_t value) {
    for (int i = 0; i < 8; ++i) {
        dst[i] = static_cast<std::uint8_t>((value >> (i * 8)) & 0xFFu);
    }
}

std::uint32_t readLe32(const std::uint8_t* src) {
    std::uint32_t value = 0;
    for (int i = 0; i < 4; ++i) {
        value |= static_cast<std::uint32_t>(src[i]) << (i * 8);
    }
    return value;
}

std::uint64_t readLe64(const std::uint8_t* src) {
    std::uint64_t value = 0;
    for (int i = 0; i < 8; ++i) {
        value |= static_cast<std::uint64_t>(src[i]) << (i * 8);
    }
    return value;
}

std::uint64_t fnv1a(const std::uint8_t* data, std::size_t size) {
    std::uint64_t hash = 1469598103934665603ull;
    for (std::size_t i = 0; i < size; ++i) {
        hash ^= data[i];
        hash *= 1099511628211ull;
    }
    return hash;
}

Bytes makePayload(std::uint32_t clientId, std::uint64_t seq, std::size_t size) {
    constexpr std::size_t kHeaderSize = 24;
    Bytes payload(size > kHeaderSize ? size : kHeaderSize, 0);

    writeLe32(payload.data() + 0, kPayloadMagic);
    writeLe32(payload.data() + 4, clientId);
    writeLe64(payload.data() + 8, seq);

    for (std::size_t i = kHeaderSize; i < payload.size(); ++i) {
        payload[i] = static_cast<std::uint8_t>(((i + seq * 31 + clientId) * 17) & 0xFFu);
    }

    writeLe64(payload.data() + 16, fnv1a(payload.data(), payload.size()));
    return payload;
}

bool parsePayload(const Bytes& payload,
                  std::uint32_t& clientId,
                  std::uint64_t& seq) {
    constexpr std::size_t kHeaderSize = 24;
    if (payload.size() < kHeaderSize ||
        readLe32(payload.data() + 0) != kPayloadMagic) {
        return false;
    }

    clientId = readLe32(payload.data() + 4);
    seq = readLe64(payload.data() + 8);
    const std::uint64_t expected = readLe64(payload.data() + 16);

    Bytes withoutChecksum = payload;
    std::memset(withoutChecksum.data() + 16, 0, 8);
    return fnv1a(withoutChecksum.data(), withoutChecksum.size()) == expected;
}

std::uint64_t appKey(std::uint32_t clientId, std::uint64_t seq) {
    return (static_cast<std::uint64_t>(clientId) << 32) | (seq & 0xFFFFFFFFull);
}

Options parseOptions(int argc, char** argv) {
    Options options;
    for (int i = 1; i < argc; ++i) {
        const std::string key = argv[i];
        if (i + 1 >= argc) {
            throw std::runtime_error("missing value for " + key);
        }
        const std::string value = argv[++i];
        if (key == "--clients") {
            options.clients = std::stoi(value);
        } else if (key == "--payload") {
            options.payloadBytes = static_cast<std::size_t>(std::stoul(value));
        } else if (key == "--interval-us") {
            options.intervalUs = std::stoi(value);
        } else if (key == "--duration-ms") {
            options.durationMs = std::stoi(value);
        } else if (key == "--drain-ms") {
            options.drainMs = std::stoi(value);
        } else if (key == "--port") {
            options.port = static_cast<std::uint16_t>(std::stoul(value));
        } else if (key == "--io-shards") {
            options.ioShards = std::stoi(value);
        } else if (key == "--heartbeat") {
            options.heartbeatEnabled = std::stoi(value) != 0;
        } else if (key == "--heartbeat-interval-ms") {
            options.heartbeatIntervalMs = std::stoi(value);
        } else if (key == "--heartbeat-timeout-multiplier") {
            options.heartbeatTimeoutMultiplier = std::stoi(value);
        } else if (key == "--business-window-ms") {
            options.businessWindowMs = std::stoi(value);
        } else if (key == "--heartbeat-idle-ms") {
            options.heartbeatIdleMs = std::stoi(value);
        } else {
            throw std::runtime_error("unknown option " + key);
        }
    }
    if (options.clients < 1 ||
        options.clients > static_cast<int>(LocalServer::kMaxClientCount)) {
        throw std::runtime_error("clients must be in [1, " +
                                 std::to_string(LocalServer::kMaxClientCount) + "]");
    }
    if (options.heartbeatIdleMs > 0 || options.businessWindowMs > 0) {
        options.heartbeatEnabled = true;
    }
    if (options.heartbeatIntervalMs <
        static_cast<int>(kMinHeartbeatIntervalMs)) {
        options.heartbeatIntervalMs =
            static_cast<int>(kMinHeartbeatIntervalMs);
    }
    if (options.heartbeatTimeoutMultiplier < 1) {
        options.heartbeatTimeoutMultiplier = 1;
    }
    if (options.heartbeatEnabled && options.heartbeatIdleMs <= 0) {
        options.heartbeatIdleMs = options.heartbeatIntervalMs + 5000;
    }
    if (options.heartbeatEnabled &&
        options.heartbeatIdleMs < options.heartbeatIntervalMs) {
        options.heartbeatIdleMs = options.heartbeatIntervalMs + 5000;
    }
    if (options.heartbeatEnabled && options.businessWindowMs <= 0) {
        options.businessWindowMs = 1000;
    }
    return options;
}

void waitForRegistration(int ms) {
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < ms) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
    }
}

class ThreadedClient final : public QThread {
public:
    ThreadedClient(std::uint32_t id,
                   const Options& options,
                   SharedState& shared,
                   std::uint16_t port)
        : id_(id),
          options_(options),
          shared_(shared),
          port_(port) {}

    void run() override {
        LocalClient client(id_);

        if (options_.heartbeatEnabled) {
            LocalClient::HeartbeatOptions heartbeat;
            heartbeat.enabled = true;
            heartbeat.intervalMs =
                static_cast<std::uint32_t>(options_.heartbeatIntervalMs);
            heartbeat.timeoutMultiplier = static_cast<std::uint32_t>(
                options_.heartbeatTimeoutMultiplier);
            heartbeat.payload = Bytes{'H', 'B'};
            Bytes idBytes(4);
            writeLe32(idBytes.data(), id_);
            heartbeat.payload.insert(heartbeat.payload.end(), idBytes.begin(),
                                     idBytes.end());
            heartbeat.replySuffix = Bytes{'!', '!'};
            client.setHeartbeatOptions(heartbeat);
            client.setHeartbeatHandler(
                [this](LocalClient::HeartbeatStatus status,
                       const Bytes&,
                       std::uint64_t rttUs,
                       std::uint32_t missed) {
                    if (status == LocalClient::HeartbeatStatus::Reply) {
                        ++heartbeatReplies;
                        heartbeatRttSum.fetch_add(rttUs);
                    } else {
                        ++heartbeatTimeouts;
                    }
                    std::uint32_t previous = maxMissedHeartbeats.load();
                    if (missed > previous) {
                        maxMissedHeartbeats.compare_exchange_strong(previous,
                                                                    missed);
                    }
                });
        }

        client.setMessageHandler([this](const Message& message) {
            const auto& sections = message.businessPayload.sections;
            if (sections.empty()) {
                ++corrupt;
                return;
            }

            std::uint32_t sourceId = 0;
            std::uint64_t appSeq = 0;
            if (!parsePayload(sections.front().value, sourceId, appSeq)) {
                ++corrupt;
                return;
            }

            const auto key = appKey(sourceId, appSeq);
            {
                std::lock_guard<std::mutex> lock(shared_.sentMutex);
                if (shared_.sentKeys.find(key) == shared_.sentKeys.end()) {
                    ++shared_.unexpected;
                }
            }

            auto& count = receivedByKey[key];
            ++count;
            if (count > 1) {
                ++duplicate;
            }

            ++received;
            if (lastServerSeq != 0 && message.header.seq <= lastServerSeq) {
                ++outOfOrder;
            }
            lastServerSeq = message.header.seq;
        });

        client.start(0);
        client.connectToServer("127.0.0.1", port_);

        QTimer pacingTimer;
        pacingTimer.setTimerType(Qt::PreciseTimer);
        std::uint64_t lastSendUs = 0;
        std::uint64_t nextSendUs = nowUs() +
                                   static_cast<std::uint64_t>(options_.intervalUs);
        const std::uint64_t businessWindowUs =
            options_.heartbeatEnabled
                ? static_cast<std::uint64_t>(options_.businessWindowMs) * 1000ull
                : 0;
        const std::uint64_t heartbeatIdleUs =
            options_.heartbeatEnabled
                ? static_cast<std::uint64_t>(options_.heartbeatIdleMs) * 1000ull
                : 0;
        const std::uint64_t cycleUs = businessWindowUs + heartbeatIdleUs;

        QObject::connect(&pacingTimer, &QTimer::timeout, [&]() {
            if (shared_.stopSending.load()) {
                return;
            }

            const std::uint64_t sendUs = nowUs();
            if (shared_.durationUs != 0 &&
                sendUs >= shared_.startUs + shared_.durationUs) {
                shared_.stopSending.store(true);
                shared_.stopUs.store(sendUs);
                return;
            }
            if (cycleUs != 0) {
                const std::uint64_t elapsedUs =
                    sendUs >= shared_.startUs ? sendUs - shared_.startUs : 0;
                if ((elapsedUs % cycleUs) >= businessWindowUs) {
                    nextSendUs =
                        sendUs + static_cast<std::uint64_t>(options_.intervalUs);
                    return;
                }
            }
            if (sendUs < nextSendUs) {
                return;
            }

            const auto key = appKey(id_, nextSeq);
            const auto payload = makePayload(id_, nextSeq, options_.payloadBytes);
            if (client.send(payload, DeliveryMode::Unicast,
                            0, 0, 0, QosLevel::AckNack, 4)) {
                {
                    std::lock_guard<std::mutex> lock(shared_.sentMutex);
                    shared_.sentKeys.insert(key);
                }
                ++sent;
                ++nextSeq;
                if (lastSendUs != 0) {
                    intervalsUs.push_back(sendUs - lastSendUs);
                }
                lastSendUs = sendUs;
                nextSendUs += static_cast<std::uint64_t>(options_.intervalUs);
                if (nextSendUs <= sendUs) {
                    nextSendUs = sendUs +
                                 static_cast<std::uint64_t>(options_.intervalUs);
                }
            } else {
                ++sendFailed;
            }
        });

        pacingTimer.start(1);
        exec();
    }

    std::uint32_t id = 0;
    std::atomic<std::uint64_t> nextSeq{1};
    std::atomic<std::uint64_t> sent{0};
    std::atomic<std::uint64_t> sendFailed{0};
    std::atomic<std::uint64_t> received{0};
    std::atomic<std::uint64_t> duplicate{0};
    std::atomic<std::uint64_t> corrupt{0};
    std::atomic<std::uint64_t> outOfOrder{0};
    std::atomic<std::uint64_t> heartbeatReplies{0};
    std::atomic<std::uint64_t> heartbeatTimeouts{0};
    std::atomic<std::uint64_t> heartbeatRttSum{0};
    std::atomic<std::uint32_t> maxMissedHeartbeats{0};
    std::uint64_t lastServerSeq = 0;
    std::vector<std::uint64_t> intervalsUs;
    std::unordered_map<std::uint64_t, int> receivedByKey;

private:
    std::uint32_t id_;
    Options options_;
    SharedState& shared_;
    std::uint16_t port_;
};

double percentile(std::vector<std::uint64_t> values, double fraction) {
    if (values.empty()) {
        return 0.0;
    }
    std::sort(values.begin(), values.end());
    const auto index = static_cast<std::size_t>(values.size() * fraction);
    return static_cast<double>(values[std::min(index, values.size() - 1)]);
}

} // namespace

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);

    Options options;
    try {
        options = parseOptions(argc, argv);
    } catch (const std::exception& error) {
        std::cerr << "option error: " << error.what() << std::endl;
        return 2;
    }

    LocalServer server(std::make_shared<ProtocolCodec>(),
                       static_cast<std::size_t>(std::max(1, options.ioShards)));
    if (!server.start(options.port)) {
        std::cerr << "server start failed" << std::endl;
        return 3;
    }

    SharedState shared;
    shared.startUs = nowUs();
    shared.durationUs = static_cast<std::uint64_t>(options.durationMs) * 1000ull;
    std::vector<std::unique_ptr<ThreadedClient>> clients;
    clients.reserve(static_cast<std::size_t>(options.clients));

    for (int i = 0; i < options.clients; ++i) {
        auto client = std::make_unique<ThreadedClient>(
            static_cast<std::uint32_t>(100 + i), options, shared, options.port);
        client->start();
        clients.push_back(std::move(client));
    }

    waitForRegistration(400);

    QTimer::singleShot(options.durationMs, [&]() {
        shared.stopSending.store(true);
        QTimer::singleShot(options.drainMs, [&]() {
            for (auto& client : clients) {
                client->quit();
            }
            for (auto& client : clients) {
                client->wait();
            }
            app.quit();
        });
    });

    app.exec();

    std::uint64_t totalSent = 0;
    std::uint64_t totalSendFailed = 0;
    std::uint64_t totalReceived = 0;
    std::uint64_t totalDuplicate = 0;
    std::uint64_t totalCorrupt = 0;
    std::uint64_t totalOutOfOrder = 0;
    std::uint64_t totalHeartbeatReplies = 0;
    std::uint64_t totalHeartbeatTimeouts = 0;
    std::uint64_t totalHeartbeatRttSum = 0;
    std::uint32_t maxMissed = 0;
    std::vector<std::uint64_t> allIntervals;
    std::unordered_map<std::uint64_t, int> firstReceptionClients;

    for (const auto& client : clients) {
        totalSent += client->sent.load();
        totalSendFailed += client->sendFailed.load();
        totalReceived += client->received.load();
        totalDuplicate += client->duplicate.load();
        totalCorrupt += client->corrupt.load();
        totalOutOfOrder += client->outOfOrder.load();
        totalHeartbeatReplies += client->heartbeatReplies.load();
        totalHeartbeatTimeouts += client->heartbeatTimeouts.load();
        totalHeartbeatRttSum += client->heartbeatRttSum.load();
        maxMissed = std::max(maxMissed, client->maxMissedHeartbeats.load());
        allIntervals.insert(allIntervals.end(),
                            client->intervalsUs.begin(),
                            client->intervalsUs.end());

        for (const auto& [key, count] : client->receivedByKey) {
            std::lock_guard<std::mutex> lock(shared.sentMutex);
            if (shared.sentKeys.find(key) != shared.sentKeys.end() && count > 0) {
                ++firstReceptionClients[key];
            }
        }
    }

    std::uint64_t deliveredToAll = 0;
    for (const auto& [key, count] : firstReceptionClients) {
        (void)key;
        if (count == options.clients) {
            ++deliveredToAll;
        }
    }

    const std::uint64_t actualStopUs =
        shared.stopUs.load() != 0 ? shared.stopUs.load() : nowUs();
    const double durationSec =
        static_cast<double>(actualStopUs - shared.startUs) / 1000000.0;
    const std::uint64_t expectedReceptions =
        totalSent * static_cast<std::uint64_t>(options.clients);
    const std::uint64_t firstValidReceptions =
        totalReceived - totalDuplicate - totalCorrupt;
    const std::uint64_t missingReceptions =
        expectedReceptions > firstValidReceptions
            ? expectedReceptions - firstValidReceptions
            : 0;

    double avgIntervalUs = 0.0;
    if (!allIntervals.empty()) {
        std::uint64_t sum = 0;
        for (auto value : allIntervals) {
            sum += value;
        }
        avgIntervalUs = static_cast<double>(sum) / static_cast<double>(allIntervals.size());
    }

    auto ratio = [](std::uint64_t numerator, std::uint64_t denominator) {
        return denominator == 0
                   ? 0.0
                   : static_cast<double>(numerator) / static_cast<double>(denominator);
    };

    std::cout << std::fixed << std::setprecision(3);
    std::cout << "mode=threadpool_pacing\n";
    std::cout << "clients=" << options.clients << '\n';
    std::cout << "server_clients=" << server.clientCount() << '\n';
    std::cout << "io_shards=" << options.ioShards << '\n';
    std::cout << "payload_bytes=" << options.payloadBytes << '\n';
    std::cout << "configured_interval_us=" << options.intervalUs << '\n';
    std::cout << "configured_duration_ms=" << options.durationMs << '\n';
    std::cout << "actual_duration_ms=" << durationSec * 1000.0 << '\n';
    std::cout << "sent=" << totalSent << '\n';
    std::cout << "send_failed=" << totalSendFailed << '\n';
    std::cout << "avg_send_interval_us=" << avgIntervalUs << '\n';
    std::cout << "p95_send_interval_us=" << percentile(allIntervals, 0.95) << '\n';
    std::cout << "p99_send_interval_us=" << percentile(allIntervals, 0.99) << '\n';
    std::cout << "max_send_interval_us="
              << (allIntervals.empty()
                      ? 0
                      : *std::max_element(allIntervals.begin(), allIntervals.end()))
              << '\n';
    std::cout << "expected_receptions=" << expectedReceptions << '\n';
    std::cout << "received=" << totalReceived << '\n';
    std::cout << "first_valid_receptions=" << firstValidReceptions << '\n';
    std::cout << "delivered_to_all=" << deliveredToAll << '\n';
    std::cout << "missing_receptions=" << missingReceptions << '\n';
    std::cout << "duplicates=" << totalDuplicate << '\n';
    std::cout << "corrupt=" << totalCorrupt << '\n';
    std::cout << "unexpected=" << shared.unexpected.load() << '\n';
    std::cout << "out_of_order=" << totalOutOfOrder << '\n';
    std::cout << "heartbeat_enabled=" << (options.heartbeatEnabled ? 1 : 0) << '\n';
    std::cout << "heartbeat_interval_ms=" << options.heartbeatIntervalMs << '\n';
    std::cout << "business_window_ms=" << options.businessWindowMs << '\n';
    std::cout << "heartbeat_idle_ms=" << options.heartbeatIdleMs << '\n';
    std::cout << "heartbeat_replies=" << totalHeartbeatReplies << '\n';
    std::cout << "heartbeat_timeouts=" << totalHeartbeatTimeouts << '\n';
    std::cout << "heartbeat_avg_rtt_us="
              << (totalHeartbeatReplies == 0
                      ? 0.0
                      : static_cast<double>(totalHeartbeatRttSum) /
                            static_cast<double>(totalHeartbeatReplies))
              << '\n';
    std::cout << "heartbeat_max_missed=" << maxMissed << '\n';
    std::cout << "delivery_rate=" << ratio(deliveredToAll, totalSent) << '\n';
    std::cout << "reception_rate=" << ratio(firstValidReceptions, expectedReceptions) << '\n';
    std::cout << "loss_rate=" << ratio(missingReceptions, expectedReceptions) << '\n';
    std::cout << "duplicate_rate=" << ratio(totalDuplicate, expectedReceptions) << '\n';
    std::cout << "corruption_rate=" << ratio(totalCorrupt, expectedReceptions) << '\n';
    std::cout << "out_of_order_rate=" << ratio(totalOutOfOrder, firstValidReceptions) << '\n';
    std::cout << "attempted_msg_per_sec=" << static_cast<double>(totalSent) / durationSec << '\n';
    std::cout << "delivered_msg_per_sec=" << static_cast<double>(deliveredToAll) / durationSec << '\n';
    std::cout << "payload_throughput_bytes_per_sec="
              << static_cast<double>(deliveredToAll * options.payloadBytes) / durationSec << '\n';
    return 0;
}
