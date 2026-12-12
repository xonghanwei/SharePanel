#include "SharePanel/Net/CloudTransports.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <deque>
#include <limits>
#include <utility>

#include <QAbstractSocket>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QRandomGenerator>
#include <QSslSocket>
#include <QTimer>
#include <QUrl>
#include <QWebSocket>
#include <QWebSocketServer>

#include "SharePanel/Persistence/OutboxInbox.h"

namespace sc {
namespace netdetail {

QByteArray toQByteArray(const Bytes& bytes) {
    QByteArray out;
    out.resize(static_cast<qsizetype>(bytes.size()));
    if (!bytes.empty()) {
        std::memcpy(out.data(), bytes.data(), bytes.size());
    }
    return out;
}

Bytes toBytes(const QByteArray& bytes) {
    Bytes out(static_cast<std::size_t>(bytes.size()));
    if (!bytes.isEmpty()) {
        std::memcpy(out.data(), bytes.constData(),
                    static_cast<std::size_t>(bytes.size()));
    }
    return out;
}

bool topicMatches(const std::string& prefix, const std::string& topic) {
    if (prefix.empty() || prefix == "#") {
        return true;
    }
    if (topic == prefix) {
        return true;
    }
    if (topic.size() <= prefix.size() ||
        topic.compare(0, prefix.size(), prefix) != 0) {
        return false;
    }
    if (prefix.back() == '/') {
        return true;
    }
    return topic[prefix.size()] == '/';
}

void dispatch(
    const std::vector<std::pair<std::string, CloudMessageHandler>>& subscribers,
    const std::string& topic,
    const Bytes& payload) {
    for (const auto& [prefix, handler] : subscribers) {
        if (handler && topicMatches(prefix, topic)) {
            handler(topic, payload);
        }
    }
}

struct EndpointParts {
    std::string host;
    int port = 0;
    std::string path;
};

EndpointParts parseEndpoint(const std::string& endpoint,
                            int defaultPort,
                            const char* defaultScheme) {
    EndpointParts parts;
    parts.port = defaultPort;
    parts.path = "/";

    std::string rest = endpoint;
    const auto pos = rest.find("://");
    if (pos != std::string::npos) {
        rest = rest.substr(pos + 3);
    }

    const QUrl url(QString::fromStdString(std::string(defaultScheme) + "://" + rest));
    parts.host = url.host().toStdString();
    if (url.port() > 0) {
        parts.port = url.port();
    }
    if (!url.path().isEmpty()) {
        parts.path = url.path().toStdString();
    }
    if (url.hasQuery()) {
        parts.path += "?" + url.query().toStdString();
    }
    return parts;
}

VoidResult voidError(ErrorCode error) {
    VoidResult result;
    result.error = error;
    return result;
}

VoidResult voidOk() {
    return voidError(ErrorCode::Ok);
}

CloudPublishResult publishError(ErrorCode error, const std::string& message) {
    CloudPublishResult result;
    result.error = error;
    result.message = message;
    return result;
}

CloudPublishResult publishOk() {
    CloudPublishResult result;
    result.accepted = true;
    result.error = ErrorCode::Ok;
    return result;
}

QByteArray encodeMqttLength(qint64 length) {
    QByteArray out;
    do {
        int digit = static_cast<int>(length % 128);
        length /= 128;
        if (length > 0) {
            digit |= 0x80;
        }
        out.push_back(static_cast<char>(digit));
    } while (length > 0);
    return out;
}

bool decodeMqttLength(const QByteArray& buffer, qsizetype& pos, qint64& length) {
    length = 0;
    qint64 multiplier = 1;
    while (true) {
        if (pos >= buffer.size()) {
            return false;
        }
        const int digit = static_cast<unsigned char>(buffer[pos++]);
        length += static_cast<qint64>(digit & 0x7F) * multiplier;
        if ((digit & 0x80) == 0) {
            return true;
        }
        if (multiplier > (1LL << 21)) {
            return false;
        }
        multiplier *= 128;
    }
}

void appendMqttString(QByteArray& out, const QByteArray& value) {
    const auto size = static_cast<int>(std::min<qsizetype>(
        value.size(), std::numeric_limits<std::uint16_t>::max()));
    out.push_back(static_cast<char>((size >> 8) & 0xFF));
    out.push_back(static_cast<char>(size & 0xFF));
    out.append(value.constData(), size);
}

bool takeMqttString(const QByteArray& body, qsizetype& pos, QByteArray& value) {
    if (pos + 2 > body.size()) {
        return false;
    }
    const int length = (static_cast<unsigned char>(body[pos]) << 8) |
                       static_cast<unsigned char>(body[pos + 1]);
    pos += 2;
    if (pos + length > body.size()) {
        return false;
    }
    value = body.mid(static_cast<qsizetype>(pos), length);
    pos += length;
    return true;
}

void appendBe16(QByteArray& out, quint16 value) {
    out.push_back(static_cast<char>((value >> 8) & 0xFF));
    out.push_back(static_cast<char>(value & 0xFF));
}

void appendBe64(QByteArray& out, quint64 value) {
    for (int shift = 56; shift >= 0; shift -= 8) {
        out.push_back(static_cast<char>((value >> shift) & 0xFF));
    }
}

QByteArray encodeWebSocketFrame(int opcode,
                                const QByteArray& payload,
                                bool mask) {
    QByteArray frame;
    frame.push_back(static_cast<char>(0x80 | (opcode & 0x0F)));

    const qint64 size = payload.size();
    if (size < 126) {
        frame.push_back(static_cast<char>((mask ? 0x80 : 0) | size));
    } else if (size <= std::numeric_limits<quint16>::max()) {
        frame.push_back(static_cast<char>((mask ? 0x80 : 0) | 126));
        appendBe16(frame, static_cast<quint16>(size));
    } else {
        frame.push_back(static_cast<char>((mask ? 0x80 : 0) | 127));
        appendBe64(frame, static_cast<quint64>(size));
    }

    if (!mask) {
        frame.append(payload);
        return frame;
    }

    const quint32 key = QRandomGenerator::global()->generate();
    const char maskBytes[4] = {
        static_cast<char>((key >> 24) & 0xFF),
        static_cast<char>((key >> 16) & 0xFF),
        static_cast<char>((key >> 8) & 0xFF),
        static_cast<char>(key & 0xFF)
    };
    for (int i = 0; i < 4; ++i) {
        frame.push_back(maskBytes[i]);
    }
    frame.reserve(frame.size() + payload.size());
    for (qsizetype i = 0; i < payload.size(); ++i) {
        frame.push_back(static_cast<char>(payload[i] ^ maskBytes[i % 4]));
    }
    return frame;
}

std::string jsonEscaped(const std::string& input) {
    std::string out;
    out.reserve(input.size() + 8);
    for (char c : input) {
        switch (c) {
        case '\\': out += "\\\\"; break;
        case '"': out += "\\\""; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default: out.push_back(c); break;
        }
    }
    return out;
}

bool readHeaderBlock(const QByteArray& buffer, qsizetype& headerEnd) {
    headerEnd = buffer.indexOf("\r\n\r\n");
    return headerEnd >= 0;
}

} // namespace netdetail

CloudPublishResult ICloudTransport::publishTo(const std::string&,
                                              const std::string& envelopeId,
                                              const Bytes& payload) {
    return publish(envelopeId, payload);
}

VoidResult LoopbackCloudTransport::connect() {
    connected_.store(true);
    return netdetail::voidOk();
}

VoidResult LoopbackCloudTransport::disconnect() {
    close();
    return netdetail::voidOk();
}

CloudPublishResult LoopbackCloudTransport::publish(
    const std::string& envelopeId,
    const Bytes& payload) {
    return publishTo(envelopeId, envelopeId, payload);
}

CloudPublishResult LoopbackCloudTransport::publishTo(
    const std::string& topic,
    const std::string& envelopeId,
    const Bytes& payload) {
    if (topic.empty()) {
        return netdetail::publishError(ErrorCode::InvalidArgument,
                                       "loopback topic is empty");
    }
    std::vector<std::pair<std::string, CloudMessageHandler>> subscribers;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        subscribers = subscribers_;
    }

