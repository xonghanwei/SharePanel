#include "discovery.h"

#include "log.h"

#include <QDateTime>
#include <QHostAddress>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkDatagram>
#include <QNetworkInterface>
#include <QTimer>
#include <QUdpSocket>

#include <algorithm>

namespace {
constexpr int kBeaconIntervalMs = 2000;
constexpr int kOfflineAfterMs = 8000;
constexpr int kForgetAfterMs = 300000;
const char *kMagic = "FileServerNode";

QString detectLocalAddress()
{
    const QList<QNetworkInterface> interfaces = QNetworkInterface::allInterfaces();
    for (const QNetworkInterface &nif : interfaces) {
        const auto flags = nif.flags();
        if (!(flags & QNetworkInterface::IsUp) || !(flags & QNetworkInterface::IsRunning)
            || (flags & QNetworkInterface::IsLoopBack))
            continue;
        for (const QNetworkAddressEntry &entry : nif.addressEntries()) {
            const QHostAddress address = entry.ip();
            if (address.protocol() == QAbstractSocket::IPv4Protocol
                && !address.isLoopback())
                return address.toString();
        }
    }
    return QStringLiteral("127.0.0.1");
}
} // namespace

Discovery::Discovery(const QString &nodeId, const QString &nodeSn, const QString &nodeName,
                     quint16 protoPort, quint16 httpPort, quint16 discoveryPort,
                     const QStringList &seeds, qint64 joinedMs, QObject *parent)
    : QThread(parent),
      m_nodeId(nodeId),
      m_nodeSn(nodeSn),
      m_protoPort(protoPort),
      m_httpPort(httpPort),
      m_port(discoveryPort),
      m_startedMs(QDateTime::currentMSecsSinceEpoch()),
      m_joinedMs(joinedMs > 0 ? joinedMs : QDateTime::currentMSecsSinceEpoch()),
      m_nodeName(nodeName),
      m_seeds(seeds)
{
    m_localAddress = detectLocalAddress();
    for (const QHostAddress &address : QNetworkInterface::allAddresses()) {
        if (address.protocol() == QAbstractSocket::IPv4Protocol && !m_localAddresses.contains(address))
            m_localAddresses.append(address);
    }
    const QHostAddress self(m_localAddress);
    if (!m_localAddresses.contains(self))
        m_localAddresses.append(self);
}

void Discovery::setNodeName(const QString &name)
{
    QMutexLocker locker(&m_mutex);
    m_nodeName = name;
}

QString Discovery::nodeName() const
{
    QMutexLocker locker(&m_mutex);
    return m_nodeName;
}

Discovery::~Discovery()
{
    stop();
}

void Discovery::stop()
{
    requestInterruption();
    quit();
    wait(3000);
}

QString Discovery::normalizeSeed(const QString &spec, quint16 defaultPort)
{
    QString seed = spec.trimmed();
    if (seed.isEmpty())
        return seed;
    if (!seed.contains(QLatin1Char(':')))
        seed += QLatin1Char(':') + QString::number(defaultPort);
    return seed;
}

bool Discovery::seedMatchesPeer(const QString &seed, const PeerInfo &peer, quint16 defaultPort)
{
    QString host = seed.trimmed();
    quint16 port = 0;
    const int colon = host.lastIndexOf(QLatin1Char(':'));
    if (colon > 0) {
        bool ok = false;
        const quint16 parsed = static_cast<quint16>(host.mid(colon + 1).toUShort(&ok));
        if (ok) {
            port = parsed;
            host = host.left(colon);
        }
    }
    if (host != peer.ip)
        return false;
    if (port == 0)
        return true;
    return port == (peer.discPort > 0 ? peer.discPort : defaultPort);
}

QVector<PeerInfo> Discovery::peers() const
{
    QMutexLocker locker(&m_mutex);
    QVector<PeerInfo> copy = m_peers;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    for (PeerInfo &peer : copy)
        peer.online = peer.lastSeenMs > 0 && now - peer.lastSeenMs <= kOfflineAfterMs;
    std::sort(copy.begin(), copy.end(), [](const PeerInfo &a, const PeerInfo &b) {
        if (a.online != b.online)
            return a.online;
        return a.name.localeAwareCompare(b.name) < 0;
    });
    return copy;
}

QStringList Discovery::seeds() const
{
    QMutexLocker locker(&m_mutex);
    return m_seeds;
}

void Discovery::setSeeds(const QStringList &seeds)
{
    QStringList normalized;
    for (const QString &seed : seeds) {
        const QString spec = normalizeSeed(seed, m_port);
        if (!spec.isEmpty() && !normalized.contains(spec))
            normalized.append(spec);
    }
    QMutexLocker locker(&m_mutex);
    m_seeds = normalized;
}

