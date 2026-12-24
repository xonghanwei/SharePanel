#pragma once

#include <QHash>
#include <QObject>
#include <QTcpServer>

#include "syncplayer/session/SessionService.h"
#include "syncplayer/transport/MonoClock.h"

class QHostAddress;
class QTimer;

namespace spgs::transport {

class PlayerTcpConnection;

// Qt6 TCP adapter for the player data plane. It only drives sockets and the
// periodic tick; room/session logic stays in the pure C++ core libraries.
class PlayerTcpServer : public QObject {
    Q_OBJECT

public:
    explicit PlayerTcpServer(syncplayer::session::SessionService& service,
                             QObject* parent = nullptr);
    ~PlayerTcpServer() override;

    bool listen(const QHostAddress& address, quint16 port = 0);
    void close();
    quint16 port() const;
    bool isListening() const;

    void tick(syncplayer::protocol::MonoUs nowMonoUs);
    void setAutoTickInterval(int milliseconds);

signals:
    void connectionOpened(qulonglong connectionId);
    void connectionClosed(qulonglong connectionId, int reason);

private slots:
    void handleNewConnection();
    void handleAutoTick();

private:
    void flushAll();

    syncplayer::session::SessionService& service_;
    QTcpServer server_;
    QTimer* tickTimer_ = nullptr;
    QHash<qulonglong, PlayerTcpConnection*> connections_;
    qulonglong nextConnectionId_ = 1;
};

} // namespace spgs::transport