    const auto start = std::chrono::steady_clock::now();
    netdetail::dispatch(subscribers, topic, payload);
    const auto elapsed = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - start).count();
    latencyMs_.store(elapsed);
    (void)envelopeId;
    return netdetail::publishOk();
}

bool LoopbackCloudTransport::subscribe(const std::string& topicPrefix,
                                       CloudMessageHandler handler) {
    if (!handler) {
        return false;
    }
    std::string prefix = topicPrefix;
    if (prefix == "#") {
        prefix.clear();
    } else if (!prefix.empty() && prefix.back() == '#') {
        prefix.pop_back();
        if (!prefix.empty() && prefix.back() == '/') {
            prefix.pop_back();
        }
    }
    std::lock_guard<std::mutex> lock(mutex_);
    subscribers_.emplace_back(std::move(prefix), std::move(handler));
    return true;
}

void LoopbackCloudTransport::close() {
    std::lock_guard<std::mutex> lock(mutex_);
    subscribers_.clear();
    connected_.store(false);
}

bool LoopbackCloudTransport::healthy() const {
    return connected_.load();
}

double LoopbackCloudTransport::latencyMs() const {
    return latencyMs_.load();
}

class HttpCloudTransportPrivate final {
public:
    HttpCloudTransportPrivate(CloudTransportConfig config, QObject* parent)
        : config(std::move(config)), manager(parent) {}

    CloudTransportConfig config;
    QNetworkAccessManager manager;
    std::atomic<bool> connected{false};
    std::atomic<double> latencyMs{0.0};
};

HttpCloudTransport::HttpCloudTransport(CloudTransportConfig config,
                                       QObject* parent)
    : QObject(parent),
      d_(std::make_unique<HttpCloudTransportPrivate>(std::move(config), this)) {}

HttpCloudTransport::~HttpCloudTransport() {
    close();
}

VoidResult HttpCloudTransport::connect() {
    const std::string endpoint = d_->config.endpoint;
    const bool https = endpoint.rfind("https://", 0) == 0;
    if (endpoint.empty() ||
        endpoint.rfind("http://", 0) != 0 && !https) {
        return netdetail::voidError(ErrorCode::InvalidArgument);
    }
    if (d_->config.enableTls && !https) {
        return netdetail::voidError(ErrorCode::Unsupported);
    }
    d_->connected.store(true);
    return netdetail::voidOk();
}

VoidResult HttpCloudTransport::disconnect() {
    d_->connected.store(false);
    return netdetail::voidOk();
}

CloudPublishResult HttpCloudTransport::publish(const std::string& envelopeId,
                                               const Bytes& payload) {
    if (!d_->connected.load()) {
        return netdetail::publishError(ErrorCode::NotConnected,
                                       "http transport is not connected");
    }
    if (d_->config.endpoint.empty()) {
        return netdetail::publishError(ErrorCode::InvalidArgument,
                                       "http endpoint is empty");
    }

    QNetworkRequest request(QUrl(QString::fromStdString(d_->config.endpoint)));
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                         QNetworkRequest::NoLessSafeRedirectPolicy);
    request.setHeader(QNetworkRequest::ContentTypeHeader,
                      QByteArray("application/octet-stream"));
    request.setRawHeader("X-SharePanel-Envelope-Id",
                         QByteArray::fromStdString(envelopeId));
    if (!d_->config.topic.empty()) {
        request.setRawHeader("X-SharePanel-Topic",
                             QByteArray::fromStdString(d_->config.topic));
    }
    for (const auto& [key, value] : d_->config.headers) {
        request.setRawHeader(QByteArray::fromStdString(key),
                             QByteArray::fromStdString(value));
    }

    const int timeoutMs = std::max(1, d_->config.timeoutMs);
    const QByteArray body = netdetail::toQByteArray(payload);
    QNetworkReply* reply = d_->manager.post(request, body);

    QEventLoop loop;
    QTimer timer;
    timer.setSingleShot(true);
    bool timedOut = false;
    QObject::connect(reply, &QNetworkReply::finished, &loop, [&loop]() {
        loop.quit();
    });
    QObject::connect(&timer, &QTimer::timeout, &loop, [&]() {
        timedOut = true;
        reply->abort();
        loop.quit();
    });

    QElapsedTimer elapsed;
    elapsed.start();
    timer.start(timeoutMs);
    loop.exec();

    d_->latencyMs.store(static_cast<double>(elapsed.elapsed()));
    if (timedOut) {
        reply->deleteLater();
        return netdetail::publishError(ErrorCode::Timeout,
                                       "http publish timed out");
    }

    const auto status = reply->attribute(
        QNetworkRequest::HttpStatusCodeAttribute).toInt();
    const bool networkError = reply->error() != QNetworkReply::NoError;
    const QString errorText = reply->errorString();
    reply->deleteLater();

    if (networkError) {
        return netdetail::publishError(ErrorCode::InternalError,
                                       errorText.toStdString());
    }
    if (status < 200 || status >= 300) {
        return netdetail::publishError(ErrorCode::InternalError,
                                       "http status " + std::to_string(status));
    }
    return netdetail::publishOk();
}

bool HttpCloudTransport::subscribe(const std::string&, CloudMessageHandler) {
    return false;
}

void HttpCloudTransport::close() {
    d_->connected.store(false);
}

bool HttpCloudTransport::healthy() const {
    return d_->connected.load();
}

double HttpCloudTransport::latencyMs() const {
    return d_->latencyMs.load();
}

