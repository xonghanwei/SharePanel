#include "transport/PlayerTcpServer.h"

#include <QHostAddress>
#include <QTcpSocket>
#include <QTimer>

#include "transport/PlayerTcpConnection.h"

namespace spgs::transport {

using namespace syncplayer::transport;

PlayerTcpServer::PlayerTcpServer(syncplayer::session::SessionService& service,
                                 QObject* parent)
    : QObject(parent)
    , service_(service)
{
    connect(&server_, &QTcpServer::newConnection, this, &PlayerTcpServer::handleNewConnection);
    tickTimer_ = new QTimer(this);
    connect(tickTimer_, &QTimer::timeout, this, &PlayerTcpServer::handleAutoTick);
    setAutoTickInterval(1000);
}

PlayerTcpServer::~PlayerTcpServer()
{
    close();
}

bool PlayerTcpServer::listen(const QHostAddress& address, quint16 port)
{
    return server_.listen(address, port);
}

void PlayerTcpServer::close()
{
    if (tickTimer_ != nullptr) {
        tickTimer_->stop();
    }
    server_.close();
    service_.stopAll(CloseReason::ServerShutdown);
    flushAll();
}

quint16 PlayerTcpServer::port() const
{
    return server_.serverPort();
}

bool PlayerTcpServer::isListening() const
{
    return server_.isListening();
}

void PlayerTcpServer::tick(syncplayer::protocol::MonoUs nowMonoUs)
{
    service_.tick(nowMonoUs);
    flushAll();
}

void PlayerTcpServer::setAutoTickInterval(int milliseconds)
{
    if (tickTimer_ == nullptr) {
        return;
    }
    if (milliseconds <= 0) {
        tickTimer_->stop();
        return;
    }
    tickTimer_->setInterval(milliseconds);
    tickTimer_->start();
}

void PlayerTcpServer::handleNewConnection()
{
    while (server_.hasPendingConnections()) {
        QTcpSocket* socket = server_.nextPendingConnection();
        if (socket == nullptr) {
            continue;
        }
        const qulonglong connectionId = nextConnectionId_++;
        Connection* connection = service_.attach(connectionId);
        if (connection == nullptr) {
            socket->abort();
            socket->deleteLater();
            continue;
        }

        auto* qtConnection = new PlayerTcpConnection(socket, *connection, this);
        connections_.insert(connectionId, qtConnection);
        connect(qtConnection, &PlayerTcpConnection::processed,
                this, &PlayerTcpServer::flushAll);
        connect(qtConnection, &PlayerTcpConnection::closed, this,
                [this, qtConnection](qulonglong id, int reason) {
                    connections_.remove(id);
                    service_.detach(id);
                    emit connectionClosed(id, reason);
                    qtConnection->deleteLater();
                });
        emit connectionOpened(connectionId);
        qtConnection->flush();
    }
}

void PlayerTcpServer::handleAutoTick()
{
    tick(steadyNowMonoUs());
}

void PlayerTcpServer::flushAll()
{
    const QList<PlayerTcpConnection*> snapshot = connections_.values();
    for (PlayerTcpConnection* connection : snapshot) {
        if (connection == nullptr) {
            continue;
        }
        const qulonglong connectionId = connection->connectionId();
        if (!connections_.contains(connectionId)) {
            continue;
        }
        connection->flush();
    }
}

} // namespace spgs::transport
