#pragma once

#include <QObject>
#include <QString>
#include <QTcpSocket>
#include <QTimer>

#include <cstddef>
#include <vector>

#include "syncplayer/sdk/ClientTransport.h"

namespace syncplayer::sdk {

// Qt5 客户端字节传输；PlayerClient 不直接依赖 Qt。
class QtTcpClientTransport : public QObject, public IClientTransport {
    Q_OBJECT

public:
    QtTcpClientTransport(QString host, quint16 port, QObject* parent = nullptr);
    ~QtTcpClientTransport() override;

    // 备用控制端口：主端口连接失败或超时后自动尝试。
    void setBackupPort(quint16 port);
    // 当前实际使用的端口。
    quint16 activePort() const;

    void setSink(IClientTransportSink* sink) override;
    bool open() override;
    void send(protocol::ByteView data) override;
    void close() override;
    bool isOpen() const override;

    // 模拟断线：立即中止，不发送 FIN。
    void abort();

    QTcpSocket& socket() noexcept { return socket_; }

private slots:
    void handleConnected();
    void handleReadyRead();
    void handleDisconnected();
    void handleError(QAbstractSocket::SocketError error);
    void handleConnectTimeout();

private:
    void notifyClosed(bool peerClosed);
    void connectToCurrentPort();
    void tryNextPort();

    QTcpSocket socket_;
    QString host_;
    quint16 port_ = 0;
    std::vector<quint16> ports_;
    std::size_t portIndex_ = 0;
    std::size_t attemptsLeft_ = 0;
    QTimer* connectTimer_ = nullptr;
    bool connecting_ = false;
    bool switchingPort_ = false;
    IClientTransportSink* sink_ = nullptr;
    bool closedNotified_ = false;
};

} // namespace syncplayer::sdk
