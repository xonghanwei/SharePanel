#include "SharePanel/Net/TcpControlChannel.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <deque>
#include <utility>

#include <QHostAddress>
#include <QHash>
#include <QList>
#include <QMutex>
#include <QPointer>
#include <QThread>
#include <QTimer>

namespace sc {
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
    out.resize(static_cast<qsizetype>(bytes.size()));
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

class TcpServerChannelPrivate final : public QObject {
public:
    explicit TcpServerChannelPrivate(QObject* parent)
        : QObject(parent),
          maxFrameBytes(kDefaultMaxFrameBytes),
          maxClientCount(sc::kMaxClientCount),
          maxPendingFrames(kDefaultMaxPendingFrames),
          maxPendingBytes(kDefaultMaxPendingBytes) {
        flushTimer.setTimerType(Qt::PreciseTimer);
        flushTimer.setInterval(1);
        connect(&flushTimer, &QTimer::timeout, this,
                [this]() { scheduleFlush(); });
        flushTimer.start();
    }

    QTcpServer server;
    QTimer flushTimer;
    QHash<QTcpSocket*, quint64> socketIds;
    QHash<quint64, QTcpSocket*> sockets;
    QHash<QTcpSocket*, QByteArray> buffers;
    QHash<QTcpSocket*, std::deque<QByteArray>> pendingWrites;
    QHash<QTcpSocket*, std::size_t> pendingByteCounts;
    quint64 nextId = 1;
    quint32 maxFrameBytes = 0;
    std::size_t maxClientCount = 0;
    std::size_t maxPendingFrames = 0;
    std::size_t maxPendingBytes = 0;
    std::size_t rejectedConnections = 0;
    std::size_t slowClientDisconnects = 0;
    bool flushScheduled = false;
    TcpDataHandler dataHandler;
    TcpDataHandler dataObserver;
    TcpErrorHandler errorHandler;
    bool heartbeatReplyEnabled = true;
    QByteArray heartbeatReplySuffix = QByteArray("!!");
    TcpDisconnectHandler disconnectHandler;

    void reportError(const QString& message) {
        if (errorHandler) {
            errorHandler(message.toStdString());
        }
    }

    void rejectConnection(QTcpSocket* socket) {
        if (!socket) {
            return;
        }
        ++rejectedConnections;
        reportError(QString::fromStdString(kRejectReasonClientLimit));
        socket->write(TcpFrame::encode(
            encodeTcpRejectPayload(kRejectReasonClientLimit)));
        socket->flush();
        QTimer::singleShot(100, socket, [socket]() {
            socket->disconnectFromHost();
        });
    }

    void onNewConnection() {
        while (server.hasPendingConnections()) {
            auto* socket = server.nextPendingConnection();
            if (static_cast<std::size_t>(sockets.size()) >= maxClientCount) {
                rejectConnection(socket);
                continue;
            }

            const quint64 id = nextId++;
            socketIds.insert(socket, id);
            sockets.insert(id, socket);
            buffers.insert(socket, QByteArray());
            pendingWrites.insert(socket, std::deque<QByteArray>());
            pendingByteCounts.insert(socket, 0);
            connect(socket, &QTcpSocket::readyRead, this,
                    [this, socket]() { onReadyRead(socket); });
            connect(socket, &QTcpSocket::bytesWritten, this,
                    [this]() { scheduleFlush(); });
            connect(socket, &QTcpSocket::disconnected, this,
                    [this, socket]() { onDisconnected(socket); });
        }
    }

    void onReadyRead(QTcpSocket* socket) {
        auto bufferIt = buffers.find(socket);
        if (bufferIt == buffers.end()) {
            return;
        }
        auto& buffer = *bufferIt;
        buffer.append(socket->readAll());
        const quint64 id = socketIds.value(socket, 0);

        while (buffer.size() >= 4) {
            const quint32 length = readBe32(buffer.constData());
            if (length > maxFrameBytes) {
                reportError(QString("tcp frame too large: %1").arg(length));
                socket->disconnectFromHost();
                return;
            }
            if (buffer.size() < static_cast<qsizetype>(4 + length)) {
                break;
            }
            const QByteArray payload = buffer.mid(4, static_cast<qsizetype>(length));
            buffer.remove(0, static_cast<qsizetype>(4 + length));

            QByteArray heartbeatBody;
            if (decodeTcpHeartbeatPayload(payload, heartbeatBody)) {
                if (heartbeatReplyEnabled) {
                    enqueueFrame(socket, TcpFrame::encode(
                                             encodeTcpHeartbeatReplyPayload(
                                                 heartbeatBody,
                                                 heartbeatReplySuffix)));
                }
                continue;
            }
            if (payload.startsWith(kTcpHeartbeatReplyMagic)) {
                continue;
            }
            if (dataObserver) {
                dataObserver(id, payload);
            }
            if (dataHandler) {
                dataHandler(id, payload);
            }
        }
    }

