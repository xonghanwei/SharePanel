#include "syncplayer/transport/FileTransferServer.h"

#include <QByteArray>
#include <QHostAddress>
#include <QMetaObject>
#include <QTcpServer>
#include <QTcpSocket>
#include <QThread>
#include <QtGlobal>

#include <memory>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace syncplayer::transport {
namespace {

template <typename T, typename = void>
struct HasAuth : std::false_type {
};

template <typename T>
struct HasAuth<T, std::void_t<decltype(std::declval<T>().auth)>> : std::true_type {
};

const protocol::AuthBlock* authOf(const protocol::Message& message)
{
    return std::visit(
        [](const auto& value) -> const protocol::AuthBlock* {
            using Value = std::decay_t<decltype(value)>;
            if constexpr (HasAuth<Value>::value) {
                return &value.auth;
            } else {
                return nullptr;
            }
        },
        message);
}

} // namespace

FileTransferServer::FileTransferServer(QObject* parent)
    : QObject(parent)
{
}

FileTransferServer::~FileTransferServer()
{
    if (server_ != nullptr) {
        server_->close();
        server_ = nullptr;
    }
}

void FileTransferServer::setMessageHandler(MessageFn fn)
{
    message_ = std::move(fn);
}

void FileTransferServer::setClosedHandler(ClosedFn fn)
{
    closed_ = std::move(fn);
}

bool FileTransferServer::listen(const QHostAddress& address, quint16 port, std::string& error)
{
    error.clear();
    if (server_ == nullptr) {
        server_ = new QTcpServer(this);
        connect(server_, &QTcpServer::newConnection, this,
                [this] { handleNewConnections(); });
    }
    if (server_->isListening()) {
        server_->close();
    }
    quint16 boundPort = 0;
    QString lastError;
    for (int candidate = static_cast<int>(port); candidate <= 65535; ++candidate) {
        if (!server_->listen(address, static_cast<quint16>(candidate))) {
            lastError = server_->errorString();
            continue;
        }
        boundPort = server_->serverPort();
        break;
    }
    if (boundPort == 0) {
        listening_.store(false);
        port_.store(0);
        error = lastError.toStdString();
        return false;
    }
    listening_.store(true);
    port_.store(boundPort);
    qInfo().noquote() << QStringLiteral("FileTransferServer 监听 %1:%2")
                             .arg(address.toString())
                             .arg(boundPort);
    return true;
}

void FileTransferServer::close()
{
    if (server_ != nullptr) {
        server_->close();
    }
    const auto ids = [this] {
        std::vector<quint64> result;
        result.reserve(connections_.size());
        for (const auto& entry : connections_) {
            result.push_back(entry.first);
        }
        return result;
    }();
    for (const quint64 id : ids) {
        removeConnection(id, false);
    }
    connections_.clear();
    listening_.store(false);
    port_.store(0);
}

bool FileTransferServer::sendToConnection(quint64 connectionId, const protocol::Message& message)
{
    auto payload = std::make_shared<const protocol::Message>(message);
    post([this, connectionId, payload] {
        dispatchSend(connectionId, *payload);
    });
    return true;
}

void FileTransferServer::broadcast(const protocol::Message& message)
{
    auto payload = std::make_shared<const protocol::Message>(message);
    post([this, payload] { dispatchBroadcast(*payload); });
}

void FileTransferServer::post(std::function<void()> task)
{
    if (QThread::currentThread() == thread()) {
        task();
        return;
    }
    QMetaObject::invokeMethod(this, std::move(task), Qt::QueuedConnection);
}

void FileTransferServer::handleNewConnections()
{
    if (server_ == nullptr) {
        return;
    }
    while (server_->hasPendingConnections()) {
        QTcpSocket* socket = server_->nextPendingConnection();
        if (socket == nullptr) {
            continue;
        }
        socket->setParent(this);
        socket->setSocketOption(QAbstractSocket::LowDelayOption, 1);
        const quint64 connectionId = nextConnectionId_++;
        ConnectionState state;
        state.socket = socket;
        state.decoder.reset();
        connections_.emplace(connectionId, std::move(state));
        connect(socket, &QTcpSocket::readyRead, this,
                [this, connectionId] { handleReadyRead(connectionId); });
        connect(socket, &QTcpSocket::disconnected, this,
                [this, connectionId] { handleDisconnected(connectionId); });
    }
}

