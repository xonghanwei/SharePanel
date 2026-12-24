#include "transport/PlayerTcpConnection.h"

#include <QByteArray>
#include <QTcpSocket>

#include <cstddef>
#include <cstdint>
#include <vector>

namespace spgs::transport {

using namespace syncplayer::transport;

PlayerTcpConnection::PlayerTcpConnection(QTcpSocket* socket,
                                         Connection& connection,
                                         QObject* parent)
    : QObject(parent)
    , socket_(socket)
    , connection_(connection)
    , connectionId_(connection.connectionId())
{
    socket_->setParent(this);
    connect(socket_, &QTcpSocket::readyRead, this, &PlayerTcpConnection::handleReadyRead);
    connect(socket_, &QTcpSocket::bytesWritten, this, &PlayerTcpConnection::handleBytesWritten);
    connect(socket_, &QTcpSocket::disconnected, this, &PlayerTcpConnection::handleDisconnected);
    connect(socket_, &QTcpSocket::errorOccurred, this,
            [this](QAbstractSocket::SocketError) {
                if (connection_.state() != ConnectionState::Closed) {
                    connection_.close(CloseReason::PeerClosed);
                }
                maybeFinish();
            });
}

PlayerTcpConnection::~PlayerTcpConnection() = default;

void PlayerTcpConnection::flush()
{
    std::vector<std::uint8_t> frame;
    while (connection_.popFrame(frame)) {
        socket_->write(reinterpret_cast<const char*>(frame.data()),
                       static_cast<qint64>(frame.size()));
    }
    maybeFinish();
}

bool PlayerTcpConnection::drained() const
{
    return !connection_.hasPending() && socket_->bytesToWrite() == 0;
}

void PlayerTcpConnection::handleReadyRead()
{
    const QByteArray data = socket_->readAll();
    if (!data.isEmpty()) {
        connection_.feed(reinterpret_cast<const std::uint8_t*>(data.constData()),
                         static_cast<std::size_t>(data.size()));
    }
    flush();
    emit processed();
}

void PlayerTcpConnection::handleBytesWritten(qint64)
{
    maybeFinish();
}

void PlayerTcpConnection::handleDisconnected()
{
    if (connection_.state() != ConnectionState::Closed) {
        connection_.close(CloseReason::PeerClosed);
    }
    flush();
    emitClosed();
}

void PlayerTcpConnection::maybeFinish()
{
    if (connection_.state() != ConnectionState::Closed) {
        return;
    }
    if (connection_.hasPending() || socket_->bytesToWrite() > 0) {
        return;
    }
    if (socket_->state() != QAbstractSocket::UnconnectedState) {
        socket_->disconnectFromHost();
    }
    emitClosed();
}

void PlayerTcpConnection::emitClosed()
{
    if (closedEmitted_) {
        return;
    }
    closedEmitted_ = true;
    socket_->disconnect(this);
    emit closed(connectionId_, static_cast<int>(connection_.closeReason()));
}

} // namespace spgs::transport
