#pragma once

#include <QObject>

#include "syncplayer/transport/Connection.h"

class QTcpSocket;

namespace syncplayer::transport {

// 一条 QTcpSocket 与一个 Connection 的绑定；关闭时先排空发送队列。
class QtConnection : public QObject {
    Q_OBJECT

public:
    QtConnection(QTcpSocket* socket, Connection& connection, QObject* parent = nullptr);
    ~QtConnection() override;

    Connection& connection() noexcept { return connection_; }
    qulonglong connectionId() const noexcept { return connectionId_; }
    void flush();
    bool drained() const;

signals:
    void closed(qulonglong connectionId, int reason);
    // 一次入站处理完成；服务端据此刷新其他被关闭连接的发送队列。
    void processed();

private slots:
    void handleReadyRead();
    void handleBytesWritten(qint64 bytes);
    void handleDisconnected();

private:
    void maybeFinish();
    void emitClosed();

    QTcpSocket* socket_;
    Connection& connection_;
    qulonglong connectionId_ = 0;
    bool closedEmitted_ = false;
};

} // namespace syncplayer::transport
