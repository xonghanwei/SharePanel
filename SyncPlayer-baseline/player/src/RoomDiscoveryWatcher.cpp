#include "syncplayer/player/RoomDiscoveryWatcher.h"

#include <QHostAddress>
#include <QNetworkDatagram>
#include <QTimer>
#include <QUdpSocket>

#include "syncplayer/protocol/Discovery.h"
#include "syncplayer/sdk/DiscoveryProtocol.h"
#include "syncplayer/log/Log.h"

namespace syncplayer::player {

RoomDiscoveryWatcher::RoomDiscoveryWatcher(QObject* parent)
    : QObject(parent)
    , key_(sdk::discovery::sharedKey())
{
}

RoomDiscoveryWatcher::~RoomDiscoveryWatcher()
{
    stop();
}

bool RoomDiscoveryWatcher::start(quint16 port)
{
    if (socket_ != nullptr || querySocket_ != nullptr) {
        return true;
    }
    // 文档规定房间状态广播与发现请求/应答共用固定端口 49100。
    // 依据：docs/architecture/server-discovery.md §9、§10。
    port_ = port != 0 ? port : protocol::kDiscoveryPort;
    auto* socket = new QUdpSocket(this);
    // 只收不发，因此可以和同机其它终端共享绑定该端口。
    if (socket->bind(QHostAddress::AnyIPv4, port_,
                     QUdpSocket::ShareAddress | QUdpSocket::ReuseAddressHint)) {
        socket_ = socket;
        connect(socket_, &QUdpSocket::readyRead, this,
                &RoomDiscoveryWatcher::onReadyRead);
    } else {
        // 广播端口被独占不阻塞查询兜底。
        delete socket;
    }

    // 同机回环广播可能收不到：用临时端口向 127.0.0.1 查询，
    // 服务端应答时会附带一份房间状态（见 QtDiscoveryResponder）。
    querySocket_ = new QUdpSocket(this);
    connect(querySocket_, &QUdpSocket::readyRead, this,
            &RoomDiscoveryWatcher::onQueryReadyRead);
    queryTimer_ = new QTimer(this);
    queryTimer_->setTimerType(Qt::CoarseTimer);
    queryTimer_->setInterval(2000);
    connect(queryTimer_, &QTimer::timeout, this,
            &RoomDiscoveryWatcher::sendQuery);
    queryTimer_->start();
    sendQuery();
    return socket_ != nullptr || querySocket_ != nullptr;
}

void RoomDiscoveryWatcher::stop()
{
    if (queryTimer_ != nullptr) {
        queryTimer_->stop();
        delete queryTimer_;
        queryTimer_ = nullptr;
    }
    if (socket_ != nullptr) {
        socket_->close();
        delete socket_;
        socket_ = nullptr;
    }
    if (querySocket_ != nullptr) {
        querySocket_->close();
        delete querySocket_;
        querySocket_ = nullptr;
    }
}

bool RoomDiscoveryWatcher::isListening() const
{
    return socket_ != nullptr || querySocket_ != nullptr;
}

void RoomDiscoveryWatcher::sendQuery()
{
    if (querySocket_ == nullptr) {
        return;
    }
    protocol::DiscoveryRequest request;
    request.role = "replica";
    request.mac = "00:00:00:00:00:00";
    request.name = "room-status-watcher";
    request.nonce = sdk::discovery::randomNonceHex().toStdString();
    const QByteArray datagram = sdk::discovery::makeRequest(request, key_);
    (void)querySocket_->writeDatagram(datagram,
                                      QHostAddress(QHostAddress::LocalHost), port_);
}

void RoomDiscoveryWatcher::onQueryReadyRead()
{
    if (querySocket_ == nullptr) {
        return;
    }
    while (querySocket_->hasPendingDatagrams()) {
        const QNetworkDatagram datagram = querySocket_->receiveDatagram();
        applyStateDatagram(datagram.data());
    }
}

void RoomDiscoveryWatcher::onReadyRead()
{
    if (socket_ == nullptr) {
        return;
    }
    while (socket_->hasPendingDatagrams()) {
        const QNetworkDatagram datagram = socket_->receiveDatagram();
        applyStateDatagram(datagram.data());
    }
}

void RoomDiscoveryWatcher::applyStateDatagram(const QByteArray& datagram)
{
    protocol::DiscoveryState state;
    if (!sdk::discovery::parseState(datagram, key_, &state)) {
        return;
    }
    const QString serverId = QString::fromStdString(state.serverId);
    if (!expectedServerId_.isEmpty() && serverId != expectedServerId_) {
        return;
    }
    serverName_ = QString::fromStdString(state.name);
    QVector<RoomStatus> rooms;
    rooms.reserve(static_cast<int>(state.rooms.size()));
    for (const protocol::DiscoveryRoomState& room : state.rooms) {
        RoomStatus status;
        status.roomId = room.roomId;
        status.hostPresent = room.hostPresent;
        status.hostOnline = room.hostOnline;
        status.hostName = QString::fromStdString(room.hostName);
        status.replicaCount = room.replicaCount;
        status.replicaOnlineCount = room.replicaOnlineCount;
        rooms.push_back(std::move(status));
    }
    emit roomsUpdated(rooms, int(state.maxRooms));
    SP_LOG_INFO(QStringLiteral("Room"),
                QStringLiteral("房间状态广播：rooms=%1 maxRooms=%2")
                    .arg(rooms.size())
                    .arg(state.maxRooms));
}

} // namespace syncplayer::player
