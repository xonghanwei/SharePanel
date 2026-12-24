#include "syncplayer/lighting_ui/ArtNetInput.h"

#include <QDateTime>
#include <QElapsedTimer>
#include <QHostAddress>
#include <QNetworkDatagram>
#include <QUdpSocket>

#include <cstring>

namespace syncplayer::lighting_ui {
namespace {

constexpr int kArtDmxHeaderBytes = 18;
constexpr int kDmxChannels = 512;
constexpr quint16 kArtDmxOpCode = 0x5000;

} // namespace

ArtNetInput::ArtNetInput(QObject* parent)
    : QObject(parent)
    , rateTimer_(new QElapsedTimer())
{
}

ArtNetInput::~ArtNetInput()
{
    stop();
    delete rateTimer_;
}

bool ArtNetInput::start(const QString& bindAddress, quint16 port,
                        const QList<quint16>& universes, QString* detail)
{
    stop();

    QHostAddress address;
    if (bindAddress.isEmpty() || bindAddress == QStringLiteral("0.0.0.0")) {
        address = QHostAddress::AnyIPv4;
    } else if (!address.setAddress(bindAddress)) {
        lastError_ = QStringLiteral("无效的监听地址: %1").arg(bindAddress);
        if (detail != nullptr) {
            *detail = lastError_;
        }
        return false;
    }

    socket_ = new QUdpSocket(this);
    if (!socket_->bind(address, port)) {
        lastError_ = QStringLiteral("绑定 %1:%2 失败: %3（端口可能被其他录制器/灯控软件占用）")
                         .arg(bindAddress.isEmpty() ? QStringLiteral("0.0.0.0") : bindAddress)
                         .arg(port)
                         .arg(socket_->errorString());
        if (detail != nullptr) {
            *detail = lastError_;
        }
        socket_->deleteLater();
        socket_ = nullptr;
        return false;
    }

    connect(socket_, &QUdpSocket::readyRead, this, &ArtNetInput::onReadyRead);

    universes_ = universes;
    cache_.clear();
    lastArrivalMs_.clear();
    stats_ = ArtNetInputStats();
    ratePackets_ = 0;
    rateTimer_->start();
    lastError_.clear();
    return true;
}

void ArtNetInput::stop()
{
    if (socket_ == nullptr) {
        return;
    }
    disconnect(socket_, nullptr, this, nullptr);
    socket_->close();
    delete socket_;
    socket_ = nullptr;
}

bool ArtNetInput::hasData() const
{
    return !cache_.isEmpty();
}

QByteArray ArtNetInput::latest(quint16 universe) const
{
    const auto iterator = cache_.constFind(universe);
    if (iterator != cache_.constEnd()) {
        return iterator.value();
    }
    return QByteArray(kDmxChannels, '\0');
}

ArtNetInputStats ArtNetInput::stats() const
{
    return stats_;
}

bool ArtNetInput::parseArtDmx(const QByteArray& datagram, quint16* universe,
                              QByteArray* dmx, QString* detail)
{
    if (datagram.size() < kArtDmxHeaderBytes) {
        if (detail != nullptr) {
            *detail = QStringLiteral("Art-Net 包长度不足");
        }
        return false;
    }
    const auto* data = reinterpret_cast<const unsigned char*>(datagram.constData());
    if (std::memcmp(data, "Art-Net", 7) != 0 || data[7] != 0) {
        if (detail != nullptr) {
            *detail = QStringLiteral("Art-Net 魔数不匹配");
        }
        return false;
    }
    const quint16 opCode = static_cast<quint16>(data[8]) |
        (static_cast<quint16>(data[9]) << 8);
    if (opCode != kArtDmxOpCode) {
        if (detail != nullptr) {
            *detail = QStringLiteral("不是 ArtDMX 包");
        }
        return false;
    }
    const quint16 protocol = (static_cast<quint16>(data[10]) << 8) | data[11];
    if (protocol < 14) {
        if (detail != nullptr) {
            *detail = QStringLiteral("Art-Net 协议版本过低");
        }
        return false;
    }

    const quint8 subUni = data[14];
    const quint8 net = static_cast<quint8>(data[15] & 0x7Fu);
    const int declaredLength = (static_cast<int>(data[16]) << 8) | data[17];
    if (declaredLength <= 0) {
        if (detail != nullptr) {
            *detail = QStringLiteral("ArtDMX 通道数为 0");
        }
        return false;
    }

    const int available = datagram.size() - kArtDmxHeaderBytes;
    const int copyLength = qMin(qMin(declaredLength, kDmxChannels), available);
    QByteArray channels(kDmxChannels, '\0');
    if (copyLength > 0) {
        std::memcpy(channels.data(), data + kArtDmxHeaderBytes,
                    static_cast<std::size_t>(copyLength));
    }

    if (universe != nullptr) {
        *universe = static_cast<quint16>((static_cast<quint16>(net) << 8) | subUni);
    }
    if (dmx != nullptr) {
        *dmx = channels;
    }
    return true;
}

void ArtNetInput::onReadyRead()
{
    if (socket_ == nullptr) {
        return;
    }
    bool cacheChanged = false;
    while (socket_->hasPendingDatagrams()) {
        const QNetworkDatagram datagram = socket_->receiveDatagram();
        quint16 universe = 0;
        QByteArray channels;
        if (!parseArtDmx(datagram.data(), &universe, &channels)) {
            continue;
        }
        if (!universes_.isEmpty() && !universes_.contains(universe)) {
            continue;
        }
        cache_.insert(universe, channels);
        lastArrivalMs_.insert(universe, QDateTime::currentMSecsSinceEpoch());
        ++stats_.totalPackets;
        stats_.lastPacketMs = QDateTime::currentMSecsSinceEpoch();
        cacheChanged = true;
    }
    if (!cacheChanged) {
        return;
    }
    updateRate();
    emit statsChanged();
}

void ArtNetInput::updateRate()
{
    if (!rateTimer_->isValid()) {
        rateTimer_->start();
        ratePackets_ = stats_.totalPackets;
        return;
    }
    const qint64 elapsed = rateTimer_->elapsed();
    if (elapsed < 250) {
        return;
    }
    stats_.packetsPerSecond =
        static_cast<double>(stats_.totalPackets - ratePackets_) * 1000.0 /
        static_cast<double>(elapsed);
    ratePackets_ = stats_.totalPackets;
    rateTimer_->restart();
}

} // namespace syncplayer::lighting_ui