QString Discovery::localAddress() const
{
    return m_localAddress;
}

void Discovery::addSeed(const QString &spec)
{
    const QString seed = normalizeSeed(spec, m_port);
    QMutexLocker locker(&m_mutex);
    if (!seed.isEmpty() && !m_seeds.contains(seed))
        m_seeds.append(seed);
}

void Discovery::removeSeed(const QString &spec)
{
    const QString seed = normalizeSeed(spec, m_port);
    QMutexLocker locker(&m_mutex);
    m_seeds.removeAll(seed);
}

void Discovery::remember(const QString &id, const QString &sn, const QString &name,
                         const QString &ip, quint16 protoPort, quint16 httpPort, quint16 discPort,
                         qint64 startedMs, qint64 joinedMs, bool seed)
{
    QMutexLocker locker(&m_mutex);
    for (PeerInfo &peer : m_peers) {
        if (peer.id != id)
            continue;
        peer.sn = sn.isEmpty() ? peer.sn : sn;
        peer.name = name.isEmpty() ? peer.name : name;
        peer.ip = ip;
        peer.protoPort = protoPort;
        peer.httpPort = httpPort;
        if (discPort > 0)
            peer.discPort = discPort;
        if (startedMs > 0)
            peer.startedMs = startedMs;
        if (joinedMs > 0)
            peer.joinedMs = joinedMs;
        peer.lastSeenMs = QDateTime::currentMSecsSinceEpoch();
        peer.online = true;
        peer.seed = peer.seed || seed;
        return;
    }
    PeerInfo peer;
    peer.id = id;
    peer.sn = sn;
    peer.name = name;
    peer.ip = ip;
    peer.protoPort = protoPort;
    peer.httpPort = httpPort;
    if (discPort > 0)
        peer.discPort = discPort;
    peer.startedMs = startedMs;
    peer.joinedMs = joinedMs;
    peer.lastSeenMs = QDateTime::currentMSecsSinceEpoch();
    peer.seed = seed;
    peer.online = true;
    m_peers.append(peer);
    Log::info(Log::listenerScope(),
              QStringLiteral("发现终端：%1 (%2) %3").arg(peer.name, peer.id.left(8), ip));
}

void Discovery::prune()
{
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    QMutexLocker locker(&m_mutex);
    for (int i = m_peers.size() - 1; i >= 0; --i) {
        const qint64 age = now - m_peers.at(i).lastSeenMs;
        if (age > kForgetAfterMs) {
            m_peers.removeAt(i);
        } else {
            m_peers[i].online = age <= kOfflineAfterMs;
        }
    }
}

void Discovery::run()
{
    QUdpSocket socket;
    if (!socket.bind(QHostAddress::AnyIPv4, m_port,
                     QUdpSocket::ShareAddress | QUdpSocket::ReuseAddressHint)) {
        Log::warn(Log::listenerScope(),
                  QStringLiteral("发现端口 %1 绑定失败：%2").arg(m_port).arg(socket.errorString()));
        return;
    }
    socket.setSocketOption(QAbstractSocket::MulticastLoopbackOption, 1);

    QTimer timer;
    // 接收者必须选在发现线程内（socket / timer 自身）：
    // 若用 this（隶属主线程）作为上下文，AutoConnection 会排队到主线程执行，
    // 跨线程操作 QUdpSocket 会让 QSocketNotifier 失效，导致再也收不到心跳。
    QObject::connect(&timer, &QTimer::timeout, &timer,
                     [this, &socket]() { sendBeacon(&socket); });
    QObject::connect(&socket, &QUdpSocket::readyRead, &socket,
                     [this, &socket]() { readPending(&socket); });
    timer.start(kBeaconIntervalMs);
    sendBeacon(&socket);

    Log::info(Log::listenerScope(),
              QStringLiteral("终端发现已启动：udp/%1，节点 %2 (%3)")
                  .arg(m_port)
                  .arg(nodeName(), m_nodeId.left(8)));

    exec();
}

QByteArray Discovery::beaconPayload() const
{
    QJsonObject object;
    object.insert(QStringLiteral("magic"), QString::fromLatin1(kMagic));
    object.insert(QStringLiteral("v"), 1);
    object.insert(QStringLiteral("sn"), m_nodeSn);
    object.insert(QStringLiteral("id"), m_nodeId);
    object.insert(QStringLiteral("name"), nodeName());
    object.insert(QStringLiteral("proto"), m_protoPort);
    object.insert(QStringLiteral("http"), m_httpPort);
    object.insert(QStringLiteral("disc"), m_port);
    object.insert(QStringLiteral("started"), static_cast<double>(m_startedMs));
    object.insert(QStringLiteral("joined"), static_cast<double>(m_joinedMs));
    object.insert(QStringLiteral("ts"), QDateTime::currentMSecsSinceEpoch());
    return QJsonDocument(object).toJson(QJsonDocument::Compact);
}