class MqttCloudTransportPrivate final : public QObject {
public:
    struct PendingPublish {
        std::string envelopeId;
        std::string topic;
        quint16 packetId = 0;
        QByteArray payload;
        int attempts = 0;
        std::uint64_t nextRetryUs = 0;
    };

    MqttCloudTransportPrivate(CloudTransportConfig config, QObject* parent)
        : QObject(parent), config(std::move(config)) {
        this->config.qos = this->config.qos > 1 ? 0 : this->config.qos;
        this->config.maxInFlight = std::max<std::uint16_t>(
            this->config.maxInFlight, 1);
        this->config.ackTimeoutMs = std::max(100, this->config.ackTimeoutMs);
        if (this->config.persistDirectory.empty()) {
            this->config.persistDirectory = "sharepanel_mqtt_outbox";
        }
        outbox = std::make_unique<persistence::FileOutboxInbox>(
            std::filesystem::path(this->config.persistDirectory));

        pingTimer.setInterval(std::max(1000, this->config.timeoutMs));
        retryTimer.setInterval(100);
        QObject::connect(&pingTimer, &QTimer::timeout, this, [this]() {
            if (socket.state() == QAbstractSocket::ConnectedState) {
                socket.write(QByteArray::fromHex("C000"));
            }
        });
        QObject::connect(&retryTimer, &QTimer::timeout, this,
                         [this]() { retryInFlight(); });
        QObject::connect(&socket, &QTcpSocket::readyRead, this,
                         [this]() { onReadyRead(); });
    }

    CloudTransportConfig config;
    QSslSocket socket;
    QByteArray buffer;
    QTimer pingTimer;
    QTimer retryTimer;
    std::atomic<bool> connected{false};
    std::atomic<double> latencyMs{0.0};
    mutable std::mutex mutex_;
    std::vector<std::pair<std::string, CloudMessageHandler>> subscribers_;
    QHash<quint16, PendingPublish> inFlight;
    std::deque<PendingPublish> waiting;
    quint16 nextPacketIdValue = 1;
    std::unique_ptr<persistence::FileOutboxInbox> outbox;

    std::atomic<std::uint64_t> accepted{0};
    std::atomic<std::uint64_t> published{0};
    std::atomic<std::uint64_t> acked{0};
    std::atomic<std::uint64_t> retransmitted{0};
    std::atomic<std::uint64_t> received{0};
    std::atomic<std::uint64_t> rateLimited{0};
    std::atomic<std::uint64_t> persisted{0};
    std::atomic<std::uint64_t> expired{0};