    void onDisconnected(QTcpSocket* socket) {
        const quint64 id = socketIds.take(socket);
        if (id != 0) {
            sockets.remove(id);
            if (disconnectHandler) {
                disconnectHandler(id);
            }
        }
        buffers.remove(socket);
        pendingWrites.remove(socket);
        pendingByteCounts.remove(socket);
        socket->deleteLater();
    }

    void scheduleFlush() {
        if (flushScheduled) {
            return;
        }
        flushScheduled = true;
        QMetaObject::invokeMethod(this, [this]() { flushPending(); },
                                  Qt::QueuedConnection);
    }

    void flushPending() {
        flushScheduled = false;
        // A write may synchronously emit disconnected(), whose handler removes
        // entries from sockets. Iterate over a snapshot so both Qt 5 and Qt 6
        // keep valid iterators.
        const QList<QTcpSocket*> clients = sockets.values();
        for (QTcpSocket* socket : clients) {
            if (!socket || socket->state() != QAbstractSocket::ConnectedState) {
                continue;
            }
            auto queueIt = pendingWrites.find(socket);
            if (queueIt == pendingWrites.end() || queueIt->empty()) {
                continue;
            }
            auto& queue = *queueIt;
            auto byteIt = pendingByteCounts.find(socket);
            bool wrote = false;
            while (!queue.empty() && socket->bytesToWrite() < kFlushHighWaterBytes) {
                const QByteArray frame = queue.front();
                queue.pop_front();
                if (byteIt != pendingByteCounts.end()) {
                    *byteIt = (*byteIt > static_cast<std::size_t>(frame.size()))
                                  ? *byteIt - static_cast<std::size_t>(frame.size())
                                  : 0;
                }
                socket->write(frame);
                wrote = true;
            }
            if (wrote) {
                socket->flush();
            }
            if (!queue.empty()) {
                scheduleFlush();
            }
        }
    }

    void enqueueFrame(QTcpSocket* socket, const QByteArray& frame) {
        if (!socket || socket->state() != QAbstractSocket::ConnectedState) {
            return;
        }
        auto& queue = pendingWrites[socket];
        auto& byteCount = pendingByteCounts[socket];
        if (queue.size() >= maxPendingFrames ||
            byteCount + static_cast<std::size_t>(frame.size()) > maxPendingBytes) {
            ++slowClientDisconnects;
            reportError("tcp client backlog exceeded");
            socket->disconnectFromHost();
            return;
        }
        queue.push_back(frame);
        byteCount += static_cast<std::size_t>(frame.size());
        scheduleFlush();
    }

    void writeAll(const QByteArray& frame) {
        // enqueueFrame() may disconnect a slow client, which removes it from
        // sockets through the disconnected() handler.
        const QList<QTcpSocket*> clients = sockets.values();
        for (QTcpSocket* socket : clients) {
            enqueueFrame(socket, frame);
        }
    }

    bool writeToClient(quint64 clientId, const QByteArray& frame) {
        auto it = sockets.find(clientId);
        if (it == sockets.end() || !it.value()) {
            return false;
        }
        enqueueFrame(it.value(), frame);
        return true;
    }

