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

#include "SharePanel/Net/TcpControlChannel.h"

namespace {

using namespace sc;

constexpr std::uint32_t kPayloadMagic = 0x544c4442u; // "BDLT"

struct Options {
    int clients = 35;
    std::size_t payloadBytes = 512;
    int intervalUs = 1000;
    int durationMs = 3000;
    int drainMs = 1500;
    std::uint16_t port = 19201;
};

struct SharedState {
    std::unordered_set<std::uint64_t> sentKeys;
    std::mutex sentMutex;
    std::atomic<bool> startSending{false};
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

QByteArray makePayload(std::uint32_t clientId, std::uint64_t seq, std::size_t size) {
    constexpr std::size_t kHeaderSize = 24;
    QByteArray out(static_cast<qsizetype>(size > kHeaderSize ? size : kHeaderSize), '\0');
    auto* bytes = reinterpret_cast<std::uint8_t*>(out.data());

    writeLe32(bytes + 0, kPayloadMagic);
    writeLe32(bytes + 4, clientId);
    writeLe64(bytes + 8, seq);

    for (std::size_t i = kHeaderSize; i < static_cast<std::size_t>(out.size()); ++i) {
        bytes[i] = static_cast<std::uint8_t>(((i + seq * 31 + clientId) * 17) & 0xFFu);
    }

    writeLe64(bytes + 16, fnv1a(bytes, static_cast<std::size_t>(out.size())));
    return out;
}

bool parsePayload(const QByteArray& payload,
                  std::uint32_t& clientId,
                  std::uint64_t& seq) {
    constexpr std::size_t kHeaderSize = 24;
    if (payload.size() < static_cast<qsizetype>(kHeaderSize)) {
        return false;
    }

    const auto* bytes = reinterpret_cast<const std::uint8_t*>(payload.constData());
    if (readLe32(bytes + 0) != kPayloadMagic) {
        return false;
    }

    clientId = readLe32(bytes + 4);
    seq = readLe64(bytes + 8);
    const std::uint64_t expected = readLe64(bytes + 16);

    QByteArray withoutChecksum = payload;
    std::memset(withoutChecksum.data() + 16, 0, 8);
    return fnv1a(reinterpret_cast<const std::uint8_t*>(withoutChecksum.constData()),
                 static_cast<std::size_t>(withoutChecksum.size())) == expected;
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
        } else {
            throw std::runtime_error("unknown option " + key);
        }
    }
    if (options.clients < 1 ||
        options.clients > static_cast<int>(kMaxClientCount)) {
        throw std::runtime_error("clients must be in [1, " +
                                 std::to_string(kMaxClientCount) + "]");
    }
    if (options.payloadBytes < 24) {
        throw std::runtime_error("payload must be >= 24");
    }
    if (options.intervalUs < 1) {
        throw std::runtime_error("interval-us must be >= 1");
    }
    return options;
}

void waitForConnections(TcpServerChannel& server, int expected, int timeoutMs) {
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < timeoutMs && server.clientCount() < expected) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
    }
}

class ThreadedTcpClient final : public QThread {
public:
    ThreadedTcpClient(std::uint32_t id,
                      const Options& options,
                      SharedState& shared,
                      std::uint16_t port)
        : id_(id),
          options_(options),
          shared_(shared),
          port_(port) {}