    static std::uint64_t nowUs() {
        using clock = std::chrono::steady_clock;
        return static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(
                clock::now().time_since_epoch())
                .count());
    }

    QByteArray connectPacket() const {
        QByteArray variable;
        netdetail::appendBe16(variable, 4);
        variable.append("MQTT", 4);
        variable.push_back(static_cast<char>(4));
        variable.push_back(static_cast<char>(0x02));
        netdetail::appendBe16(variable, 60);

        QByteArray clientId = QByteArray::fromStdString(config.topic);
        const auto it = config.headers.find("clientId");
        if (it != config.headers.end()) {
            clientId = QByteArray::fromStdString(it->second);
        }
        if (clientId.isEmpty()) {
            clientId = "sharepanel-client";
        }

        QByteArray body = variable;
        netdetail::appendMqttString(body, clientId);
        QByteArray packet;
        packet.push_back(static_cast<char>(0x10));
        packet.append(netdetail::encodeMqttLength(body.size()));
        packet.append(body);
        return packet;
    }

    static QByteArray publishPacket(const std::string& topic,
                                    const QByteArray& payload,
                                    std::uint8_t qos = 0,
                                    quint16 packetId = 0,
                                    bool dup = false) {
        QByteArray body;
        netdetail::appendMqttString(body, QByteArray::fromStdString(topic));
        if (qos > 0) {
            netdetail::appendBe16(body, packetId);
        }
        body.append(payload);

        QByteArray packet;
        if (qos == 0) {
            packet.push_back(static_cast<char>(0x30));
        } else {
            packet.push_back(static_cast<char>(dup ? 0x3A : 0x32));
        }
        packet.append(netdetail::encodeMqttLength(body.size()));
        packet.append(body);
        return packet;
    }

    static QByteArray pubackPacket(quint16 packetId) {
        QByteArray body;
        netdetail::appendBe16(body, packetId);
        QByteArray packet;
        packet.push_back(static_cast<char>(0x40));
        packet.append(netdetail::encodeMqttLength(body.size()));
        packet.append(body);
        return packet;
    }

    static QByteArray subscribePacket(const std::string& topicFilter) {
        QByteArray body;
        netdetail::appendBe16(body, 1);
        netdetail::appendMqttString(body, QByteArray::fromStdString(topicFilter));
        body.push_back(static_cast<char>(0));
        QByteArray packet;
        packet.push_back(static_cast<char>(0x82));
        packet.append(netdetail::encodeMqttLength(body.size()));
        packet.append(body);
        return packet;
    }

    static bool parseConnack(QByteArray& buffer) {
        if (buffer.size() < 4 || static_cast<unsigned char>(buffer[0]) != 0x20) {
            return false;
        }
        if (static_cast<unsigned char>(buffer[1]) != 2) {
            return false;
        }
        const bool accepted = static_cast<unsigned char>(buffer[3]) == 0;
        buffer.remove(0, 4);
        return accepted;
    }

    quint16 takePacketId() {
        for (quint16 attempts = 0; attempts < 0xFFFF; ++attempts) {
            quint16 id = nextPacketIdValue++;
            if (nextPacketIdValue == 0) {
                nextPacketIdValue = 1;
            }
            if (id != 0 && !inFlight.contains(id)) {
                return id;
            }
        }
        return 0;
    }

    std::uint64_t retryDelayUs(int attempts) const {
        const auto shift = static_cast<unsigned>(std::min(attempts, 5));
        const auto factor = static_cast<std::uint64_t>(1) << shift;
        const auto delayMs = std::min<std::uint64_t>(
            static_cast<std::uint64_t>(config.ackTimeoutMs) * factor, 30000);
        return delayMs * 1000ull;
    }

    bool persistPublish(const std::string& envelopeId,
                        const std::string& topic,
                        const QByteArray& payload) {
        persistence::SyncRecord record;
        record.envelopeId = envelopeId;
        record.streamKey = topic.empty() ? config.topic : topic;
        record.payload = netdetail::toBytes(payload);
        record.createdUs = nowUs();
        record.flags = config.qos;

        const auto status = outbox->enqueue(record);
        if (status == persistence::PersistenceStatus::Ok) {
            ++persisted;
            return true;
        }
        return status == persistence::PersistenceStatus::Duplicate;
    }

    bool writePublish(const PendingPublish& pending, bool dup) {
        const std::string& topic =
            pending.topic.empty() ? config.topic : pending.topic;
        const QByteArray packet = publishPacket(
            topic, pending.payload, config.qos, pending.packetId, dup);
        return socket.write(packet) > 0;
    }

    void promoteWaiting() {
        while (inFlight.size() < config.maxInFlight && !waiting.empty()) {
            PendingPublish pending = waiting.front();
            waiting.pop_front();
            pending.packetId = takePacketId();
            if (pending.packetId == 0) {
                waiting.push_front(pending);
                return;
            }
            pending.nextRetryUs = nowUs() +
                static_cast<std::uint64_t>(config.ackTimeoutMs) * 1000ull;
            if (!writePublish(pending, false)) {
                waiting.push_front(pending);
                return;
            }
            ++published;
            inFlight.insert(pending.packetId, pending);
        }
    }

    void reloadOutbox() {
        const auto result = outbox->peek(0);
        if (!result.ok()) {
            return;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        waiting.clear();
        for (const auto& record : result.value) {
            PendingPublish pending;
            pending.envelopeId = record.envelopeId;
            pending.topic = record.streamKey;
            pending.payload = netdetail::toQByteArray(record.payload);
            pending.attempts = record.attempts;
            waiting.push_back(pending);
        }
        promoteWaiting();
    }

    void retryInFlight() {
        if (!connected.load()) {
            return;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        const auto currentUs = nowUs();
        for (auto it = inFlight.begin(); it != inFlight.end(); ++it) {
            auto& pending = *it;
            if (currentUs < pending.nextRetryUs) {
                continue;
            }
            if (!writePublish(pending, true)) {
                continue;
            }
            ++pending.attempts;
            outbox->markAttempted(pending.envelopeId, nowUs());
            ++retransmitted;
            pending.nextRetryUs = nowUs() + retryDelayUs(pending.attempts);
        }
        promoteWaiting();
    }

    void onReadyRead() {
        if (!connected.load()) {
            return;
        }
        buffer.append(socket.readAll());
        while (buffer.size() >= 2) {
            qsizetype pos = 1;
            qint64 remaining = 0;
            if (!netdetail::decodeMqttLength(buffer, pos, remaining) ||
                remaining < 0 || pos > buffer.size() ||
                remaining > buffer.size() - pos) {
                return;
            }
            const unsigned char header = static_cast<unsigned char>(buffer[0]);
            const qsizetype bodyPos = pos;
            const qsizetype frameSize = bodyPos + static_cast<qsizetype>(remaining);
            const QByteArray body = buffer.mid(bodyPos, static_cast<qsizetype>(remaining));
            buffer.remove(0, frameSize);

            const unsigned char type = header & 0xF0;
            if (type == 0x30) {
                handlePublish(header, body);
            } else if (type == 0x40) {
                handlePuback(body);
            }
        }
    }

    void handlePublish(unsigned char header, const QByteArray& body) {
        qsizetype pos = 0;
        QByteArray topic;
        if (!netdetail::takeMqttString(body, pos, topic)) {
            return;
        }

        const int qos = (header >> 1) & 0x03;
        quint16 packetId = 0;
        if (qos > 0) {
            if (pos + 2 > body.size()) {
                return;
            }
            packetId = static_cast<quint16>(
                (static_cast<unsigned char>(body[pos]) << 8) |
                static_cast<unsigned char>(body[pos + 1]));
            pos += 2;
            if (qos == 1 && connected.load()) {
                socket.write(pubackPacket(packetId));
            }
        }
        if (pos > body.size()) {
            return;
        }

        ++received;
        const Bytes payload = netdetail::toBytes(body.mid(pos));
        const std::string topicText = QString::fromUtf8(topic).toStdString();
        std::vector<std::pair<std::string, CloudMessageHandler>> handlers;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            handlers = subscribers_;
        }
        netdetail::dispatch(handlers, topicText, payload);
    }

    void handlePuback(const QByteArray& body) {
        if (body.size() < 2) {
            return;
        }
        const quint16 packetId = static_cast<quint16>(
            (static_cast<unsigned char>(body[0]) << 8) |
            static_cast<unsigned char>(body[1]));

        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = inFlight.find(packetId);
        if (it == inFlight.end()) {
            return;
        }
        const std::string envelopeId = it->envelopeId;
        inFlight.erase(it);
        outbox->remove(envelopeId);
        ++acked;
        promoteWaiting();
    }

    CloudTransportStats statsSnapshot() const {
        CloudTransportStats result;
        result.accepted = accepted.load();
        result.published = published.load();
        result.acked = acked.load();
        result.retransmitted = retransmitted.load();
        result.received = received.load();
        result.rateLimited = rateLimited.load();
        result.persisted = persisted.load();
        result.expired = expired.load();
        {
            std::lock_guard<std::mutex> lock(mutex_);
            result.queued = waiting.size();
            result.inFlight = inFlight.size();
        }
        result.healthy = connected.load();
        result.latencyMs = latencyMs.load();
        return result;
    }
};

MqttCloudTransport::MqttCloudTransport(CloudTransportConfig config,
                                       QObject* parent)
    : QObject(parent),
      d_(std::make_unique<MqttCloudTransportPrivate>(std::move(config), this)) {}

MqttCloudTransport::~MqttCloudTransport() {
    close();
}

VoidResult MqttCloudTransport::connect() {
    const auto parts = netdetail::parseEndpoint(
        d_->config.endpoint, d_->config.enableTls ? 8883 : 1883, "tcp");
    if (parts.host.empty()) {
        return netdetail::voidError(ErrorCode::InvalidArgument);
    }

    d_->socket.abort();
    d_->buffer.clear();
    if (d_->config.enableTls) {
        d_->socket.connectToHostEncrypted(QString::fromStdString(parts.host),
                                          static_cast<quint16>(parts.port));
    } else {
        d_->socket.connectToHost(QString::fromStdString(parts.host),
                                 static_cast<quint16>(parts.port));
    }
    const int timeoutMs = std::max(1, d_->config.timeoutMs);
    if (!d_->socket.waitForConnected(timeoutMs)) {
        return netdetail::voidError(ErrorCode::Timeout);
    }
    if (d_->config.enableTls && !d_->socket.waitForEncrypted(timeoutMs)) {
        return netdetail::voidError(ErrorCode::Timeout);
    }

    const QByteArray packet = d_->connectPacket();
    d_->socket.write(packet);
    if (!d_->socket.waitForBytesWritten(timeoutMs)) {
        return netdetail::voidError(ErrorCode::Timeout);
    }

    QElapsedTimer elapsed;
    elapsed.start();
    while (elapsed.elapsed() < timeoutMs) {
        if (!d_->socket.waitForReadyRead(timeoutMs - elapsed.elapsed())) {
            break;
        }
        d_->buffer.append(d_->socket.readAll());
        if (MqttCloudTransportPrivate::parseConnack(d_->buffer)) {
            d_->connected.store(true);
            d_->latencyMs.store(static_cast<double>(elapsed.elapsed()));
            d_->pingTimer.start();
            d_->retryTimer.start();
            d_->reloadOutbox();
            return netdetail::voidOk();
        }
    }
    return netdetail::voidError(ErrorCode::Timeout);
}

