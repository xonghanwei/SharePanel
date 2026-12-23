#include "SharePanel/Net/TcpControlChannel.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <deque>
#include <utility>

#include <QByteArray>
#include <QHostAddress>
#include <QHash>
#include <QMutex>
#include <QPointer>
#include <QThread>
#include <QTimer>

namespace sc {

using sp_index_type = decltype(QByteArray().size());

namespace {

constexpr quint32 kDefaultMaxFrameBytes = 16u * 1024u * 1024u;
constexpr std::size_t kDefaultMaxPendingFrames = 16384;
constexpr std::size_t kDefaultMaxPendingBytes = 64u * 1024u * 1024u;
constexpr qint64 kFlushHighWaterBytes = 1024 * 1024;

quint32 readBe32(const char* data) {
    return (static_cast<quint32>(static_cast<unsigned char>(data[0])) << 24) |
           (static_cast<quint32>(static_cast<unsigned char>(data[1])) << 16) |
           (static_cast<quint32>(static_cast<unsigned char>(data[2])) << 8) |
           static_cast<quint32>(static_cast<unsigned char>(data[3]));
}

void writeBe32(char* data, quint32 value) {
    data[0] = static_cast<char>((value >> 24) & 0xFF);
    data[1] = static_cast<char>((value >> 16) & 0xFF);
    data[2] = static_cast<char>((value >> 8) & 0xFF);
    data[3] = static_cast<char>(value & 0xFF);
}

} // namespace

QByteArray TcpFrame::encode(const QByteArray& payload) {
    QByteArray out;
    out.resize(4 + payload.size());
    writeBe32(out.data(), static_cast<quint32>(payload.size()));
    if (!payload.isEmpty()) {
        std::memcpy(out.data() + 4, payload.constData(),
                    static_cast<std::size_t>(payload.size()));
    }
    return out;
}

QByteArray bytesToQByteArray(const Bytes& bytes) {
    QByteArray out;
    out.resize(static_cast<sp_index_type>(bytes.size()));
    if (!bytes.empty()) {
        std::memcpy(out.data(), bytes.data(), bytes.size());
    }
    return out;
}

Bytes qByteArrayToBytes(const QByteArray& bytes) {
    Bytes out(static_cast<std::size_t>(bytes.size()));
    if (!bytes.isEmpty()) {
        std::memcpy(out.data(), bytes.constData(),
                    static_cast<std::size_t>(bytes.size()));
    }
    return out;
}

QByteArray encodeTcpRejectPayload(const std::string& reason) {
    const QByteArray reasonBytes = QByteArray::fromStdString(reason);
    QByteArray payload;
    payload.reserve(1 + reasonBytes.size());
    payload.push_back(static_cast<char>(kTcpControlReject));
    payload.append(reasonBytes);
    return payload;
}

bool decodeTcpRejectPayload(const QByteArray& payload, std::string& reason) {
    if (payload.isEmpty() ||
        static_cast<std::uint8_t>(payload.at(0)) != kTcpControlReject) {
        return false;
    }
    reason = payload.mid(1).toStdString();
    return true;
}

std::uint64_t nowUs() {
    using clock = std::chrono::steady_clock;
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            clock::now().time_since_epoch())
            .count());
}

QByteArray encodeTcpHeartbeatPayload(const QByteArray& body) {
    QByteArray payload(kTcpHeartbeatRequestMagic);
    payload.append(body);
    return payload;
}

bool decodeTcpHeartbeatPayload(const QByteArray& payload, QByteArray& body) {
    const QByteArray magic(kTcpHeartbeatRequestMagic);
    if (!payload.startsWith(magic)) {
        return false;
    }
    body = payload.mid(magic.size());
    return true;
}

QByteArray encodeTcpHeartbeatReplyPayload(const QByteArray& body,
                                          const QByteArray& suffix) {
    QByteArray payload(kTcpHeartbeatReplyMagic);
    payload.append(body);
    payload.append(suffix);
    return payload;
}

bool decodeTcpHeartbeatReplyPayload(const QByteArray& payload,
                                    const QByteArray& suffix,
                                    QByteArray& body) {
    const QByteArray magic(kTcpHeartbeatReplyMagic);
    if (!payload.startsWith(magic) || payload.size() < magic.size() + suffix.size() ||
        !payload.endsWith(suffix)) {
        return false;
    }
    body = payload.mid(magic.size(),
                       payload.size() - magic.size() - suffix.size());
    return true;
}

class TcpClientChannelPrivate final : public QObject {
public:
    explicit TcpClientChannelPrivate(QObject* parent)
        : QObject(parent), maxFrameBytes(kDefaultMaxFrameBytes) {
        heartbeatTimer.setTimerType(Qt::PreciseTimer);
        connect(&heartbeatTimer, &QTimer::timeout, this,
                [this]() { checkHeartbeat(); });
    }

