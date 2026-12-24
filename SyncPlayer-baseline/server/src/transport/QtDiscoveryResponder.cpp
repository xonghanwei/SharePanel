#include "syncplayer/transport/QtDiscoveryResponder.h"

#include <QHostAddress>
#include <QList>
#include <QNetworkDatagram>
#include <QNetworkInterface>
#include <QTimer>
#include <QUdpSocket>

#include <utility>

#include "syncplayer/protocol/Discovery.h"
#include "syncplayer/sdk/DiscoveryProtocol.h"

namespace syncplayer::transport {

QtDiscoveryResponder::QtDiscoveryResponder(QObject* parent)
    : QObject(parent)
    , stateTimer_(new QTimer(this))
{
    stateTimer_->setTimerType(Qt::CoarseTimer);
    connect(stateTimer_, &QTimer::timeout, this,
            &QtDiscoveryResponder::broadcastState);
}

QtDiscoveryResponder::~QtDiscoveryResponder()
{
    stop();
}

bool QtDiscoveryResponder::start(quint16 port, QString* error)
{
    if (port == 0) {
        if (error != nullptr) {
            *error = QStringLiteral("发现端口不能为 0");
        }
        return false;
    }
    if (socket_ != nullptr && socket_->isOpen() && port_ == port) {
        return true;
    }
    stop();
    sharedKey_ = sdk::discovery::sharedKey();
    socket_ = new QUdpSocket(this);
    // 绑定 AnyIPv4 才能接收 255.255.255.255 与子网广播。
    // 与客户端监听共享端口：客户端只收广播，需 ShareAddress 才能与
    // 服务端（同机多开时还有其它终端）同时绑定 49100。
    if (!socket_->bind(QHostAddress::AnyIPv4, port,
                       QUdpSocket::ShareAddress | QUdpSocket::ReuseAddressHint)) {
        if (error != nullptr) {
            *error = socket_->errorString();
        }
        delete socket_;
        socket_ = nullptr;
        return false;
    }
    connect(socket_, &QUdpSocket::readyRead, this,
            &QtDiscoveryResponder::handlePendingDatagrams);
    port_ = port;
    if (broadcastIntervalMs_ > 0) {
        stateTimer_->start(broadcastIntervalMs_);
    }
    return true;
}

void QtDiscoveryResponder::stop()
{
    if (stateTimer_ != nullptr) {
        stateTimer_->stop();
    }
    if (socket_ == nullptr) {
        return;
    }
    socket_->close();
    delete socket_;
    socket_ = nullptr;
    port_ = 0;
}

bool QtDiscoveryResponder::isListening() const
{
    return socket_ != nullptr && socket_->isOpen();
}

quint16 QtDiscoveryResponder::port() const
{
    return port_;
}

void QtDiscoveryResponder::setPorts(quint16 controlPort, quint16 backupPort,
                                    quint16 filePort, quint16 httpPort,
                                    quint16 lightingFilePort)
{
    controlPort_ = controlPort;
    backupPort_ = backupPort;
    filePort_ = filePort;
    httpPort_ = httpPort;
    lightingFilePort_ = lightingFilePort;
}

void QtDiscoveryResponder::setServerName(const QString& name)
{
    serverName_ = name;
}

void QtDiscoveryResponder::setStateProvider(
    std::function<protocol::DiscoveryState()> provider)
{
    stateProvider_ = std::move(provider);
}

void QtDiscoveryResponder::setBroadcastInterval(int milliseconds)
{
    broadcastIntervalMs_ = milliseconds > 0 ? milliseconds : 0;
    if (stateTimer_ == nullptr) {
        return;
    }
    if (broadcastIntervalMs_ == 0 || !isListening()) {
        stateTimer_->stop();
        return;
    }
    stateTimer_->start(broadcastIntervalMs_);
}

void QtDiscoveryResponder::broadcastDatagram(const QByteArray& datagram, quint16 port)
{
    if (socket_ == nullptr || port == 0) {
        return;
    }
    QList<QHostAddress> targets;
    const auto addTarget = [&targets](const QHostAddress& address) {
        if (address.isNull()) {
            return;
        }
        if (!targets.contains(address)) {
            targets.push_back(address);
        }
    };
    addTarget(QHostAddress(QHostAddress::Broadcast));
    addTarget(QHostAddress(QHostAddress::LocalHost));
    for (const QNetworkInterface& interface : QNetworkInterface::allInterfaces()) {
        const auto flags = interface.flags();
        if (!(flags & QNetworkInterface::IsUp) ||
            !(flags & QNetworkInterface::IsRunning) ||
            !(flags & QNetworkInterface::CanBroadcast)) {
            continue;
        }
        for (const QNetworkAddressEntry& entry : interface.addressEntries()) {
            if (entry.ip().protocol() == QAbstractSocket::IPv4Protocol) {
                addTarget(entry.broadcast());
            }
        }
    }
    for (const QHostAddress& target : targets) {
        (void)socket_->writeDatagram(datagram, target, port);
    }
}

void QtDiscoveryResponder::broadcastState()
{
    if (socket_ == nullptr || stateProvider_ == nullptr || port_ == 0) {
        return;
    }
    const QByteArray datagram =
        sdk::discovery::makeState(stateProvider_(), sharedKey_);
    // 文档规定请求、应答与房间状态广播统一走固定端口 49100。
    // 依据：docs/architecture/server-discovery.md §9、§10。
    broadcastDatagram(datagram, port_);
}

void QtDiscoveryResponder::handlePendingDatagrams()
{
    if (socket_ == nullptr) {
        return;
    }
    while (socket_->hasPendingDatagrams()) {
        const QNetworkDatagram datagram = socket_->receiveDatagram();
        protocol::DiscoveryRequest request;
        if (!sdk::discovery::parseRequest(datagram.data(), sharedKey_,
                                          &request)) {
            // 标签、版本、签名或加密校验失败：不是本协议的请求，静默忽略。
            continue;
        }
        protocol::DiscoveryReply reply;
        reply.serverId = serverName_.toStdString();
        reply.name = serverName_.toStdString();
        reply.controlPort = controlPort_;
        reply.backupPort = backupPort_;
        reply.filePort = filePort_;
        reply.httpPort = httpPort_;
        reply.lightingFilePort = lightingFilePort_;
        reply.nonce = request.nonce;
        const QByteArray response = sdk::discovery::makeReply(reply, sharedKey_);
        (void)socket_->writeDatagram(response, datagram.senderAddress(),
                                     datagram.senderPort());
        // 同机客户端无法可靠收到回环广播：查询应答顺带回传一份房间状态，
        // 供本机终端实时刷新房间人数与占用。
        if (stateProvider_ != nullptr) {
            const QByteArray stateDatagram =
                sdk::discovery::makeState(stateProvider_(), sharedKey_);
            (void)socket_->writeDatagram(stateDatagram, datagram.senderAddress(),
                                         datagram.senderPort());
        }
    }
}

} // namespace syncplayer::transport