VoidResult MqttCloudTransport::disconnect() {
    if (d_->connected.load() &&
        d_->socket.state() == QAbstractSocket::ConnectedState) {
        d_->socket.write(QByteArray::fromHex("E000"));
        d_->socket.waitForBytesWritten(200);
    }
    close();
    return netdetail::voidOk();
}

CloudPublishResult MqttCloudTransport::publish(const std::string& envelopeId,
                                               const Bytes& payload) {
    return publishOnTopic(d_->config.topic, envelopeId, payload);
}

CloudPublishResult MqttCloudTransport::publishTo(
    const std::string& topic,
    const std::string& envelopeId,
    const Bytes& payload) {
    return publishOnTopic(topic, envelopeId, payload);
}

CloudPublishResult MqttCloudTransport::publishOnTopic(
    const std::string& topic,
    const std::string& envelopeId,
    const Bytes& payload) {
    if (!d_->connected.load()) {
        return netdetail::publishError(ErrorCode::NotConnected,
                                       "mqtt transport is not connected");
    }
    if (topic.empty()) {
        return netdetail::publishError(ErrorCode::InvalidArgument,
                                       "mqtt topic is empty");
    }
    if (topic.find('+') != std::string::npos ||
        topic.find('#') != std::string::npos) {
        return netdetail::publishError(ErrorCode::InvalidArgument,
                                       "mqtt publish topic must not contain wildcards");
    }

    const QByteArray wire = netdetail::toQByteArray(payload);
    if (d_->config.qos == 0) {
        const QByteArray packet = MqttCloudTransportPrivate::publishPacket(
            topic, wire);
        if (d_->socket.write(packet) <= 0) {
            return netdetail::publishError(ErrorCode::InternalError,
                                           "mqtt socket write failed");
        }
        ++d_->accepted;
        ++d_->published;
        return netdetail::publishOk();
    }

    const std::string id = envelopeId.empty()
                               ? "mqtt-" +
                                     std::to_string(
                                         MqttCloudTransportPrivate::nowUs())
                               : envelopeId;

    std::lock_guard<std::mutex> lock(d_->mutex_);
    if (d_->inFlight.size() >= d_->config.maxInFlight &&
        d_->waiting.size() >= d_->config.maxQueuedPublishes) {
        ++d_->rateLimited;
        return netdetail::publishError(ErrorCode::RateLimited,
                                       "mqtt in-flight window is full");
    }

    if (!d_->persistPublish(id, topic, wire)) {
        return netdetail::publishError(ErrorCode::PersistenceFailed,
                                       "mqtt outbox enqueue failed");
    }
    ++d_->accepted;

    MqttCloudTransportPrivate::PendingPublish pending;
    pending.envelopeId = id;
    pending.topic = topic;
    pending.payload = wire;
    if (d_->inFlight.size() >= d_->config.maxInFlight) {
        d_->waiting.push_back(pending);
        return netdetail::publishOk();
    }

    pending.packetId = d_->takePacketId();
    if (pending.packetId == 0) {
        return netdetail::publishError(ErrorCode::RateLimited,
                                       "no mqtt packet id available");
    }
    pending.nextRetryUs =
        MqttCloudTransportPrivate::nowUs() +
        static_cast<std::uint64_t>(d_->config.ackTimeoutMs) * 1000ull;
    if (!d_->writePublish(pending, false)) {
        d_->waiting.push_back(pending);
        return netdetail::publishOk();
    }
    ++d_->published;
    d_->inFlight.insert(pending.packetId, pending);
    return netdetail::publishOk();
}

bool MqttCloudTransport::subscribe(const std::string& topicPrefix,
                                   CloudMessageHandler handler) {
    if (!d_->connected.load() || !handler) {
        return false;
    }
    std::string filter = topicPrefix.empty() ? "#" : topicPrefix;
    if (filter != "#" && filter.back() != '#') {
        filter += "/#";
    }
    std::string dispatchPrefix = topicPrefix;
    if (filter == "#") {
        dispatchPrefix.clear();
    } else if (filter.back() == '#') {
        dispatchPrefix = filter.substr(0, filter.size() - 1);
        if (!dispatchPrefix.empty() && dispatchPrefix.back() == '/') {
            dispatchPrefix.pop_back();
        }
    }
    {
        std::lock_guard<std::mutex> lock(d_->mutex_);
        d_->subscribers_.emplace_back(std::move(dispatchPrefix),
                                      std::move(handler));
    }
    const QByteArray packet =
        MqttCloudTransportPrivate::subscribePacket(filter);
    return d_->socket.write(packet) > 0;
}

void MqttCloudTransport::close() {
    d_->pingTimer.stop();
    d_->retryTimer.stop();
    d_->socket.abort();
    d_->buffer.clear();
    d_->connected.store(false);
    {
        std::lock_guard<std::mutex> lock(d_->mutex_);
        d_->inFlight.clear();
        d_->waiting.clear();
    }
}

bool MqttCloudTransport::healthy() const {
    return d_->connected.load() &&
           d_->socket.state() == QAbstractSocket::ConnectedState;
}

double MqttCloudTransport::latencyMs() const {
    return d_->latencyMs.load();
}

CloudTransportStats MqttCloudTransport::stats() const {
    return d_->statsSnapshot();
}

class WebSocketCloudTransportPrivate final : public QObject {
public:
    WebSocketCloudTransportPrivate(CloudTransportConfig config, QObject* parent)
        : QObject(parent), config(std::move(config)) {
        QObject::connect(&socket, &QTcpSocket::readyRead, this,
                         [this]() { onReadyRead(); });
    }

    CloudTransportConfig config;
    QSslSocket socket;
    QByteArray buffer;
    std::atomic<bool> connected{false};
    std::atomic<double> latencyMs{0.0};
    std::atomic<std::uint64_t> accepted{0};
    std::atomic<std::uint64_t> published{0};
    std::atomic<std::uint64_t> received{0};
    mutable std::mutex mutex_;
    std::vector<std::pair<std::string, CloudMessageHandler>> subscribers_;