QList<QHostAddress> Discovery::broadcastAddresses() const
{
    QList<QHostAddress> result;
    for (const QNetworkInterface &iface : QNetworkInterface::allInterfaces()) {
        const auto flags = iface.flags();
        if (!(flags & QNetworkInterface::IsUp) || (flags & QNetworkInterface::IsLoopBack))
            continue;
        for (const QNetworkAddressEntry &entry : iface.addressEntries()) {
            if (entry.ip().protocol() != QAbstractSocket::IPv4Protocol)
                continue;
            const QHostAddress broadcast = entry.broadcast();
            if (!broadcast.isNull() && !result.contains(broadcast))
                result.append(broadcast);
        }
    }
    // 兜底：没有任何可算广播的网卡（或系统未给出掩码）时仍用全局广播。
    if (result.isEmpty())
        result.append(QHostAddress::Broadcast);
    return result;
}

void Discovery::sendBeacon(void *socketPtr)
{
    auto *socket = static_cast<QUdpSocket *>(socketPtr);
    const QByteArray payload = beaconPayload();

    // 255.255.255.255 在 Linux 上只会从默认路由网卡发出，多网卡设备（例如
    // RK3576 同时有 eth0 与热点 wlan0）上另一侧网段就收不到心跳；
    // 这里改成按网卡逐个发子网定向广播。
    for (const QHostAddress &broadcast : broadcastAddresses())
        socket->writeDatagram(payload, broadcast, m_port);

    QStringList seeds;
    {
        QMutexLocker locker(&m_mutex);
        seeds = m_seeds;
    }
    for (const QString &seed : seeds) {
        const int colon = seed.lastIndexOf(QLatin1Char(':'));
        const QString host = colon > 0 ? seed.left(colon) : seed;
        const quint16 port = colon > 0 ? static_cast<quint16>(seed.mid(colon + 1).toUShort())
                                       : m_port;
        QHostAddress address;
        if (address.setAddress(host) && port != 0)
            socket->writeDatagram(payload, address, port);
    }
    prune();
}

void Discovery::readPending(void *socketPtr)
{
    auto *socket = static_cast<QUdpSocket *>(socketPtr);
    while (socket->hasPendingDatagrams()) {
        const QNetworkDatagram datagram = socket->receiveDatagram();
        const QByteArray buffer = datagram.data();
        const QHostAddress sender = datagram.senderAddress();
        const quint16 senderPort = datagram.senderPort();
        if (buffer.isEmpty() || sender.isNull())
            continue;

        const QJsonObject object = QJsonDocument::fromJson(buffer).object();
        if (object.value(QStringLiteral("magic")).toString() != QString::fromLatin1(kMagic))
            continue;
        const QString id = object.value(QStringLiteral("id")).toString();
        if (id.isEmpty() || id == m_nodeId)
            continue;

        const QString ip = sender.toString();
        const bool isSeed = [&]() {
            QMutexLocker locker(&m_mutex);
            for (const QString &seed : m_seeds) {
                PeerInfo probe;
                probe.ip = ip;
                probe.discPort = static_cast<quint16>(
                    object.value(QStringLiteral("disc")).toInt(m_port));
                if (seedMatchesPeer(seed, probe, m_port))
                    return true;
            }
            return false;
        }();

        remember(id, object.value(QStringLiteral("sn")).toString(),
                 object.value(QStringLiteral("name")).toString(), ip,
                 static_cast<quint16>(object.value(QStringLiteral("proto")).toInt(9600)),
                 static_cast<quint16>(object.value(QStringLiteral("http")).toInt(9601)),
                 static_cast<quint16>(object.value(QStringLiteral("disc")).toInt(m_port)),
                 static_cast<qint64>(object.value(QStringLiteral("started")).toDouble()),
                 static_cast<qint64>(object.value(QStringLiteral("joined")).toDouble()), isSeed);

        // 单播心跳（跨网段）：对方把我们当种子，但它的广播进不了我们的网段，
        // 若不回一条，我们这边的启动/加入时间戳对方永远拿不到。
        // 只回复「不是我方种子」的对端，且只针对单播（目的地址是本机地址），
        // 这样双方不会互相回包形成心跳环。
        const QHostAddress destination = datagram.destinationAddress();
        if (m_localAddresses.contains(destination) && !isSeed && senderPort != 0)
            socket->writeDatagram(beaconPayload(), sender, senderPort);
    }
}