    QTcpSocket socket;
    QByteArray buffer;
    quint32 maxFrameBytes = 0;
    std::atomic<bool> rejected{false};
    std::string rejectionReason;
    TcpDataHandler dataHandler;
    TcpErrorHandler errorHandler;
    TcpRejectHandler rejectHandler;
    QTimer heartbeatTimer;
    TcpHeartbeatOptions heartbeatOptions;
    TcpHeartbeatHandler heartbeatHandler;
    std::uint64_t lastBusinessSendUs = 0;
    std::uint64_t lastHeartbeatSendUs = 0;
    std::uint64_t lastHeartbeatReplyUs = 0;
    std::uint64_t lastHeartbeatRttUs = 0;
    std::uint32_t missedHeartbeats = 0;
    bool heartbeatTimeoutNotified = false;

    void reportError(const QString& message) {
        if (errorHandler) {
            errorHandler(message.toStdString());
        }
    }

    bool isConnected() const {
        return socket.state() == QAbstractSocket::ConnectedState;
    }

    void applyHeartbeatTimer() {
        if (heartbeatOptions.enabled && isConnected()) {
            heartbeatTimer.start(1000);
        } else {
            heartbeatTimer.stop();
        }
    }

    void resetHeartbeatState() {
        lastBusinessSendUs = 0;
        lastHeartbeatSendUs = 0;
        lastHeartbeatReplyUs = 0;
        lastHeartbeatRttUs = 0;
        missedHeartbeats = 0;
        heartbeatTimeoutNotified = false;
    }

    void touchBusinessSend() {
        if (isConnected()) {
            lastBusinessSendUs = nowUs();
        }
    }

    void checkHeartbeat() {
        if (!heartbeatOptions.enabled || !isConnected() || rejected.load()) {
            return;
        }
        const auto currentUs = nowUs();
        auto anchorUs = std::max(lastBusinessSendUs, lastHeartbeatSendUs);
        if (anchorUs == 0) {
            anchorUs = currentUs;
            lastBusinessSendUs = currentUs;
        }
        const auto dueUs = anchorUs +
            static_cast<std::uint64_t>(heartbeatOptions.intervalMs) * 1000ull;
        if (currentUs >= dueUs) {
            sendHeartbeatNow();
        }
    }

    bool sendHeartbeatNow() {
        if (!isConnected() || rejected.load()) {
            return false;
        }

        const QByteArray payload = encodeTcpHeartbeatPayload(
            bytesToQByteArray(heartbeatOptions.payload));
        const QByteArray frame = TcpFrame::encode(payload);
        if (socket.write(frame) != static_cast<qint64>(frame.size())) {
            return false;
        }
        socket.flush();

        const auto sentUs = nowUs();
        const auto previousSendUs = lastHeartbeatSendUs;
        lastHeartbeatSendUs = sentUs;
        if (previousSendUs != 0 && lastHeartbeatReplyUs < previousSendUs) {
            const auto missed = ++missedHeartbeats;
            if (missed >= heartbeatOptions.timeoutMultiplier &&
                !heartbeatTimeoutNotified) {
                heartbeatTimeoutNotified = true;
                if (heartbeatHandler) {
                    heartbeatHandler(TcpHeartbeatStatus::Timeout, Bytes{}, 0,
                                     missed);
                }
            }
        }
        return true;
    }

    void handleHeartbeatReply(const QByteArray& payload,
                              std::uint64_t receiveUs) {
        const QByteArray suffix = bytesToQByteArray(heartbeatOptions.replySuffix);
        QByteArray body;
        if (!decodeTcpHeartbeatReplyPayload(payload, suffix, body)) {
            return;
        }

        const auto sentUs = lastHeartbeatSendUs;
        const auto rttUs = sentUs == 0 || receiveUs < sentUs
                               ? 0
                               : receiveUs - sentUs;
        lastHeartbeatReplyUs = receiveUs;
        lastHeartbeatRttUs = rttUs;
        missedHeartbeats = 0;
        heartbeatTimeoutNotified = false;

        if (heartbeatHandler) {
            heartbeatHandler(TcpHeartbeatStatus::Reply,
                             qByteArrayToBytes(body), rttUs, 0);
        }
    }

    TcpHeartbeatState heartbeatState() const {
        TcpHeartbeatState state;
        state.enabled = heartbeatOptions.enabled;
        state.alive = state.enabled && isConnected() &&
                      lastHeartbeatSendUs != 0 &&
                      lastHeartbeatReplyUs >= lastHeartbeatSendUs;
        state.lastSentUs = lastHeartbeatSendUs;
        state.lastReplyUs = lastHeartbeatReplyUs;
        state.lastRttUs = lastHeartbeatRttUs;
        state.missed = missedHeartbeats;
        return state;
    }

