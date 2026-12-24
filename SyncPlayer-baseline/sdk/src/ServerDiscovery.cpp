#include "syncplayer/sdk/ServerDiscovery.h"

#include <QByteArray>
#include <QElapsedTimer>
#include <QHostAddress>
#include <QList>
#include <QNetworkDatagram>
#include <QNetworkInterface>
#include <QUdpSocket>

#include <string>

#include "syncplayer/protocol/Discovery.h"
#include "syncplayer/sdk/DiscoveryProtocol.h"

namespace syncplayer::sdk {

namespace {

void addTarget(QList<QHostAddress>& targets, const QHostAddress& address)
{
    if (address.isNull()) {
        return;
    }
    for (const QHostAddress& existing : targets) {
        if (existing == address) {
            return;
        }
    }
    targets.push_back(address);
}

QList<QHostAddress> discoveryTargets()
{
    QList<QHostAddress> targets;
    // 全局广播 + 本机回环（同机部署也能发现）；再补各网卡的子网广播地址，
    // 兼容屏蔽 255.255.255.255 的网络环境。
    addTarget(targets, QHostAddress(QHostAddress::Broadcast));
    addTarget(targets, QHostAddress(QHostAddress::LocalHost));
    for (const QNetworkInterface& interface : QNetworkInterface::allInterfaces()) {
        const auto flags = interface.flags();
        if (!(flags & QNetworkInterface::IsUp) ||
            !(flags & QNetworkInterface::IsRunning) ||
            !(flags & QNetworkInterface::CanBroadcast)) {
            continue;
        }
        for (const QNetworkAddressEntry& entry : interface.addressEntries()) {
            if (entry.ip().protocol() == QAbstractSocket::IPv4Protocol) {
                addTarget(targets, entry.broadcast());
            }
        }
    }
    return targets;
}

} // namespace

bool discoverServer(std::uint16_t discoveryPort, int timeoutMs,
                    const QString& role, const QString& mac,
                    DiscoveredServer* result)
{
    if (discoveryPort == 0 || result == nullptr || timeoutMs <= 0) {
        return false;
    }
    QUdpSocket socket;
    if (!socket.bind(QHostAddress::AnyIPv4, 0, QUdpSocket::DontShareAddress)) {
        return false;
    }

    const QByteArray key = discovery::sharedKey();
    protocol::DiscoveryRequest request;
    request.role = role.toStdString();
    request.mac = mac.toStdString();
    request.nonce = discovery::randomNonceHex().toStdString();
    const QByteArray datagram = discovery::makeRequest(request, key);
    const QByteArray expectedNonce =
        QByteArray::fromStdString(request.nonce);

    bool sent = false;
    for (const QHostAddress& target : discoveryTargets()) {
        if (socket.writeDatagram(datagram, target, discoveryPort) >= 0) {
            sent = true;
        }
    }
    if (!sent) {
        return false;
    }

    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < timeoutMs) {
        const int remaining = timeoutMs - static_cast<int>(timer.elapsed());
        if (remaining <= 0) {
            break;
        }
        if (!socket.waitForReadyRead(remaining)) {
            break;
        }
        while (socket.hasPendingDatagrams()) {
            const QNetworkDatagram replyDatagram = socket.receiveDatagram();
            protocol::DiscoveryReply reply;
            if (!discovery::parseReply(replyDatagram.data(), key, &reply)) {
                continue;
            }
            // nonce 必须与本次请求一致，避免收到过期/其他实例的应答。
            if (QByteArray::fromStdString(reply.nonce) != expectedNonce) {
                continue;
            }
            const QHostAddress sender = replyDatagram.senderAddress();
            if (sender.isNull()) {
                continue;
            }
            result->host = sender.toString();
            result->controlPort = reply.controlPort;
            result->backupPort = reply.backupPort;
            result->filePort = reply.filePort;
            result->httpPort = reply.httpPort;
            result->lightingFilePort = reply.lightingFilePort;
            result->name = QString::fromStdString(reply.name);
            return true;
        }
    }
    return false;
}

} // namespace syncplayer::sdk