    void run() override {
        TcpClientChannel channel;
        channel.setErrorHandler([this](const std::string&) { ++socketErrors; });
        channel.setRejectHandler([this](const std::string& reason) {
            rejectionReason = reason;
            ++rejected;
            shared_.stopSending.store(true);
        });
        channel.setDataHandler([this](quint64, const QByteArray& payload) {
            std::uint32_t sourceId = 0;
            std::uint64_t appSeq = 0;
            if (!parsePayload(payload, sourceId, appSeq)) {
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

            auto& lastSeq = lastSeqBySource[sourceId];
            if (lastSeq != 0 && appSeq <= lastSeq) {
                ++outOfOrder;
            }
            lastSeq = appSeq;

            ++received;
        });

        if (!channel.connectTo("127.0.0.1", port_)) {
            ++connectFailed;
            return;
        }
        connected.store(true);

        QTimer pacingTimer;
        pacingTimer.setTimerType(Qt::PreciseTimer);
        std::uint64_t nextSendUs = 0;
        std::uint64_t lastSendUs = 0;
        std::uint64_t seq = 1;

        QObject::connect(&pacingTimer, &QTimer::timeout, [&]() {
            if (!shared_.startSending.load() || shared_.stopSending.load()) {
                return;
            }

            const std::uint64_t sendUs = nowUs();
            if (shared_.durationUs != 0 &&
                sendUs >= shared_.startUs + shared_.durationUs) {
                shared_.stopSending.store(true);
                if (shared_.stopUs.load() == 0) {
                    shared_.stopUs.store(sendUs);
                }
                return;
            }
            if (nextSendUs == 0) {
                nextSendUs = sendUs + static_cast<std::uint64_t>(options_.intervalUs);
            }
            if (sendUs < nextSendUs) {
                return;
            }

            const auto key = appKey(id_, seq);
            const bool sentOk = channel.send(makePayload(id_, seq, options_.payloadBytes));
            if (sentOk) {
                {
                    std::lock_guard<std::mutex> lock(shared_.sentMutex);
                    shared_.sentKeys.insert(key);
                }
                ++sent;
                if (lastSendUs != 0) {
                    intervalsUs.push_back(sendUs - lastSendUs);
                }
                lastSendUs = sendUs;
                ++seq;
            } else {
                ++sendFailed;
            }

            nextSendUs += static_cast<std::uint64_t>(options_.intervalUs);
            if (nextSendUs <= sendUs) {
                nextSendUs = sendUs + static_cast<std::uint64_t>(options_.intervalUs);
            }
        });

        pacingTimer.start(1);
        exec();
        channel.close();
    }

    std::uint32_t id = 0;
    std::atomic<bool> connected{false};
    std::atomic<std::uint64_t> connectFailed{0};
    std::atomic<std::uint64_t> rejected{0};
    std::string rejectionReason;
    std::atomic<std::uint64_t> socketErrors{0};
    std::atomic<std::uint64_t> sent{0};
    std::atomic<std::uint64_t> sendFailed{0};
    std::atomic<std::uint64_t> received{0};
    std::atomic<std::uint64_t> duplicate{0};
    std::atomic<std::uint64_t> corrupt{0};
    std::atomic<std::uint64_t> outOfOrder{0};
    std::vector<std::uint64_t> intervalsUs;
    std::unordered_map<std::uint64_t, int> receivedByKey;
    std::unordered_map<std::uint32_t, std::uint64_t> lastSeqBySource;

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

    TcpServerChannel server;
    std::atomic<std::uint64_t> serverErrors{0};
    server.setErrorHandler([&serverErrors](const std::string&) { ++serverErrors; });
    server.setDataHandler([&server](quint64, const QByteArray& payload) {
        server.broadcast(payload);
    });

    if (!server.start(options.port)) {
        std::cerr << "tcp server start failed" << std::endl;
        return 3;
    }

    SharedState shared;
    shared.durationUs = static_cast<std::uint64_t>(options.durationMs) * 1000ull;
    std::vector<std::unique_ptr<ThreadedTcpClient>> clients;
    clients.reserve(static_cast<std::size_t>(options.clients));

    for (int i = 0; i < options.clients; ++i) {
        auto client = std::make_unique<ThreadedTcpClient>(
            static_cast<std::uint32_t>(100 + i), options, shared, options.port);
        client->start();
        clients.push_back(std::move(client));
    }

    waitForConnections(server, options.clients, 1000);
    const int connectedAtStart = server.clientCount();
    shared.startUs = nowUs();
    shared.startSending.store(true);

    QTimer::singleShot(options.durationMs, [&]() {
        shared.stopSending.store(true);
        if (shared.stopUs.load() == 0) {
            shared.stopUs.store(nowUs());
        }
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

    std::uint64_t totalConnectFailed = 0;
    std::uint64_t totalRejected = 0;
    std::uint64_t totalSocketErrors = 0;
    std::uint64_t totalSent = 0;
    std::uint64_t totalSendFailed = 0;
    std::uint64_t totalReceived = 0;
    std::uint64_t totalDuplicate = 0;
    std::uint64_t totalCorrupt = 0;
    std::uint64_t totalOutOfOrder = 0;
    std::uint64_t totalConnected = 0;
    std::vector<std::uint64_t> allIntervals;
    std::unordered_map<std::uint64_t, int> firstReceptionClients;

    for (const auto& client : clients) {
        totalConnectFailed += client->connectFailed.load();
        totalRejected += client->rejected.load();
        totalSocketErrors += client->socketErrors.load();
        totalSent += client->sent.load();
        totalSendFailed += client->sendFailed.load();
        totalReceived += client->received.load();
        totalDuplicate += client->duplicate.load();
        totalCorrupt += client->corrupt.load();
        totalOutOfOrder += client->outOfOrder.load();
        if (client->connected.load()) {
            ++totalConnected;
        }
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
    std::cout << "mode=tcp_server_fanout\n";
    std::cout << "framing=4byte_be_length\n";
    std::cout << "clients=" << options.clients << '\n';
    std::cout << "server_clients_at_start=" << connectedAtStart << '\n';
    std::cout << "server_clients_at_end=" << server.clientCount() << '\n';
    std::cout << "connected_clients=" << totalConnected << '\n';
    std::cout << "clients_rejected=" << totalRejected << '\n';
    std::cout << "server_rejected_connections=" << server.rejectedConnectionCount() << '\n';
    std::cout << "server_slow_client_disconnects=" << server.slowClientDisconnectCount() << '\n';
    std::cout << "server_pending_write_bytes=" << server.pendingWriteBytes() << '\n';
    std::cout << "payload_bytes=" << options.payloadBytes << '\n';
    std::cout << "configured_interval_us=" << options.intervalUs << '\n';
    std::cout << "configured_duration_ms=" << options.durationMs << '\n';
    std::cout << "actual_duration_ms=" << durationSec * 1000.0 << '\n';
    std::cout << "connect_failed=" << totalConnectFailed << '\n';
    std::cout << "client_socket_errors=" << totalSocketErrors << '\n';
    std::cout << "server_errors=" << serverErrors.load() << '\n';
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
