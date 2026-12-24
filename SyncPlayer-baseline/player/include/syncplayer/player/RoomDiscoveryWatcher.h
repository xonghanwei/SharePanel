#pragma once

#include <QByteArray>
#include <QObject>
#include <QString>
#include <QVector>

#include <cstdint>

class QUdpSocket;
class QTimer;

namespace syncplayer::player {

// 单个房间的公开状态（来自服务端房间状态广播）。
struct RoomStatus {
    quint32 roomId = 0;
    bool hostPresent = false;
    bool hostOnline = false;
    QString hostName;
    int replicaCount = 0;
    int replicaOnlineCount = 0;

    bool occupied() const { return hostPresent || replicaCount > 0; }
};

// 监听服务端房间状态广播（UDP kDiscoveryPort 49100），解析后发给界面。
// 依据：docs/architecture/server-discovery.md §9、§10。
// 广播绑定失败或同机回环收不到广播时，用临时端口向服务端查询，应答会带回状态。
class RoomDiscoveryWatcher final : public QObject {
    Q_OBJECT

public:
    explicit RoomDiscoveryWatcher(QObject* parent = nullptr);
    ~RoomDiscoveryWatcher() override;

    bool start(quint16 port = 0);
    void stop();
    bool isListening() const;

    QString serverName() const { return serverName_; }
    // 非空时只接受该服务端标识的广播。
    void setExpectedServerId(const QString& serverId) { expectedServerId_ = serverId; }

signals:
    void roomsUpdated(const QVector<syncplayer::player::RoomStatus>& rooms, int maxRooms);

private:
    void onReadyRead();
    void onQueryReadyRead();
    void sendQuery();
    void applyStateDatagram(const QByteArray& datagram);

    QUdpSocket* socket_ = nullptr;
    QUdpSocket* querySocket_ = nullptr;
    QTimer* queryTimer_ = nullptr;
    quint16 port_ = 0;
    QByteArray key_;
    QString expectedServerId_;
    QString serverName_;
};

} // namespace syncplayer::player