    void onReadyRead() {
        buffer.append(socket.readAll());
        while (buffer.size() >= 4) {
            const quint32 length = readBe32(buffer.constData());
            if (length > maxFrameBytes) {
                reportError(QString("tcp frame too large: %1").arg(length));
                socket.disconnectFromHost();
                return;
            }
            if (buffer.size() < static_cast<sp_index_type>(4 + length)) {
                break;
            }
            const QByteArray payload = buffer.mid(4, static_cast<sp_index_type>(length));
            buffer.remove(0, static_cast<sp_index_type>(4 + length));

            std::string reason;
            if (decodeTcpRejectPayload(payload, reason)) {
                rejectionReason = reason;
                rejected.store(true);
                if (rejectHandler) {
                    rejectHandler(reason);
                } else {
                    reportError(QString::fromStdString(reason));
                }
                socket.disconnectFromHost();
                return;
            }

            if (payload.startsWith(kTcpHeartbeatReplyMagic)) {
                handleHeartbeatReply(payload, nowUs());
                continue;
            }

            if (dataHandler) {
                dataHandler(0, payload);
            }
        }
    }
};

TcpClientChannel::TcpClientChannel(QObject* parent)
    : QObject(parent),
      d_(std::make_unique<TcpClientChannelPrivate>(this)) {
    connect(&d_->socket, &QTcpSocket::readyRead, d_.get(),
            [this]() { d_->onReadyRead(); });
}

TcpClientChannel::~TcpClientChannel() { close(); }

bool TcpClientChannel::connectTo(const std::string& host, quint16 port) {
    d_->socket.abort();
    d_->buffer.clear();
    d_->rejected.store(false);
    d_->rejectionReason.clear();
    d_->resetHeartbeatState();
    d_->heartbeatTimer.stop();
    d_->socket.connectToHost(QString::fromStdString(host), port);
    if (!d_->socket.waitForConnected(3000)) {
        d_->reportError(d_->socket.errorString());
        return false;
    }
    d_->applyHeartbeatTimer();
    return true;
}

bool TcpClientChannel::send(const QByteArray& bytes) {
    if (d_->socket.state() != QAbstractSocket::ConnectedState) {
        return false;
    }
    d_->socket.write(TcpFrame::encode(bytes));
    d_->socket.flush();
    d_->touchBusinessSend();
    return true;
}

bool TcpClientChannel::broadcast(const QByteArray& bytes) {
    return send(bytes);
}

void TcpClientChannel::close() {
    if (d_) {
        d_->heartbeatTimer.stop();
        d_->socket.abort();
        d_->buffer.clear();
    }
}

void TcpClientChannel::setDataHandler(TcpDataHandler handler) {
    d_->dataHandler = std::move(handler);
}

void TcpClientChannel::setErrorHandler(TcpErrorHandler handler) {
    d_->errorHandler = std::move(handler);
}

void TcpClientChannel::setRejectHandler(TcpRejectHandler handler) {
    d_->rejectHandler = std::move(handler);
}

void TcpClientChannel::setHeartbeatOptions(const TcpHeartbeatOptions& options) {
    TcpHeartbeatOptions normalized = options;
    normalized.intervalMs =
        std::max<std::uint32_t>(normalized.intervalMs,
                                kMinHeartbeatIntervalMs);
    normalized.timeoutMultiplier = std::max<std::uint32_t>(
        normalized.timeoutMultiplier, 1);
    d_->heartbeatOptions = std::move(normalized);
    d_->applyHeartbeatTimer();
}

TcpHeartbeatOptions TcpClientChannel::heartbeatOptions() const {
    return d_->heartbeatOptions;
}

void TcpClientChannel::setHeartbeatHandler(TcpHeartbeatHandler handler) {
    d_->heartbeatHandler = std::move(handler);
}

bool TcpClientChannel::sendHeartbeatNow() {
    return d_->sendHeartbeatNow();
}

TcpHeartbeatState TcpClientChannel::heartbeatState() const {
    return d_->heartbeatState();
}

void TcpClientChannel::setMaxFrameBytes(quint32 maxBytes) {
    d_->maxFrameBytes = maxBytes == 0 ? kDefaultMaxFrameBytes : maxBytes;
}

bool TcpClientChannel::isConnected() const {
    return d_->socket.state() == QAbstractSocket::ConnectedState;
}

bool TcpClientChannel::connectionRejected() const {
    return d_->rejected.load();
}

std::string TcpClientChannel::rejectionReason() const {
    return d_->rejectionReason;
}

} // namespace sc
