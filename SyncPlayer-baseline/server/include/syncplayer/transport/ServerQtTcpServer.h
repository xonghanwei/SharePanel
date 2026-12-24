#pragma once

#include <QHash>
#include <QObject>
#include <QTcpServer>

#include "syncplayer/session/ServerSessionService.h"
#include "syncplayer/transport/MonoClock.h"

class QHostAddress;
class QTimer;

namespace syncplayer::transport {

class QtConnection;

// Qt5 TCP 适配器：只负责 socket 读写、连接编号与定时驱动会话层。
class ServerQtTcpServer : public QObject {
    Q_OBJECT

public:
    explicit ServerQtTcpServer(session::ServerSessionService& service, QObject* parent = nullptr);
    ~ServerQtTcpServer() override;

    bool listen(const QHostAddress& address, quint16 port = 0);
    // 第二个控制端口：与会话共用同一 SessionService 与连接编号，行为完全一致。
    bool listenSecondary(const QHostAddress& address, quint16 port = 0);
    void close();
    quint16 port() const;
    quint16 secondaryPort() const;
    bool isListening() const;
    bool isSecondaryListening() const;

    void tick(protocol::MonoUs nowMonoUs);
    void setAutoTickInterval(int milliseconds);
    // 旁路观察接线：只读完整帧，不影响既有收发；传 nullptr 即关闭。
    void setFrameTap(IFrameTap* tap);

signals:
    void connectionOpened(qulonglong connectionId);
    void connectionClosed(qulonglong connectionId, int reason);

private slots:
    void handleNewConnection();
    void handleSecondaryConnection();
    void handleAutoTick();

private:
    void acceptConnections(QTcpServer& server);
    void flushAll();

    session::ServerSessionService& service_;
    QTcpServer server_;
    QTcpServer secondaryServer_;
    QTimer* tickTimer_ = nullptr;
    QHash<qulonglong, QtConnection*> connections_;
    qulonglong nextConnectionId_ = 1;
    IFrameTap* frameTap_ = nullptr;
};

} // namespace syncplayer::transport