    std::size_t totalPendingBytes() const {
        std::size_t total = 0;
        for (auto it = pendingByteCounts.constBegin();
             it != pendingByteCounts.constEnd(); ++it) {
            total += it.value();
        }
        return total;
    }
};

TcpServerChannel::TcpServerChannel(QObject* parent)
    : QObject(parent),
      d_(std::make_unique<TcpServerChannelPrivate>(this)) {
    connect(&d_->server, &QTcpServer::newConnection, d_.get(),
            [this]() { d_->onNewConnection(); });
}

TcpServerChannel::~TcpServerChannel() { close(); }

bool TcpServerChannel::start(quint16 port) {
    d_->server.close();
    if (!d_->server.listen(QHostAddress::Any, port)) {
        d_->reportError(d_->server.errorString());
        return false;
    }
    return true;
}

bool TcpServerChannel::send(const QByteArray& bytes) {
    return broadcast(bytes);
}

bool TcpServerChannel::broadcast(const QByteArray& bytes) {
    const QByteArray frame = TcpFrame::encode(bytes);
    QMetaObject::invokeMethod(d_.get(), [this, frame]() { d_->writeAll(frame); },
                              Qt::QueuedConnection);
    return true;
}

bool TcpServerChannel::sendToClient(quint64 clientId, const QByteArray& bytes) {
    const QByteArray frame = TcpFrame::encode(bytes);
    if (QThread::currentThread() == d_->thread()) {
        return d_->writeToClient(clientId, frame);
    }

    bool accepted = false;
    QMetaObject::invokeMethod(d_.get(),
                              [this, clientId, frame, &accepted]() {
                                  accepted = d_->writeToClient(clientId, frame);
                              },
                              Qt::BlockingQueuedConnection);
    return accepted;
}

void TcpServerChannel::close() {
    if (!d_) {
        return;
    }
    // Qt 5 emits disconnected() synchronously from disconnectFromHost(), and
    // that handler removes entries from sockets. Snapshot first so the
    // iteration stays valid on both Qt 5 and Qt 6.
    const QList<QTcpSocket*> clients = d_->sockets.values();
    d_->server.close();
    for (QTcpSocket* socket : clients) {
        if (socket) {
            socket->disconnectFromHost();
        }
    }
    d_->sockets.clear();
    d_->socketIds.clear();
    d_->buffers.clear();
    d_->pendingWrites.clear();
    d_->pendingByteCounts.clear();
}

void TcpServerChannel::setDataHandler(TcpDataHandler handler) {
    d_->dataHandler = std::move(handler);
}

void TcpServerChannel::setDataObserver(TcpDataHandler handler) {
    d_->dataObserver = std::move(handler);
}

void TcpServerChannel::setErrorHandler(TcpErrorHandler handler) {
    d_->errorHandler = std::move(handler);
}

void TcpServerChannel::setDisconnectHandler(TcpDisconnectHandler handler) {
    d_->disconnectHandler = std::move(handler);
}

void TcpServerChannel::setHeartbeatReplyEnabled(bool enabled) {
    d_->heartbeatReplyEnabled = enabled;
}

bool TcpServerChannel::heartbeatReplyEnabled() const {
    return d_->heartbeatReplyEnabled;
}

void TcpServerChannel::setHeartbeatReplySuffix(const Bytes& suffix) {
    d_->heartbeatReplySuffix = bytesToQByteArray(suffix);
}

Bytes TcpServerChannel::heartbeatReplySuffix() const {
    return qByteArrayToBytes(d_->heartbeatReplySuffix);
}

void TcpServerChannel::setMaxFrameBytes(quint32 maxBytes) {
    d_->maxFrameBytes = maxBytes == 0 ? kDefaultMaxFrameBytes : maxBytes;
}

void TcpServerChannel::setMaxClientCount(std::size_t count) {
    d_->maxClientCount = std::max<std::size_t>(1, std::min(count, sc::kMaxClientCount));
}

void TcpServerChannel::setMaxPendingFramesPerClient(std::size_t frames) {
    d_->maxPendingFrames = std::max<std::size_t>(1, frames);
}

void TcpServerChannel::setMaxPendingBytesPerClient(std::size_t bytes) {
    d_->maxPendingBytes = std::max<std::size_t>(64, bytes);
}

quint16 TcpServerChannel::serverPort() const {
    return d_->server.serverPort();
}

int TcpServerChannel::clientCount() const {
    return static_cast<int>(d_->sockets.size());
}

std::size_t TcpServerChannel::maxClientCount() const {
    return d_->maxClientCount;
}

std::size_t TcpServerChannel::rejectedConnectionCount() const {
    return d_->rejectedConnections;
}

std::size_t TcpServerChannel::slowClientDisconnectCount() const {
    return d_->slowClientDisconnects;
}

std::size_t TcpServerChannel::pendingWriteBytes() const {
    return d_->totalPendingBytes();
}

} // namespace sc