    QByteArray handshakeRequest(const std::string& path,
                                const std::string& host) const {
        QByteArray request;
        request.append("GET ");
        request.append(QByteArray::fromStdString(path));
        request.append(" HTTP/1.1\r\n");
        request.append("Host: ");
        request.append(QByteArray::fromStdString(host));
        request.append("\r\n");
        request.append("Upgrade: websocket\r\n");
        request.append("Connection: Upgrade\r\n");
        request.append("Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n");
        request.append("Sec-WebSocket-Version: 13\r\n");
        request.append("X-SharePanel-Transport: cloud\r\n");
        for (const auto& [key, value] : config.headers) {
            request.append(QByteArray::fromStdString(key));
            request.append(": ");
            request.append(QByteArray::fromStdString(value));
            request.append("\r\n");
        }
        request.append("\r\n");
        return request;
    }

    static QByteArray applicationFrame(const std::string& topic,
                                       const QByteArray& payload) {
        QByteArray body;
        const auto size = static_cast<quint16>(std::min<std::size_t>(
            topic.size(), std::numeric_limits<quint16>::max()));
        netdetail::appendBe16(body, size);
        body.append(QByteArray::fromStdString(topic).constData(), size);
        body.append(payload);
        return netdetail::encodeWebSocketFrame(2, body, true);
    }

    static QByteArray subscribeFrame(const std::string& topicFilter) {
        const std::string json = "{\"type\":\"subscribe\",\"topic\":\"" +
                                 netdetail::jsonEscaped(topicFilter) + "\"}";
        return netdetail::encodeWebSocketFrame(
            1, QByteArray::fromStdString(json), true);
    }

    bool verifyHandshake(QByteArray& responseBuffer) {
        qsizetype headerEnd = 0;
        if (!netdetail::readHeaderBlock(responseBuffer, headerEnd)) {
            return false;
        }
        const QByteArray header = responseBuffer.left(headerEnd + 4);
        const bool accepted = header.startsWith("HTTP/1.1 101") ||
                              header.startsWith("HTTP/1.0 101");
        responseBuffer.remove(0, headerEnd + 4);
        return accepted;
    }

    void onReadyRead() {
        if (!connected.load()) {
            return;
        }
        buffer.append(socket.readAll());
        while (buffer.size() >= 2) {
            const int opcode = static_cast<unsigned char>(buffer[0]) & 0x0F;
            const bool masked = (static_cast<unsigned char>(buffer[1]) & 0x80) != 0;
            qint64 payloadLength = static_cast<unsigned char>(buffer[1]) & 0x7F;
            qsizetype pos = 2;

            if (payloadLength == 126) {
                if (buffer.size() < pos + 2) return;
                payloadLength = (static_cast<quint16>(
                                     static_cast<unsigned char>(buffer[pos])) << 8) |
                                static_cast<unsigned char>(buffer[pos + 1]);
                pos += 2;
            } else if (payloadLength == 127) {
                if (buffer.size() < pos + 8) return;
                quint64 value = 0;
                for (int i = 0; i < 8; ++i) {
                    value = (value << 8) |
                            static_cast<unsigned char>(buffer[pos + i]);
                }
                if (value > static_cast<quint64>(std::numeric_limits<qsizetype>::max())) {
                    socket.abort();
                    return;
                }
                payloadLength = static_cast<qint64>(value);
                pos += 8;
            }

            QByteArray mask;
            if (masked) {
                if (buffer.size() < pos + 4) return;
                mask = buffer.mid(pos, 4);
                pos += 4;
            }
            if (payloadLength < 0 || payloadLength > buffer.size() - pos) {
                return;
            }
            QByteArray payload = buffer.mid(pos, static_cast<qsizetype>(payloadLength));
            buffer.remove(0, pos + static_cast<qsizetype>(payloadLength));
            if (masked) {
                for (qsizetype i = 0; i < payload.size(); ++i) {
                    payload[i] = static_cast<char>(payload[i] ^ mask[i % 4]);
                }
            }

            if (opcode == 0x9) {
                socket.write(netdetail::encodeWebSocketFrame(0xA, payload, true));
                continue;
            }
            if (opcode == 0xA || opcode == 0x8) {
                continue;
            }
            if (opcode != 0x1 && opcode != 0x2) {
                continue;
            }
            handleApplicationPayload(payload);
        }
    }

    void handleApplicationPayload(const QByteArray& payload) {
        ++received;
        if (payload.size() < 2) {
            return;
        }
        const int topicLength = (static_cast<quint16>(
                                     static_cast<unsigned char>(payload[0])) << 8) |
                                static_cast<unsigned char>(payload[1]);
        if (payload.size() < 2 + topicLength) {
            return;
        }
        const std::string topic = QString::fromUtf8(
            payload.mid(2, topicLength)).toStdString();
        const Bytes bytes = netdetail::toBytes(payload.mid(2 + topicLength));
        std::vector<std::pair<std::string, CloudMessageHandler>> handlers;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            handlers = subscribers_;
        }
        netdetail::dispatch(handlers, topic, bytes);
    }
};

WebSocketCloudTransport::WebSocketCloudTransport(CloudTransportConfig config,
                                                 QObject* parent)
    : QObject(parent),
      d_(std::make_unique<WebSocketCloudTransportPrivate>(std::move(config),
                                                          this)) {}

WebSocketCloudTransport::~WebSocketCloudTransport() {
    close();
}

VoidResult WebSocketCloudTransport::connect() {
    const auto parts = netdetail::parseEndpoint(
        d_->config.endpoint, d_->config.enableTls ? 443 : 80,
        d_->config.enableTls ? "wss" : "ws");

    if (parts.host.empty()) {
        return netdetail::voidError(ErrorCode::InvalidArgument);
    }

    d_->socket.abort();
    d_->buffer.clear();
    if (d_->config.enableTls) {
        d_->socket.connectToHostEncrypted(QString::fromStdString(parts.host),
                                          static_cast<quint16>(parts.port));
    } else {
        d_->socket.connectToHost(QString::fromStdString(parts.host),
                                 static_cast<quint16>(parts.port));
    }

    const int timeoutMs = std::max(1, d_->config.timeoutMs);
    if (!d_->socket.waitForConnected(timeoutMs)) {
        return netdetail::voidError(ErrorCode::Timeout);
    }
    if (d_->config.enableTls && !d_->socket.waitForEncrypted(timeoutMs)) {
        return netdetail::voidError(ErrorCode::Timeout);
    }

    const QByteArray request = d_->handshakeRequest(
        parts.path, parts.host + ":" + std::to_string(parts.port));
    d_->socket.write(request);
    if (!d_->socket.waitForBytesWritten(timeoutMs)) {
        return netdetail::voidError(ErrorCode::Timeout);
    }

    QElapsedTimer elapsed;
    elapsed.start();
    QEventLoop waitLoop;
    QTimer timeoutTimer;
    timeoutTimer.setSingleShot(true);
    QObject::connect(&timeoutTimer, &QTimer::timeout, &waitLoop,
                     &QEventLoop::quit);
    QObject::connect(&d_->socket, &QTcpSocket::readyRead, &waitLoop,
                     [this, &waitLoop]() {
                         d_->buffer.append(d_->socket.readAll());
                         if (d_->verifyHandshake(d_->buffer)) {
                             d_->connected.store(true);
                             waitLoop.quit();
                         }
                     });
    timeoutTimer.start(timeoutMs);
    waitLoop.exec();
    if (d_->connected.load()) {
        d_->latencyMs.store(static_cast<double>(elapsed.elapsed()));
        return netdetail::voidOk();
    }
    return netdetail::voidError(ErrorCode::Timeout);
}

