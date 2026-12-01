#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QTimer>

#include "SharePanel/Core/BusinessPayloadCodec.h"
#include "SharePanel/Net/LocalClient.h"
#include "SharePanel/Net/LocalServer.h"

namespace {

using namespace sc;

constexpr std::uint32_t kPayloadMagic = 0x544c4441u; // "ADLT"

struct Options {
    int clients = static_cast<int>(LocalServer::kMaxClientCount);
    std::size_t payloadBytes = 512;
    int intervalUs = 1000;
    int ioShards = 8;
    int durationMs = 3000;
    int drainMs = 1200;
    std::uint16_t port = 19001;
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

    const std::uint64_t checksum = fnv1a(payload.data(), payload.size());
    writeLe64(payload.data() + 16, checksum);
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
        } else {
            throw std::runtime_error("unknown option " + key);
        }
    }
    if (options.clients < 1 ||
        options.clients > static_cast<int>(LocalServer::kMaxClientCount)) {
        throw std::runtime_error("clients must be in [1, " +
                                 std::to_string(LocalServer::kMaxClientCount) + "]");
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

struct ClientContext {
    std::uint32_t id = 0;
    std::unique_ptr<LocalClient> client;
    std::uint64_t nextSeq = 1;
    std::uint64_t sent = 0;
    std::uint64_t sendFailed = 0;
    std::uint64_t received = 0;
    std::uint64_t duplicate = 0;
    std::uint64_t corrupt = 0;
    std::uint64_t outOfOrder = 0;
    std::uint64_t lastServerSeq = 0;
    std::uint64_t lastSendUs = 0;
    std::uint64_t nextSendUs = 0;
    std::vector<std::uint64_t> intervalsUs;
    std::unordered_map<std::uint64_t, int> receivedByKey;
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

    std::vector<std::unique_ptr<ClientContext>> clients;
    clients.reserve(static_cast<std::size_t>(options.clients));

    std::unordered_set<std::uint64_t> sentKeys;
    std::uint64_t unexpectedReceives = 0;

    for (int i = 0; i < options.clients; ++i) {
        auto context = std::make_unique<ClientContext>();
        context->id = static_cast<std::uint32_t>(100 + i);
        context->client = std::make_unique<LocalClient>(context->id);

        context->client->setMessageHandler(
            [&clients, contextPtr = context.get(), &sentKeys, &unexpectedReceives](
                const Message& message) {
                const auto& sections = message.businessPayload.sections;
                if (sections.empty()) {
                    ++contextPtr->corrupt;
                    return;
                }

                std::uint32_t sourceId = 0;
                std::uint64_t appSeq = 0;
                if (!parsePayload(sections.front().value, sourceId, appSeq)) {
                    ++contextPtr->corrupt;
                    return;
                }

                const auto key = appKey(sourceId, appSeq);
                if (sentKeys.find(key) == sentKeys.end()) {
                    ++unexpectedReceives;
                }

                auto& count = contextPtr->receivedByKey[key];
                ++count;
                if (count > 1) {
                    ++contextPtr->duplicate;
                }

                ++contextPtr->received;
                if (contextPtr->lastServerSeq != 0 &&
                    message.header.seq <= contextPtr->lastServerSeq) {
                    ++contextPtr->outOfOrder;
                }
                contextPtr->lastServerSeq = message.header.seq;
            });

        context->client->start(0);
        context->client->connectToServer("127.0.0.1", options.port);
        clients.push_back(std::move(context));
    }

    waitForRegistration(300);

    const std::uint64_t startUs = nowUs();
    for (auto& context : clients) {
        context->nextSendUs = startUs + static_cast<std::uint64_t>(options.intervalUs);
    }

    QTimer sendTimer;
    sendTimer.setTimerType(Qt::PreciseTimer);
    QObject::connect(&sendTimer, &QTimer::timeout, [&]() {
        const std::uint64_t sendUs = nowUs();
        for (auto& context : clients) {
            int sentThisTick = 0;
            while (context->nextSendUs <= sendUs && sentThisTick < 64) {
                context->nextSendUs += static_cast<std::uint64_t>(options.intervalUs);
                ++sentThisTick;

                const auto key = appKey(context->id, context->nextSeq);
                const auto payload = makePayload(context->id, context->nextSeq,
                                                 options.payloadBytes);
                if (context->client->send(payload, DeliveryMode::Unicast,
                                          0, 0, 0, QosLevel::AckNack, 4)) {
                    sentKeys.insert(key);
                    ++context->sent;
                    ++context->nextSeq;

                    if (context->lastSendUs != 0) {
                        context->intervalsUs.push_back(sendUs - context->lastSendUs);
                    }
                    context->lastSendUs = sendUs;
                } else {
                    ++context->sendFailed;
                }
            }
        }
    });

    sendTimer.start(0);
    QTimer::singleShot(options.durationMs, [&]() {
        sendTimer.stop();
        QTimer::singleShot(options.drainMs, &app, &QCoreApplication::quit);
    });

    app.exec();

    std::uint64_t totalSent = 0;
    std::uint64_t totalSendFailed = 0;
    std::uint64_t totalReceived = 0;
    std::uint64_t totalDuplicate = 0;
    std::uint64_t totalCorrupt = 0;
    std::uint64_t totalOutOfOrder = 0;
    std::vector<std::uint64_t> allIntervals;

    std::unordered_map<std::uint64_t, int> firstReceptionClients;
    for (const auto& context : clients) {
        totalSent += context->sent;
        totalSendFailed += context->sendFailed;
        totalReceived += context->received;
        totalDuplicate += context->duplicate;
        totalCorrupt += context->corrupt;
        totalOutOfOrder += context->outOfOrder;
        allIntervals.insert(allIntervals.end(),
                            context->intervalsUs.begin(),
                            context->intervalsUs.end());

        for (const auto& [key, count] : context->receivedByKey) {
            if (sentKeys.find(key) != sentKeys.end() && count > 0) {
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

    const double durationSec = static_cast<double>(options.durationMs) / 1000.0;
    const std::uint64_t expectedReceptions = totalSent * static_cast<std::uint64_t>(options.clients);
    const std::uint64_t firstValidReceptions = totalReceived - totalDuplicate - totalCorrupt;
    const std::uint64_t missingReceptions =
        expectedReceptions > firstValidReceptions ? expectedReceptions - firstValidReceptions : 0;

    double avgIntervalUs = 0.0;
    if (!allIntervals.empty()) {
        std::uint64_t sum = 0;
        for (auto value : allIntervals) {
            sum += value;
        }
        avgIntervalUs = static_cast<double>(sum) / static_cast<double>(allIntervals.size());
    }

    auto ratio = [](std::uint64_t numerator, std::uint64_t denominator) {
        return denominator == 0 ? 0.0
                                : static_cast<double>(numerator) / static_cast<double>(denominator);
    };

    const double payloadThroughput =
        static_cast<double>(deliveredToAll * options.payloadBytes) / durationSec;
    const double attemptedMsgRate = static_cast<double>(totalSent) / durationSec;
    const double deliveredMsgRate = static_cast<double>(deliveredToAll) / durationSec;

    std::cout << std::fixed << std::setprecision(3);
    std::cout << "clients=" << options.clients << '\n';
    std::cout << "server_clients=" << server.clientCount() << '\n';
    std::cout << "last_fanout_targets=" << server.lastFanoutTargetCount() << '\n';
    std::cout << "client_endpoints=";
    for (const auto& endpoint : server.sessionRegistry()->snapshot()) {
        std::cout << endpoint.host << ":" << endpoint.port << ";";
    }
    std::cout << '\n';
    std::cout << "io_shards=" << options.ioShards << '\n';
    std::cout << "payload_bytes=" << options.payloadBytes << '\n';
    std::cout << "configured_interval_us=" << options.intervalUs << '\n';
    std::cout << "duration_ms=" << options.durationMs << '\n';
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
    for (const auto& context : clients) {
        std::cout << "client_" << context->id << "_received="
                  << context->received << '\n';
    }
    std::cout << "first_valid_receptions=" << firstValidReceptions << '\n';
    std::cout << "delivered_to_all=" << deliveredToAll << '\n';
    std::cout << "missing_receptions=" << missingReceptions << '\n';
    std::cout << "duplicates=" << totalDuplicate << '\n';
    std::cout << "corrupt=" << totalCorrupt << '\n';
    std::cout << "unexpected=" << unexpectedReceives << '\n';
    std::cout << "out_of_order=" << totalOutOfOrder << '\n';
    std::cout << "delivery_rate=" << ratio(deliveredToAll, totalSent) << '\n';
    std::cout << "reception_rate=" << ratio(firstValidReceptions, expectedReceptions) << '\n';
    std::cout << "loss_rate=" << ratio(missingReceptions, expectedReceptions) << '\n';
    std::cout << "duplicate_rate=" << ratio(totalDuplicate, expectedReceptions) << '\n';
    std::cout << "corruption_rate=" << ratio(totalCorrupt, expectedReceptions) << '\n';
    std::cout << "out_of_order_rate=" << ratio(totalOutOfOrder, firstValidReceptions) << '\n';
    std::cout << "attempted_msg_per_sec=" << attemptedMsgRate << '\n';
    std::cout << "delivered_msg_per_sec=" << deliveredMsgRate << '\n';
    std::cout << "payload_throughput_bytes_per_sec=" << payloadThroughput << '\n';
    return 0;
}
