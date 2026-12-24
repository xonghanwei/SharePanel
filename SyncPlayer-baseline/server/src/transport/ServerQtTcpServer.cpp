#include "syncplayer/transport/ServerQtTcpServer.h"

#include <QHostAddress>
#include <QTcpSocket>
#include <QTimer>

#include "syncplayer/transport/QtConnection.h"

namespace syncplayer::transport {

ServerQtTcpServer::ServerQtTcpServer(session::ServerSessionService& service, QObject* parent)
    : QObject(parent)
    , service_(service)
{
    connect(&server_, &QTcpServer::newConnection, this, &ServerQtTcpServer::handleNewConnection);
    connect(&secondaryServer_, &QTcpServer::newConnection, this,
            &ServerQtTcpServer::handleSecondaryConnection);
    tickTimer_ = new QTimer(this);
    connect(tickTimer_, &QTimer::timeout, this, &ServerQtTcpServer::handleAutoTick);
    setAutoTickInterval(1000);
}

ServerQtTcpServer::~ServerQtTcpServer()
{
    close();
}

bool ServerQtTcpServer::listen(const QHostAddress& address, quint16 port)
{
    return server_.listen(address, port);
}

bool ServerQtTcpServer::listenSecondary(const QHostAddress& address, quint16 port)
{
    if (secondaryServer_.isListening()) {
        secondaryServer_.close();
    }
    return secondaryServer_.listen(address, port);
}

void ServerQtTcpServer::close()
{
    if (tickTimer_ != nullptr) {
        tickTimer_->stop();
    }
    server_.close();
    secondaryServer_.close();
    service_.stopAll(CloseReason::ServerShutdown);
    flushAll();
}

quint16 ServerQtTcpServer::port() const
{
    return server_.serverPort();
}

quint16 ServerQtTcpServer::secondaryPort() const
{
    return secondaryServer_.serverPort();
}

bool ServerQtTcpServer::isListening() const
{
    return server_.isListening();
}

bool ServerQtTcpServer::isSecondaryListening() const
{
    return secondaryServer_.isListening();
}

void ServerQtTcpServer::tick(protocol::MonoUs nowMonoUs)
{
    service_.tick(nowMonoUs);
    flushAll();
}

void ServerQtTcpServer::setAutoTickInterval(int milliseconds)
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

void ServerQtTcpServer::setFrameTap(IFrameTap* tap)
{
    frameTap_ = tap;
    for (QtConnection* qtConnection : connections_) {
        qtConnection->connection().setFrameTap(tap);
    }
}

void ServerQtTcpServer::handleNewConnection()
{
    acceptConnections(server_);
}

void ServerQtTcpServer::handleSecondaryConnection()
{
    acceptConnections(secondaryServer_);
}

void ServerQtTcpServer::acceptConnections(QTcpServer& server)
{
    while (server.hasPendingConnections()) {
        QTcpSocket* socket = server.nextPendingConnection();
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

        connection->setFrameTap(frameTap_);
        // 记录对端地址：同一设备重连/轮询时，会话层据此替换旧绑定，避免幽灵成员。
        connection->setPeerAddress(socket->peerAddress().toString().toStdString());
        auto* qtConnection = new QtConnection(socket, *connection, this);
        connections_.insert(connectionId, qtConnection);
        connect(qtConnection, &QtConnection::processed, this, &ServerQtTcpServer::flushAll);
        connect(qtConnection, &QtConnection::closed, this,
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

void ServerQtTcpServer::handleAutoTick()
{
    tick(steadyNowMonoUs());
}

void ServerQtTcpServer::flushAll()
{
    const QList<QtConnection*> snapshot = connections_.values();
    for (QtConnection* connection : snapshot) {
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

} // namespace syncplayer::transport