VoidResult WebSocketCloudTransport::disconnect() {
    if (d_->connected.load() &&
        d_->socket.state() == QAbstractSocket::ConnectedState) {
        d_->socket.write(netdetail::encodeWebSocketFrame(8, QByteArray(), true));
        d_->socket.waitForBytesWritten(200);
    }
    close();
    return netdetail::voidOk();
}

CloudPublishResult WebSocketCloudTransport::publish(
    const std::string& envelopeId,
    const Bytes& payload) {
    if (!d_->connected.load()) {
        return netdetail::publishError(ErrorCode::NotConnected,
                                       "websocket transport is not connected");
    }
    (void)envelopeId;
    const QByteArray frame = WebSocketCloudTransportPrivate::applicationFrame(
        d_->config.topic, netdetail::toQByteArray(payload));
    if (d_->socket.write(frame) <= 0) {
        return netdetail::publishError(ErrorCode::InternalError,
                                       "websocket socket write failed");
    }
    ++d_->accepted;
    ++d_->published;
    return netdetail::publishOk();
}

bool WebSocketCloudTransport::subscribe(const std::string& topicPrefix,
                                        CloudMessageHandler handler) {
    if (!d_->connected.load() || !handler) {
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(d_->mutex_);
        d_->subscribers_.emplace_back(topicPrefix, std::move(handler));
    }
    std::string filter = topicPrefix.empty() ? "#" : topicPrefix;
    if (filter != "#" && filter.back() != '#') {
        filter += "/#";
    }
    const QByteArray frame =
        WebSocketCloudTransportPrivate::subscribeFrame(filter);
    return d_->socket.write(frame) > 0;
}

void WebSocketCloudTransport::close() {
    d_->socket.abort();
    d_->buffer.clear();
    d_->connected.store(false);
}

bool WebSocketCloudTransport::healthy() const {
    return d_->connected.load() &&
           d_->socket.state() == QAbstractSocket::ConnectedState;
}

double WebSocketCloudTransport::latencyMs() const {
    return d_->latencyMs.load();
}

CloudTransportStats WebSocketCloudTransport::stats() const {
    CloudTransportStats result;
    result.accepted = d_->accepted.load();
    result.published = d_->published.load();
    result.received = d_->received.load();
    result.healthy = healthy();
    result.latencyMs = latencyMs();
    return result;
}

class WebSocketCloudServerPrivate final : public QObject {
public:
    explicit WebSocketCloudServerPrivate(QObject* parent)
        : QObject(parent),
          server(QStringLiteral("SharePanelCloudServer"),
                 QWebSocketServer::NonSecureMode, this) {
        connect(&server, &QWebSocketServer::newConnection, this,
                [this]() { onNewConnection(); });
        connect(&server, &QWebSocketServer::acceptError, this,
                [this](QAbstractSocket::SocketError) {
                    if (errorHandler) {
                        errorHandler(server.errorString().toStdString());
                    }
                });
    }

    QWebSocketServer server;
    QList<QWebSocket*> clients;
    CloudMessageHandler dataHandler;
    CloudErrorHandler errorHandler;
    quint32 maxFrameBytes = 16u * 1024u * 1024u;
    std::size_t maxClients = 35;
    std::atomic<std::uint64_t> accepted{0};
    std::atomic<std::uint64_t> rejected{0};
    std::atomic<std::uint64_t> published{0};
    std::atomic<std::uint64_t> received{0};
    std::atomic<std::uint64_t> delivered{0};
    std::atomic<double> latencyMs{0.0};

    bool listen(const std::string& host, quint16 port, std::size_t limit) {
        maxClients = std::max<std::size_t>(limit, 1);
        const QHostAddress address = host.empty() || host == "0.0.0.0"
                                         ? QHostAddress::Any
                                         : QHostAddress(QString::fromStdString(host));
        return server.listen(address, port);
    }

    void onNewConnection() {
        while (server.hasPendingConnections()) {
            QWebSocket* socket = server.nextPendingConnection();
            if (!socket) {
                continue;
            }
            if (static_cast<std::size_t>(clients.size()) >= maxClients) {
                ++rejected;
                socket->close(
                    static_cast<QWebSocketProtocol::CloseCode>(1013),
                    QStringLiteral("server is full"));
                socket->deleteLater();
                continue;
            }
            clients.push_back(socket);
            ++accepted;
            connect(socket, &QWebSocket::disconnected, this,
                    [this, socket]() {
                        clients.removeAll(socket);
                        socket->deleteLater();
                    });
            connect(socket, &QWebSocket::binaryMessageReceived, this,
                    [this, socket](const QByteArray& message) {
                        handleBinary(socket, message);
                    });
        }
    }

    void handleBinary(QWebSocket* sender, const QByteArray& message) {
        if (message.isEmpty() || message.size() > static_cast<qsizetype>(maxFrameBytes)) {
            return;
        }

        if (message.size() >= 2) {
            const auto topicLength = static_cast<quint16>(
                (static_cast<unsigned char>(message[0]) << 8) |
                static_cast<unsigned char>(message[1]));
            if (message.size() >= 2 + topicLength) {
                const std::string topic = QString::fromUtf8(
                    message.constData() + 2, topicLength).toStdString();
                const Bytes payload = netdetail::toBytes(
                    message.mid(2 + static_cast<qsizetype>(topicLength)));
                ++received;
                if (dataHandler) {
                    dataHandler(topic, payload);
                }
            }
        }

        ++published;
        for (QWebSocket* client : clients) {
            if (client && client->isValid()) {
                client->sendBinaryMessage(message);
                ++delivered;
            }
        }
        (void)sender;
    }

    void close() {
        for (QWebSocket* client : clients) {
            if (client) {
                client->close();
            }
        }
        clients.clear();
        server.close();
    }

    CloudTransportStats statsSnapshot() const {
        CloudTransportStats result;
        result.accepted = accepted.load();
        result.rejected = rejected.load();
        result.rateLimited = rejected.load();
        result.published = published.load();
        result.received = received.load();
        result.healthy = server.isListening();
        result.latencyMs = latencyMs.load();
        return result;
    }
};

WebSocketCloudServer::WebSocketCloudServer(QObject* parent)
    : QObject(parent),
      d_(std::make_unique<WebSocketCloudServerPrivate>(this)) {}

