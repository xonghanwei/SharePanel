#include "syncplayer/transport/QtConnection.h"

#include <QByteArray>
#include <QTcpSocket>

#include <cstddef>
#include <utility>
#include <vector>

namespace syncplayer::transport {

QtConnection::QtConnection(QTcpSocket* socket, Connection& connection, QObject* parent)
    : QObject(parent)
    , socket_(socket)
    , connection_(connection)
    , connectionId_(connection.connectionId())
{
    socket_->setParent(this);
    connect(socket_, &QTcpSocket::readyRead, this, &QtConnection::handleReadyRead);
    connect(socket_, &QTcpSocket::bytesWritten, this, &QtConnection::handleBytesWritten);
    connect(socket_, &QTcpSocket::disconnected, this, &QtConnection::handleDisconnected);
    connect(socket_, &QTcpSocket::errorOccurred, this, [this](QAbstractSocket::SocketError) {
        if (connection_.state() != ConnectionState::Closed) {
            connection_.close(CloseReason::PeerClosed);
        }
        maybeFinish();
    });
}

QtConnection::~QtConnection() = default;

void QtConnection::flush()
{
    std::vector<std::uint8_t> frame;
    while (connection_.popFrame(frame)) {
        socket_->write(reinterpret_cast<const char*>(frame.data()),
                       static_cast<qint64>(frame.size()));
    }
    maybeFinish();
}

bool QtConnection::drained() const
{
    return !connection_.hasPending() && socket_->bytesToWrite() == 0;
}

void QtConnection::handleReadyRead()
{
    const QByteArray data = socket_->readAll();
    if (!data.isEmpty()) {
        connection_.feed(reinterpret_cast<const std::uint8_t*>(data.constData()),
                         static_cast<std::size_t>(data.size()));
    }
    flush();
    emit processed();
}

void QtConnection::handleBytesWritten(qint64)
{
    maybeFinish();
}

void QtConnection::handleDisconnected()
{
    if (connection_.state() != ConnectionState::Closed) {
        connection_.close(CloseReason::PeerClosed);
    }
    flush();
    emitClosed();
}

void QtConnection::maybeFinish()
{
    if (connection_.state() != ConnectionState::Closed) {
        return;
    }
    if (connection_.hasPending()) {
        return;
    }
    if (socket_->bytesToWrite() > 0) {
        return;
    }
    if (socket_->state() != QAbstractSocket::UnconnectedState) {
        socket_->disconnectFromHost();
    }
    emitClosed();
}

void QtConnection::emitClosed()
{
    if (closedEmitted_) {
        return;
    }
    closedEmitted_ = true;
    socket_->disconnect(this);
    emit closed(connectionId_, static_cast<int>(connection_.closeReason()));
}

} // namespace syncplayer::transport