void FileTransferServer::handleReadyRead(quint64 connectionId)
{
    for (;;) {
        auto entry = connections_.find(connectionId);
        if (entry == connections_.end() || entry->second.socket == nullptr) {
            return;
        }
        const QByteArray bytes = entry->second.socket->readAll();
        if (!bytes.isEmpty()) {
            entry->second.decoder.append(
                reinterpret_cast<const std::uint8_t*>(bytes.constData()),
                static_cast<std::size_t>(bytes.size()));
        }
        bool progressed = false;
        for (;;) {
            entry = connections_.find(connectionId);
            if (entry == connections_.end()) {
                return;
            }
            const protocol::FrameDecodeResult frame = entry->second.decoder.nextFrame();
            if (frame.status.needMoreData()) {
                break;
            }
            if (!frame.status.ok()) {
                sendErrorAndClose(connectionId, protocol::ErrorCode::ProtocolError,
                                  frame.status.detail);
                return;
            }
            protocol::MessageDecodeResult decoded = protocol::decodeFramePayload(
                frame.frame.header, protocol::ByteView(frame.frame.payload));
            if (!decoded.status.ok() || !decoded.message.has_value()) {
                sendErrorAndClose(connectionId, protocol::ErrorCode::ProtocolError,
                                  decoded.status.detail);
                return;
            }
            progressed = true;
            if (!processMessage(connectionId, std::move(*decoded.message))) {
                return;
            }
        }
        if (!progressed || bytes.isEmpty()) {
            return;
        }
    }
}

bool FileTransferServer::processMessage(quint64 connectionId, protocol::Message message)
{
    auto entry = connections_.find(connectionId);
    if (entry == connections_.end()) {
        return false;
    }
    ConnectionState& state = entry->second;

    // 不做连接级鉴权；消息里的 AuthBlock 若有值，仅更新展示用身份，不参与路由。
    // roomId==0 且带 sessionId 表示进房前的全局素材同步会话，需要保留会话号用于回程路由。
    if (const protocol::AuthBlock* auth = authOf(message)) {
        if (auth->roomId != 0 || !protocol::isNullGuid(auth->sessionId)) {
            state.roomId = auth->roomId;
            state.role = auth->role;
            state.sessionId = auth->sessionId;
        }
    }

    if (message_) {
        message_(connectionId, state.roomId, state.role, state.sessionId,
                 std::move(message));
    }
    return connections_.find(connectionId) != connections_.end();
}

void FileTransferServer::dispatchSend(quint64 connectionId, const protocol::Message& message)
{
    writeMessage(connectionId, message);
}

void FileTransferServer::dispatchBroadcast(const protocol::Message& message)
{
    std::vector<quint64> targets;
    targets.reserve(connections_.size());
    for (const auto& entry : connections_) {
        targets.push_back(entry.first);
    }
    for (const quint64 id : targets) {
        writeMessage(id, message);
    }
}

void FileTransferServer::writeMessage(quint64 connectionId, const protocol::Message& message)
{
    auto entry = connections_.find(connectionId);
    if (entry == connections_.end() || entry->second.socket == nullptr) {
        return;
    }
    std::vector<std::uint8_t> frame;
    const protocol::WireStatus status = protocol::encodeMessage(message, frame);
    if (!status.ok()) {
        qWarning().noquote() << QStringLiteral("FileTransferServer 编码失败：%1")
                                    .arg(QString::fromStdString(status.detail));
        return;
    }
    entry->second.socket->write(reinterpret_cast<const char*>(frame.data()),
                               static_cast<qint64>(frame.size()));
    entry->second.socket->flush();
}

void FileTransferServer::sendErrorAndClose(quint64 connectionId,
                                           protocol::ErrorCode code,
                                           const std::string& detail)
{
    auto entry = connections_.find(connectionId);
    if (entry == connections_.end() || entry->second.socket == nullptr) {
        return;
    }
    protocol::ErrorReply reply;
    reply.code = code;
    reply.retryable = false;
    reply.message = detail.empty() ? "file channel rejected" : detail;
    const protocol::Message message = reply;
    writeMessage(connectionId, message);
    entry->second.socket->disconnectFromHost();
}

void FileTransferServer::handleDisconnected(quint64 connectionId)
{
    removeConnection(connectionId);
}

void FileTransferServer::removeConnection(quint64 connectionId, bool notifyClosed)
{
    auto entry = connections_.find(connectionId);
    if (entry == connections_.end()) {
        return;
    }
    ConnectionState state = std::move(entry->second);
    connections_.erase(entry);
    if (state.socket != nullptr) {
        state.socket->disconnect(this);
        state.socket->abort();
        state.socket->deleteLater();
    }
    if (notifyClosed && closed_) {
        closed_(connectionId, state.roomId, state.role, state.sessionId);
    }
}

} // namespace syncplayer::transport
