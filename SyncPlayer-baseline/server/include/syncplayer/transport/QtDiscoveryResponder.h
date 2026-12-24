#pragma once

#include <QByteArray>
#include <QObject>
#include <QString>
#include <QtGlobal>

#include <functional>

#include "syncplayer/protocol/Discovery.h"

class QTimer;
class QUdpSocket;

namespace syncplayer::transport {

// UDP 服务发现应答器：监听固定端口，收到带宽鉴权标签/签名/加密的 JSON 请求后，
// 回复当前控制端口、备用端口、文件端口、HTTP 端口与灯光文件端口。
class QtDiscoveryResponder final : public QObject {
    Q_OBJECT

public:
    explicit QtDiscoveryResponder(QObject* parent = nullptr);
    ~QtDiscoveryResponder() override;

    // 绑定所有网卡，保证能收到局域网广播。
    bool start(quint16 port, QString* error = nullptr);
    void stop();
    bool isListening() const;
    quint16 port() const;

    // 应答内容：主监听、备用监听、素材文件、HTTP 管理、灯光文件端口。
    void setPorts(quint16 controlPort, quint16 backupPort, quint16 filePort,
                  quint16 httpPort, quint16 lightingFilePort);
    void setServerName(const QString& name);

    // 房间状态广播：provider 在界面线程被调用，返回当前快照；interval<=0 关闭。
    void setStateProvider(std::function<protocol::DiscoveryState()> provider);
    void setBroadcastInterval(int milliseconds);

private slots:
    void handlePendingDatagrams();
    void broadcastState();

private:
    void broadcastDatagram(const QByteArray& datagram, quint16 port);

    QUdpSocket* socket_ = nullptr;
    QTimer* stateTimer_ = nullptr;
    std::function<protocol::DiscoveryState()> stateProvider_;
    int broadcastIntervalMs_ = 0;
    quint16 port_ = 0;
    quint16 controlPort_ = 0;
    quint16 backupPort_ = 0;
    quint16 filePort_ = 0;
    quint16 httpPort_ = 0;
    quint16 lightingFilePort_ = 0;
    QString serverName_;
    QByteArray sharedKey_;
};

} // namespace syncplayer::transport
