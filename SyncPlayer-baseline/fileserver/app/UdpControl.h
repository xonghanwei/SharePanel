#pragma once

#include <QHash>
#include <QHostAddress>
#include <QObject>
#include <QString>

#include <functional>

class QTimer;
class QUdpSocket;

namespace syncplayer::fileserver::app {

// 独立 fileserver 的 UDP 控制面：
// - server 模式：接收 refresh（重扫）指令，回复结果，并通知已注册的客户端 fileserver 同步；
// - client 模式：周期向服务端注册，接收 sync 指令后触发本地同步；
// - 两种模式都支持 status 查询。
class UdpControl final : public QObject {
    Q_OBJECT

public:
    enum class Mode {
        Server,
        Client,
    };

    explicit UdpControl(QObject* parent = nullptr);

    bool listen(const QString& bindAddress, quint16 port, QString* error);
    void setMode(Mode mode) { mode_ = mode; }
    void setToken(const QString& token) { token_ = token; }

    // status 快照由宿主提供（root、revision、素材数量等）。
    void setStatusProvider(std::function<QJsonObject()> provider);
    // server：执行重扫；返回 false 时 error 写入原因。
    void setRefreshHandler(std::function<bool(QString* error)> handler);
    // client：执行一次同步。
    void setSyncHandler(std::function<void()> handler);
    // client：服务端 fileserver 的 UDP 地址，用于注册。
    void setServerTarget(const QString& host, quint16 port);
    void startRegistration(int intervalMs);

private:
    struct Peer {
        QHostAddress address;
        quint16 port = 0;
        qint64 lastSeenMs = 0;
    };

    void onReadyRead();
    void handleDatagram(const QByteArray& data, const QHostAddress& sender, quint16 senderPort);
    void sendRegister();
    void sendJson(const QJsonObject& object, const QHostAddress& address, quint16 port);
    void notifyClients();
    bool authorized(const QJsonObject& object) const;

    Mode mode_ = Mode::Server;
    QUdpSocket* socket_ = nullptr;
    QTimer* registerTimer_ = nullptr;
    QString token_;
    QString serverHost_;
    quint16 serverPort_ = 0;
    quint16 localPort_ = 0;
    QHash<QString, Peer> peers_;
    std::function<QJsonObject()> statusProvider_;
    std::function<bool(QString*)> refreshHandler_;
    std::function<void()> syncHandler_;
};

} // namespace syncplayer::fileserver::app