WebSocketCloudServer::~WebSocketCloudServer() {
    close();
}

bool WebSocketCloudServer::listen(const std::string& host, quint16 port,
                                  std::size_t maxClients) {
    return d_->listen(host, port, maxClients);
}

quint16 WebSocketCloudServer::serverPort() const {
    return d_->server.serverPort();
}

int WebSocketCloudServer::clientCount() const {
    return d_->clients.size();
}

std::size_t WebSocketCloudServer::maxClientCount() const {
    return d_->maxClients;
}

bool WebSocketCloudServer::publish(const std::string& topic,
                                   const Bytes& payload) {
    QByteArray body;
    const auto size = static_cast<quint16>(std::min<std::size_t>(
        topic.size(), std::numeric_limits<quint16>::max()));
    netdetail::appendBe16(body, size);
    body.append(QByteArray::fromStdString(topic).constData(), size);
    body.append(netdetail::toQByteArray(payload));
    for (QWebSocket* client : d_->clients) {
        if (client && client->isValid()) {
            client->sendBinaryMessage(body);
            ++d_->delivered;
        }
    }
    ++d_->published;
    return true;
}

void WebSocketCloudServer::setDataHandler(CloudMessageHandler handler) {
    d_->dataHandler = std::move(handler);
}

void WebSocketCloudServer::setErrorHandler(CloudErrorHandler handler) {
    d_->errorHandler = std::move(handler);
}

void WebSocketCloudServer::setMaxFrameBytes(quint32 maxBytes) {
    d_->maxFrameBytes = maxBytes;
}

void WebSocketCloudServer::close() {
    d_->close();
}

bool WebSocketCloudServer::healthy() const {
    return d_->server.isListening();
}

double WebSocketCloudServer::latencyMs() const {
    return d_->latencyMs.load();
}

CloudTransportStats WebSocketCloudServer::stats() const {
    return d_->statsSnapshot();
}

UnsupportedCloudTransport::UnsupportedCloudTransport(CloudProtocol type,
                                                     std::string reason)
    : type_(type), reason_(std::move(reason)) {
    if (reason_.empty()) {
        reason_ = std::string(cloudProtocolName(type_)) + " transport is unavailable";
    }
}

VoidResult UnsupportedCloudTransport::connect() {
    return netdetail::voidError(ErrorCode::Unsupported);
}

VoidResult UnsupportedCloudTransport::disconnect() {
    return netdetail::voidOk();
}

CloudPublishResult UnsupportedCloudTransport::publish(const std::string&,
                                                      const Bytes&) {
    return netdetail::publishError(ErrorCode::Unsupported, reason_);
}

bool UnsupportedCloudTransport::subscribe(const std::string&,
                                          CloudMessageHandler) {
    return false;
}

void UnsupportedCloudTransport::close() {}

bool UnsupportedCloudTransport::healthy() const {
    return false;
}

double UnsupportedCloudTransport::latencyMs() const {
    return 0.0;
}

TransportSelector::TransportSelector(std::shared_ptr<ICloudTransport> primary,
                                     std::shared_ptr<ICloudTransport> fallback)
    : primary_(std::move(primary)), fallback_(std::move(fallback)) {
    if (primary_) {
        std::lock_guard<std::mutex> lock(mutex_);
    }
}

CloudProtocol TransportSelector::protocol() const {
    if (primary_) {
        return primary_->protocol();
    }
    if (fallback_) {
        return fallback_->protocol();
    }
    return CloudProtocol::Local;
}

VoidResult TransportSelector::connect() {
    if (primary_ && primary_->connect().error == ErrorCode::Ok) {
        return netdetail::voidOk();
    }
    if (fallback_ && fallback_->connect().error == ErrorCode::Ok) {
        return netdetail::voidOk();
    }
    return netdetail::voidError(ErrorCode::NotConnected);
}

VoidResult TransportSelector::disconnect() {
    if (primary_) primary_->disconnect();
    if (fallback_) fallback_->disconnect();
    return netdetail::voidOk();
}

CloudPublishResult TransportSelector::publish(const std::string& envelopeId,
                                              const Bytes& payload) {
    if (primary_) {
        auto result = primary_->publish(envelopeId, payload);
        if (result.ok()) {
            return result;
        }
        if (fallback_) {
            result = fallback_->publish(envelopeId, payload);
        }
        return result;
    }
    if (fallback_) {
        return fallback_->publish(envelopeId, payload);
    }
    return netdetail::publishError(ErrorCode::NotConnected,
                                   "no cloud transport configured");
}

CloudPublishResult TransportSelector::publishTo(
    const std::string& topic,
    const std::string& envelopeId,
    const Bytes& payload) {
    if (primary_) {
        auto result = primary_->publishTo(topic, envelopeId, payload);
        if (result.ok()) {
            return result;
        }
        if (fallback_) {
            result = fallback_->publishTo(topic, envelopeId, payload);
        }
        return result;
    }
    if (fallback_) {
        return fallback_->publishTo(topic, envelopeId, payload);
    }
    return netdetail::publishError(ErrorCode::NotConnected,
                                   "no cloud transport configured");
}

bool TransportSelector::subscribe(const std::string& topicPrefix,
                                  CloudMessageHandler handler) {
    bool ok = false;
    if (primary_) {
        ok = primary_->subscribe(topicPrefix, handler);
    }
    if (fallback_) {
        ok = fallback_->subscribe(topicPrefix, handler) || ok;
    }
    return ok;
}

void TransportSelector::close() {
    if (primary_) primary_->close();
    if (fallback_) fallback_->close();
}

bool TransportSelector::healthy() const {
    return (primary_ && primary_->healthy()) ||
           (fallback_ && fallback_->healthy());
}

double TransportSelector::latencyMs() const {
    const double primary = primary_ ? primary_->latencyMs() : 0.0;
    const double fallback = fallback_ ? fallback_->latencyMs() : 0.0;
    return std::max(primary, fallback);
}

ICloudTransport* TransportSelector::active() const {
    if (primary_ && primary_->healthy()) {
        return primary_.get();
    }
    if (fallback_ && fallback_->healthy()) {
        return fallback_.get();
    }
    return primary_ ? primary_.get() : fallback_.get();
}

std::shared_ptr<ICloudTransport> createCloudTransport(
    const CloudTransportConfig& config) {
    switch (config.type) {
    case CloudProtocol::Mqtt:
        return std::make_shared<MqttCloudTransport>(config);
    case CloudProtocol::WebSocket:
        return std::make_shared<WebSocketCloudTransport>(config);
    case CloudProtocol::Http:
        return std::make_shared<HttpCloudTransport>(config);
    case CloudProtocol::Local:
        return std::make_shared<LoopbackCloudTransport>();
    }
    return std::make_shared<UnsupportedCloudTransport>(config.type);
}

} // namespace sc
