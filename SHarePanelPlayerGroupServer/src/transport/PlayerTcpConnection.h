#pragma once

#include <QObject>

#include "syncplayer/transport/Connection.h"

class QTcpSocket;

namespace spgs::transport {

// Qt6 binding between one QTcpSocket and one SyncPlayer protocol Connection.
// Outbound frames are drained before the socket is closed.
class PlayerTcpConnection : public QObject {
    Q_OBJECT

public:
    PlayerTcpConnection(QTcpSocket* socket,
                        syncplayer::transport::Connection& connection,
                        QObject* parent = nullptr);
    ~PlayerTcpConnection() override;

    syncplayer::transport::Connection& connection() noexcept { return connection_; }
    qulonglong connectionId() const noexcept { return connectionId_; }
    void flush();
    bool drained() const;

signals:
    void closed(qulonglong connectionId, int reason);
    void processed();

private slots:
    void handleReadyRead();
    void handleBytesWritten(qint64 bytes);
    void handleDisconnected();

private:
    void maybeFinish();
    void emitClosed();

    QTcpSocket* socket_ = nullptr;
    syncplayer::transport::Connection& connection_;
    qulonglong connectionId_ = 0;
    bool closedEmitted_ = false;
};

} // namespace spgs::transport
