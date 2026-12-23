#include "SharePanel/Net/UdpDataChannel.h"

#include <QNetworkDatagram>
#include <QUdpSocket>

namespace sc {

class UdpDataChannelPrivate {
public:
    explicit UdpDataChannelPrivate(std::uint16_t bindPort)
        : bindPort(bindPort) {}

    std::uint16_t bindPort;
    QUdpSocket socket;
    UdpDataChannel::DatagramHandler handler;
    bool running = false;
};

UdpDataChannel::UdpDataChannel(std::uint16_t bindPort, QObject* parent)
    : QObject(parent),
      d(std::make_unique<UdpDataChannelPrivate>(bindPort)) {}

UdpDataChannel::~UdpDataChannel() = default;

bool UdpDataChannel::start() {
    if (d->running) {
        return true;
    }

    const QHostAddress anyIPv4(QHostAddress::AnyIPv4);
    if (d->bindPort != 0 && !d->socket.bind(anyIPv4, d->bindPort)) {
        return false;
    }
    if (d->bindPort == 0 && !d->socket.bind(anyIPv4, 0)) {
        return false;
    }

    QObject::connect(&d->socket, &QUdpSocket::readyRead, this, [this]() {
        while (d->socket.hasPendingDatagrams()) {
            QNetworkDatagram datagram = d->socket.receiveDatagram();
            const QByteArray payload = datagram.data();
            Bytes bytes(reinterpret_cast<const std::uint8_t*>(payload.constData()),
                        reinterpret_cast<const std::uint8_t*>(payload.constData()) + payload.size());
            const std::string host = datagram.senderAddress().toString().toStdString();
            if (d->handler) {
                d->handler(host, datagram.senderPort(), bytes);
            }
        }
    });

    d->running = true;
    return true;
}

void UdpDataChannel::stop() {
    if (!d->running) {
        return;
    }
    d->socket.close();
    d->running = false;
}

bool UdpDataChannel::isRunning() const {
    return d->running;
}

bool UdpDataChannel::send(const std::string& host, std::uint16_t port, const Bytes& datagram) {
    if (!d->running || datagram.empty()) {
        return false;
    }

    const QHostAddress address(QString::fromStdString(host));
    if (address.isNull()) {
        return false;
    }

    QByteArray payload(reinterpret_cast<const char*>(datagram.data()),
                       static_cast<qsizetype>(datagram.size()));
    return d->socket.writeDatagram(payload, address, port) == payload.size();
}

void UdpDataChannel::setDatagramHandler(DatagramHandler handler) {
    d->handler = std::move(handler);
}

std::uint16_t UdpDataChannel::localPort() const {
    return d->socket.localPort();
}

} // namespace sc
