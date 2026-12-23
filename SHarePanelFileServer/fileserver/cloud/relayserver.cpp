#include "relayserver.h"

#include <QDateTime>
#include <QFile>
#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSslCertificate>
#include <QSslError>
#include <QSslKey>
#include <QSslSocket>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>
#include <QUuid>

#include <functional>

#include "log.h"
#include "protocol.h"
#include "spoolstore.h"

namespace {

constexpr int kHighWater = 4 * 1024 * 1024;
constexpr int kLowWater = 1 * 1024 * 1024;
constexpr int kThrottledReadBuffer = 64 * 1024;
constexpr qint64 kAuthWindowMs = 120 * 1000;
constexpr qint64 kHelloTimeoutMs = 15 * 1000;
constexpr int kMaxNonceEntries = 20000;

qint64 nowMs()
{
    return QDateTime::currentMSecsSinceEpoch();
}

QString cloudScope(const QString &sn)
{
    return sn.isEmpty() ? QStringLiteral("C") : QStringLiteral("C:%1").arg(sn);
}

/** Qt5 的 QSslKey 没有按路径构造的重载：自行读文件后按 RSA/EC 依次尝试 */
QSslKey loadPrivateKey(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return QSslKey();
    const QByteArray data = file.readAll();
    QSslKey key(data, QSsl::Rsa, QSsl::Pem, QSsl::PrivateKey);
    if (key.isNull())
        key = QSslKey(data, QSsl::Ec, QSsl::Pem, QSsl::PrivateKey);
    return key;
}

/** 只做 accept 转发：拿到裸描述符，便于自己决定明文还是 TLS */
class DescriptorServer : public QTcpServer
{
public:
    explicit DescriptorServer(std::function<void(qintptr)> handler, QObject *parent = nullptr)
        : QTcpServer(parent)
        , m_handler(std::move(handler))
    {
    }

protected:
    void incomingConnection(qintptr descriptor) override { m_handler(descriptor); }

private:
    std::function<void(qintptr)> m_handler;
};

} // namespace

struct RelayServer::PeerSession : public QObject {
    QAbstractSocket *socket = nullptr;
    QByteArray buffer;
    QString sn;
    QString name;
    QString sid;
    QString nonce;
    QString address;
    qint64 epoch = 0;
    qint64 connectedAt = 0;
    qint64 lastSeen = 0;
    qint64 lastPing = 0;
    bool tls = false;
    bool ready = false;
    bool closing = false;
    bool finalized = false;
    QHash<quint32, Channel *> channels;

    explicit PeerSession(QObject *parent)
        : QObject(parent)
    {
    }
};

struct RelayServer::Channel {
    quint32 cloudId = 0;
    PeerSession *a = nullptr; // 发起方
    quint32 aCid = 0;
    PeerSession *b = nullptr; // 目标方
    quint32 bCid = 0;
    QString op;
    QString path;
    bool destroyed = false;
    qint64 openedAt = 0;
    qint64 bytes = 0;
};

RelayServer::RelayServer(const CloudConfig &config, MetaDb *db, SpoolStore *spool,
                         QObject *parent)
    : QObject(parent)
    , m_config(config)
    , m_db(db)
    , m_spool(spool)
{
}

RelayServer::~RelayServer()
{
    stop();
}

bool RelayServer::start(QString *error)
{
    if (m_running)
        return true;

    if (m_config.hasTls()) {
        const QList<QSslCertificate> chain = QSslCertificate::fromPath(m_config.certFile);
        if (chain.isEmpty()) {
            if (error)
                *error = QStringLiteral("无法加载证书：%1").arg(m_config.certFile);
            return false;
        }
        QSslKey key = loadPrivateKey(m_config.keyFile);
        if (key.isNull()) {
            if (error)
                *error = QStringLiteral("无法加载私钥：%1").arg(m_config.keyFile);
            return false;
        }
        m_sslConfig = QSslConfiguration::defaultConfiguration();
        m_sslConfig.setLocalCertificate(chain.first());
        m_sslConfig.setLocalCertificateChain(chain);
        m_sslConfig.setPrivateKey(key);
        m_sslConfig.setPeerVerifyMode(QSslSocket::VerifyNone);
        m_sslConfig.setProtocol(QSsl::TlsV1_2OrLater);
        if (!m_config.caFile.isEmpty()) {
            const QList<QSslCertificate> cas = QSslCertificate::fromPath(m_config.caFile);
            if (cas.isEmpty()) {
                if (error)
                    *error = QStringLiteral("无法加载 CA：%1").arg(m_config.caFile);
                return false;
            }
            m_sslConfig.setCaCertificates(cas);
            m_sslConfig.setPeerVerifyMode(QSslSocket::VerifyPeer);
        }
    } else if (!m_config.allowPlaintext) {
        if (error)
            *error = QStringLiteral("未配置 --cert/--key：生产环境必须启用 TLS；"
                                    "本机测试可加 --allow-plaintext");
        return false;
    }

    m_server = new DescriptorServer([this](qintptr descriptor) { acceptDescriptor(descriptor); },
                                    this);
    const QHostAddress address(m_config.listenAddr);
    if (!m_server->listen(address, m_config.tunnelPort)) {
        if (error)
            *error = QStringLiteral("隧道端口 %1 监听失败：%2")
                         .arg(m_config.tunnelPort)
                         .arg(m_server->errorString());
        delete m_server;
        m_server = nullptr;
        return false;
    }

    m_tick = new QTimer(this);
    m_tick->setInterval(1000);
    connect(m_tick, &QTimer::timeout, this, &RelayServer::tick);
    m_tick->start();

    m_running = true;
    Log::info(Log::listenerScope(),
              QStringLiteral("[CLOUD_START] 隧道监听 %1:%2（%3）")
                  .arg(m_config.listenAddr)
                  .arg(m_config.tunnelPort)
                  .arg(m_config.hasTls() ? QStringLiteral("TLS 1.2+")
                                         : QStringLiteral("明文·仅测试")));
    return true;
}

void RelayServer::stop()
{
    if (!m_running)
        return;
    m_running = false;
    if (m_tick) {
        m_tick->stop();
        m_tick->deleteLater();
        m_tick = nullptr;
    }
    if (m_server) {
        m_server->close();
        m_server->deleteLater();
        m_server = nullptr;
    }
    const QVector<PeerSession *> peers = m_peers;
    for (PeerSession *peer : peers) {
        if (!peer)
            continue;
        if (peer->socket) {
            peer->socket->abort();
            peer->socket->deleteLater();
            peer->socket = nullptr;
        }
        peer->finalized = true;
        unregister(peer);
        peer->deleteLater();
    }
    m_peers.clear();
    m_sessions.clear();
    m_usedNonces.clear();
    Log::info(Log::listenerScope(), QStringLiteral("[CLOUD_STOP] 隧道监听已停止"));
}

void RelayServer::acceptDescriptor(qintptr descriptor)
{
    if (m_peers.size() >= m_config.maxConnections) {
        QTcpSocket reject;
        reject.setSocketDescriptor(descriptor);
        reject.abort();
        Log::warn(Log::listenerScope(),
                  QStringLiteral("[CLOUD_REJECT] 连接数超过上限 %1").arg(m_config.maxConnections));
        return;
    }

    auto *peer = new PeerSession(this);
    peer->connectedAt = peer->lastSeen = peer->lastPing = nowMs();
    ++m_connTotal;

    if (m_config.hasTls()) {
        auto *ssl = new QSslSocket(peer);
        ssl->setSslConfiguration(m_sslConfig);
        if (!ssl->setSocketDescriptor(descriptor)) {
            delete peer;
            return;
        }
        peer->socket = ssl;
        peer->tls = true;
        connect(ssl, QOverload<const QList<QSslError> &>::of(&QSslSocket::sslErrors), peer,
                [this, ssl](const QList<QSslError> &errors) {
                    QStringList texts;
                    for (const QSslError &item : errors)
                        texts << item.errorString();
                    Log::warn(Log::listenerScope(),
                              QStringLiteral("[CLOUD_TLS_FAIL] %1")
                                  .arg(texts.join(QStringLiteral("; "))));
                    if (m_config.caFile.isEmpty())
                        ssl->ignoreSslErrors(errors);
                });
        ssl->startServerEncryption();
    } else {
        auto *socket = new QTcpSocket(peer);
        if (!socket->setSocketDescriptor(descriptor)) {
            delete peer;
            return;
        }
        peer->socket = socket;
    }

    peer->address = peer->socket->peerAddress().toString();
    connect(peer->socket, &QAbstractSocket::readyRead, peer, [this, peer]() { onSocketReady(peer); });
    connect(peer->socket, &QAbstractSocket::disconnected, peer,
            [this, peer]() { onSocketGone(peer); });

    m_peers.append(peer);
    Log::debug(Log::listenerScope(),
               QStringLiteral("[CLOUD_ACCEPT] %1（%2）")
                   .arg(peer->address, peer->tls ? QStringLiteral("TLS") : QStringLiteral("明文")));
}

void RelayServer::onSocketReady(PeerSession *peer)
{
    if (!peer || peer->finalized || !peer->socket)
        return;

    peer->buffer.append(peer->socket->readAll());
    peer->lastSeen = nowMs();

    while (!peer->finalized && !peer->closing) {
        const CloudProtocol::DecodeResult result = CloudProtocol::decodeFrame(&peer->buffer);
        if (result.status == CloudProtocol::DecodeStatus::NeedMore)
            break;
        if (result.status == CloudProtocol::DecodeStatus::Error) {
            ++m_authFailuresTotal;
            Log::warn(cloudScope(peer->sn),
                      QStringLiteral("[CLOUD_BAD_FRAME] %1").arg(result.error));
            failSession(peer, result.code.isEmpty() ? QString::fromLatin1(CloudProtocol::Code::kBadRequest)
                                                    : result.code,
                        result.error);
            return;
        }
        ++m_framesIn;
        m_bytesIn += result.frame.payload.size();
        handleFrame(peer, result.frame);
    }

    if (peer->finalized || peer->closing)
        return;
    if (!peer->ready && nowMs() - peer->connectedAt > kHelloTimeoutMs) {
        failSession(peer, QString::fromLatin1(CloudProtocol::Code::kUnauthorized),
                    QStringLiteral("握手超时"));
    }
}

void RelayServer::onSocketGone(PeerSession *peer)
{
    if (!peer || peer->finalized)
        return;
    peer->finalized = true;
    peer->closing = true;
    unregister(peer);

    const QList<Channel *> channels = peer->channels.values();
    for (Channel *channel : channels)
        destroyChannel(channel, QStringLiteral("peer_closed"), peer);
    peer->channels.clear();

    m_peers.removeOne(peer);
    if (peer->socket) {
        peer->socket->deleteLater();
        peer->socket = nullptr;
    }
    peer->deleteLater();
}

void RelayServer::handleFrame(PeerSession *peer, const CloudProtocol::Frame &frame)
{
    const QString type = frame.header.value(QStringLiteral("t")).toString();
    if (type == QLatin1String(CloudProtocol::Type::kHello)) {
        handleHello(peer, frame.header);
        return;
    }
    if (type == QLatin1String(CloudProtocol::Type::kAuth)) {
        handleAuth(peer, frame.header);
        return;
    }
    if (!peer->ready) {
        failSession(peer, QString::fromLatin1(CloudProtocol::Code::kUnauthorized),
                    QStringLiteral("未完成鉴权"));
        return;
    }
    if (type == QLatin1String(CloudProtocol::Type::kPing))
        handlePing(peer, frame.header);
    else if (type == QLatin1String(CloudProtocol::Type::kPong))
        peer->lastSeen = nowMs();
    else if (type == QLatin1String(CloudProtocol::Type::kOpen))
        handleOpen(peer, frame.header);
    else if (type == QLatin1String(CloudProtocol::Type::kOpenOk)
             || type == QLatin1String(CloudProtocol::Type::kOpenErr))
        handleOpenResult(peer, frame.header);
    else if (type == QLatin1String(CloudProtocol::Type::kData))
        handleData(peer, frame.header, frame.payload);
    else if (type == QLatin1String(CloudProtocol::Type::kWindow))
        handleWindow(peer, frame.header);
    else if (type == QLatin1String(CloudProtocol::Type::kClose))
        handleClose(peer, frame.header);
    else if (type == QLatin1String(CloudProtocol::Type::kStat)
             || type == QLatin1String(CloudProtocol::Type::kDrain)) {
        // 节点侧统计/排空提示：云端当前无需处理，仅记调试日志
        Log::debug(cloudScope(peer->sn), QStringLiteral("[CLOUD_STAT] %1").arg(type));
    } else {
        sendError(peer, QString::fromLatin1(CloudProtocol::Code::kUnsupported),
                  QStringLiteral("未知帧类型：%1").arg(type), false);
    }
}

void RelayServer::handleHello(PeerSession *peer, const QJsonObject &header)
{
    if (peer->ready) {
        failSession(peer, QString::fromLatin1(CloudProtocol::Code::kBadRequest),
                    QStringLiteral("重复 hello"));
        return;
    }

    const QString version = header.value(QStringLiteral("ver")).toString();
    const QString sn = header.value(QStringLiteral("sn")).toString();
    const QString name = header.value(QStringLiteral("name")).toString();
    const QString tokenId = header.value(QStringLiteral("tokenId")).toString();

    if (!version.startsWith(QLatin1String("fsrelay/"))) {
        failSession(peer, QString::fromLatin1(CloudProtocol::Code::kUnsupported),
                    QStringLiteral("协议版本不支持：%1").arg(version));
        return;
    }
    if (!CloudProtocol::looksLikeSn(sn)) {
        failSession(peer, QString::fromLatin1(CloudProtocol::Code::kUnauthorized),
                    QStringLiteral("SN 形态非法：%1").arg(sn));
        return;
    }

    const CloudNode node = m_db->node(sn);
    if (node.sn.isEmpty() || !node.enabled) {
        failSession(peer, QString::fromLatin1(CloudProtocol::Code::kUnauthorized),
                    QStringLiteral("节点未登记或已停用：%1").arg(sn));
        return;
    }
    if (!tokenId.isEmpty() && tokenId != node.tokenId) {
        failSession(peer, QString::fromLatin1(CloudProtocol::Code::kUnauthorized),
                    QStringLiteral("tokenId 与登记不一致"));
        return;
    }

    peer->sn = sn;
    peer->name = name.isEmpty() ? sn : name;
    peer->nonce = CloudProtocol::newNonceHex();
    sendFrame(peer, CloudProtocol::challengeMessage(peer->nonce, nowMs()));
}

void RelayServer::handleAuth(PeerSession *peer, const QJsonObject &header)
{
    if (peer->sn.isEmpty() || peer->nonce.isEmpty() || peer->ready) {
        failSession(peer, QString::fromLatin1(CloudProtocol::Code::kUnauthorized),
                    QStringLiteral("鉴权帧顺序非法"));
        return;
    }

    const qint64 ts = static_cast<qint64>(header.value(QStringLiteral("ts")).toDouble());
    const QString mac = header.value(QStringLiteral("mac")).toString();
    const qint64 now = nowMs();
    if (qAbs(now - ts) > kAuthWindowMs) {
        failSession(peer, QString::fromLatin1(CloudProtocol::Code::kUnauthorized),
                    QStringLiteral("时间偏移超出 ±%1s").arg(kAuthWindowMs / 1000));
        return;
    }
    if (!m_usedNonces.isEmpty() && m_usedNonces.contains(peer->nonce)) {
        failSession(peer, QString::fromLatin1(CloudProtocol::Code::kUnauthorized),
                    QStringLiteral("nonce 重放"));
        return;
    }

    const CloudNode node = m_db->node(peer->sn);
    const QString expected =
        CloudProtocol::computeMac(node.token.toUtf8(), peer->sn, peer->nonce, ts);
    if (!CloudProtocol::constantTimeEquals(expected.toUtf8(), mac.toUtf8())) {
        ++m_authFailuresTotal;
        const int failures = m_authFailures.value(peer->sn) + 1;
        m_authFailures.insert(peer->sn, failures);
        Log::warn(cloudScope(peer->sn),
                  QStringLiteral("[CLOUD_AUTH_FAIL] 第 %1 次：mac 不匹配").arg(failures));
        failSession(peer, QString::fromLatin1(CloudProtocol::Code::kUnauthorized),
                    QStringLiteral("鉴权失败"));
        return;
    }

    m_authFailures.remove(peer->sn);
    m_usedNonces.insert(peer->nonce, now + kAuthWindowMs);
    peer->nonce.clear();

    qint64 epoch = qMax(now, m_db->nodeEpoch(peer->sn) + 1);
    PeerSession *previous = m_sessions.value(peer->sn, nullptr);
    if (previous && previous != peer) {
        sendError(previous, QString::fromLatin1(CloudProtocol::Code::kSuperseded),
                  QStringLiteral("同一 SN 建立了新连接"), false);
        closeSession(previous, QStringLiteral("superseded"));
        epoch = qMax(epoch, previous->epoch + 1);
    }

    peer->ready = true;
    peer->epoch = epoch;
    peer->sid = QUuid::createUuid().toString(QUuid::WithoutBraces).left(8);
    m_sessions.insert(peer->sn, peer);
    m_db->setNodeEpoch(peer->sn, epoch);

    sendFrame(peer, CloudProtocol::readyMessage(peer->sid, epoch, limitsJson(), spoolInfo(peer->sn)));

    // 纯中继定位：默认不向中转端点广播彼此上下线；需要时才用 --presence 打开。
    if (m_config.presence) {
        sendFrame(peer, CloudProtocol::presenceMessage(peer->sn, true, epoch));
        for (auto it = m_sessions.constBegin(); it != m_sessions.constEnd(); ++it) {
            if (it.value() == peer)
                continue;
            sendFrame(peer, CloudProtocol::presenceMessage(it.key(), true, it.value()->epoch));
        }
        broadcastPresence(peer->sn, true, epoch);
    }

    Log::event(cloudScope(peer->sn), QStringLiteral("cloud_up"),
               QJsonObject{{QStringLiteral("sn"), peer->sn},
                           {QStringLiteral("epoch"), static_cast<double>(epoch)},
                           {QStringLiteral("tls"), peer->tls},
                           {QStringLiteral("address"), peer->address}},
               QStringLiteral("[CLOUD_UP] %1 已上线（epoch=%2，%3）")
                   .arg(peer->sn)
                   .arg(epoch)
                   .arg(peer->tls ? QStringLiteral("TLS") : QStringLiteral("明文")));
}

void RelayServer::handleOpen(PeerSession *peer, const QJsonObject &header)
{
    const quint32 cid = static_cast<quint32>(header.value(QStringLiteral("cid")).toInt());
    const QString target = header.value(QStringLiteral("peer")).toString();
    const QString op = header.value(QStringLiteral("op")).toString(QStringLiteral("push"));
    const QString path = header.value(QStringLiteral("path")).toString();

    if (cid == 0 || !CloudProtocol::looksLikeSn(target) || target == peer->sn) {
        sendFrame(peer, CloudProtocol::openErrMessage(
                            cid, QString::fromLatin1(CloudProtocol::Code::kBadRequest), false,
                            QStringLiteral("open 参数非法")));
        return;
    }
    if (peer->channels.contains(cid)) {
        sendFrame(peer, CloudProtocol::openErrMessage(
                            cid, QString::fromLatin1(CloudProtocol::Code::kExists), false,
                            QStringLiteral("cid 已被占用")));
        return;
    }
    if (!m_db->hasNode(target)) {
        sendFrame(peer, CloudProtocol::openErrMessage(
                            cid, QString::fromLatin1(CloudProtocol::Code::kNotFound), false,
                            QStringLiteral("目标节点不存在")));
        return;
    }
    if (!m_db->aclAllows(peer->sn, target, op)) {
        sendFrame(peer, CloudProtocol::openErrMessage(
                            cid, QString::fromLatin1(CloudProtocol::Code::kForbidden), false,
                            QStringLiteral("ACL 不允许 %1 → %2 (%3)").arg(peer->sn, target, op)));
        return;
    }

    PeerSession *targetSession = m_sessions.value(target, nullptr);
    if (!targetSession || !targetSession->ready || targetSession->closing) {
        sendFrame(peer, CloudProtocol::openErrMessage(
                            cid, QString::fromLatin1(CloudProtocol::Code::kTargetOffline), true,
                            QStringLiteral("目标节点不在线")));
        return;
    }
    if (peer->channels.size() >= m_config.maxChannelsPerNode
        || targetSession->channels.size() >= m_config.maxChannelsPerNode) {
        sendFrame(peer, CloudProtocol::openErrMessage(
                            cid, QString::fromLatin1(CloudProtocol::Code::kBusy), true,
                            QStringLiteral("并发通道已达上限 %1").arg(m_config.maxChannelsPerNode)));
        return;
    }

    ++m_nextCid;
    if (m_nextCid == 0)
        m_nextCid = 1;
    while (targetSession->channels.contains(m_nextCid))
        ++m_nextCid;

    auto *channel = new Channel;
    channel->cloudId = m_nextCid;
    channel->a = peer;
    channel->aCid = cid;
    channel->b = targetSession;
    channel->bCid = m_nextCid;
    channel->op = op;
    channel->path = path;
    channel->openedAt = nowMs();
    peer->channels.insert(cid, channel);
    targetSession->channels.insert(channel->bCid, channel);
    ++m_channelsTotal;

    Log::event(cloudScope(peer->sn), QStringLiteral("cloud_ch_open"),
               QJsonObject{{QStringLiteral("cid"), static_cast<double>(channel->cloudId)},
                           {QStringLiteral("from"), peer->sn},
                           {QStringLiteral("to"), target},
                           {QStringLiteral("op"), op},
                           {QStringLiteral("path"), path}},
               QStringLiteral("[CLOUD_CH_OPEN] %1 → %2（op=%3，path=%4）")
                   .arg(peer->sn, target, op, path));

    sendFrame(targetSession, CloudProtocol::openMessage(channel->bCid, peer->sn, op, path));
}

void RelayServer::handleOpenResult(PeerSession *peer, const QJsonObject &header)
{
    const quint32 cid = static_cast<quint32>(header.value(QStringLiteral("cid")).toInt());
    Channel *channel = channelOf(peer, cid);
    if (!channel)
        return;

    const bool fromInitiator = (channel->a == peer);
    PeerSession *destination = fromInitiator ? channel->b : channel->a;
    const quint32 outCid = fromInitiator ? channel->bCid : channel->aCid;
    if (!destination || !destination->ready)
        return;

    QJsonObject forwarded = header;
    forwarded.insert(QStringLiteral("cid"), static_cast<double>(outCid));
    if (peer->sn != destination->sn)
        forwarded.insert(QStringLiteral("peer"), peer->sn);
    sendFrame(destination, forwarded);

    if (header.value(QStringLiteral("t")).toString()
        == QLatin1String(CloudProtocol::Type::kOpenErr)) {
        const QString code = header.value(QStringLiteral("code")).toString();
        Log::warn(cloudScope(peer->sn),
                  QStringLiteral("[CLOUD_CH_ERR] cid=%1 code=%2").arg(cid).arg(code));
        destroyChannel(channel, QStringLiteral("open_err"), peer);
    }
}

void RelayServer::handleData(PeerSession *peer, const QJsonObject &header, const QByteArray &payload)
{
    const quint32 cid = static_cast<quint32>(header.value(QStringLiteral("cid")).toInt());
    Channel *channel = channelOf(peer, cid);
    if (!channel) {
        sendError(peer, QString::fromLatin1(CloudProtocol::Code::kNotFound),
                  QStringLiteral("通道不存在：%1").arg(cid), false, cid);
        return;
    }
    const bool fromInitiator = (channel->a == peer);
    PeerSession *destination = fromInitiator ? channel->b : channel->a;
    const quint32 outCid = fromInitiator ? channel->bCid : channel->aCid;
    if (!destination || !destination->ready || destination->closing)
        return;

    QJsonObject forwarded = header;
    forwarded.insert(QStringLiteral("cid"), static_cast<double>(outCid));
    channel->bytes += payload.size();
    sendFrame(destination, forwarded, payload);
}

void RelayServer::handleClose(PeerSession *peer, const QJsonObject &header)
{
    const quint32 cid = static_cast<quint32>(header.value(QStringLiteral("cid")).toInt());
    Channel *channel = channelOf(peer, cid);
    if (!channel)
        return;
    Log::event(cloudScope(peer->sn), QStringLiteral("cloud_ch_done"),
               QJsonObject{{QStringLiteral("cid"), static_cast<double>(channel->cloudId)},
                           {QStringLiteral("bytes"), static_cast<double>(channel->bytes)}},
               QStringLiteral("[CLOUD_CH_DONE] cid=%1 传输 %2 字节")
                   .arg(channel->cloudId)
                   .arg(channel->bytes));
    destroyChannel(channel, QStringLiteral("peer_close"), peer);
}

void RelayServer::handleWindow(PeerSession *peer, const QJsonObject &header)
{
    const quint32 cid = static_cast<quint32>(header.value(QStringLiteral("cid")).toInt());
    Channel *channel = channelOf(peer, cid);
    if (!channel)
        return;
    const bool fromInitiator = (channel->a == peer);
    PeerSession *destination = fromInitiator ? channel->b : channel->a;
    const quint32 outCid = fromInitiator ? channel->bCid : channel->aCid;
    if (!destination)
        return;
    QJsonObject forwarded = header;
    forwarded.insert(QStringLiteral("cid"), static_cast<double>(outCid));
    sendFrame(destination, forwarded);
}

void RelayServer::handlePing(PeerSession *peer, const QJsonObject &header)
{
    const qint64 ts = static_cast<qint64>(header.value(QStringLiteral("ts")).toDouble());
    sendFrame(peer, CloudProtocol::pongMessage(ts));
}

void RelayServer::sendFrame(PeerSession *peer, const QJsonObject &header, const QByteArray &payload)
{
    if (!peer || peer->finalized || peer->closing || !peer->socket)
        return;
    peer->socket->write(CloudProtocol::encodeFrame(header, payload));
    ++m_framesOut;
}

void RelayServer::sendError(PeerSession *peer, const QString &code, const QString &message,
                            bool retryable, quint32 cid)
{
    sendFrame(peer, CloudProtocol::errorMessage(code, message, retryable, cid));
}

void RelayServer::failSession(PeerSession *peer, const QString &code, const QString &message)
{
    if (!peer || peer->finalized || peer->closing)
        return;
    sendError(peer, code, message, false);
    closeSession(peer, message);
}

void RelayServer::closeSession(PeerSession *peer, const QString &reason)
{
    if (!peer || peer->closing)
        return;
    peer->closing = true;
    if (peer->socket) {
        peer->socket->disconnectFromHost();
        QTimer::singleShot(2000, peer, [peer]() {
            if (peer->socket)
                peer->socket->abort();
        });
    }
    Log::debug(cloudScope(peer->sn), QStringLiteral("[CLOUD_CLOSE] %1").arg(reason));
}

void RelayServer::unregister(PeerSession *peer)
{
    if (!peer || peer->sn.isEmpty())
        return;
    if (m_sessions.value(peer->sn) == peer) {
        m_sessions.remove(peer->sn);
        broadcastPresence(peer->sn, false, peer->epoch);
        Log::event(cloudScope(peer->sn), QStringLiteral("cloud_down"),
                   QJsonObject{{QStringLiteral("sn"), peer->sn},
                               {QStringLiteral("epoch"), static_cast<double>(peer->epoch)}},
                   QStringLiteral("[CLOUD_DOWN] %1 已下线").arg(peer->sn));
    }
}

void RelayServer::broadcastPresence(const QString &sn, bool online, qint64 epoch)
{
    if (!m_config.presence)
        return;
    const QJsonObject message = CloudProtocol::presenceMessage(sn, online, epoch);
    for (PeerSession *peer : m_peers) {
        if (!peer || peer->finalized || !peer->ready || peer->sn == sn)
            continue;
        sendFrame(peer, message);
    }
}

RelayServer::PeerSession *RelayServer::session(const QString &sn) const
{
    return m_sessions.value(sn, nullptr);
}

RelayServer::Channel *RelayServer::channelOf(PeerSession *peer, quint32 cid) const
{
    if (!peer)
        return nullptr;
    return peer->channels.value(cid, nullptr);
}

void RelayServer::destroyChannel(Channel *channel, const QString &reason, PeerSession *initiator)
{
    if (!channel || channel->destroyed)
        return;
    channel->destroyed = true;
    PeerSession *a = channel->a;
    PeerSession *b = channel->b;

    if (a && a != initiator && a->ready && !a->closing)
        sendFrame(a, CloudProtocol::closeMessage(channel->aCid, QStringLiteral("both"), reason));
    if (b && b != initiator && b->ready && !b->closing)
        sendFrame(b, CloudProtocol::closeMessage(channel->bCid, QStringLiteral("both"), reason));

    if (a)
        a->channels.remove(channel->aCid);
    if (b)
        b->channels.remove(channel->bCid);
    delete channel;
}

void RelayServer::replayNonceCleanup(qint64 now)
{
    for (auto it = m_usedNonces.begin(); it != m_usedNonces.end();) {
        if (it.value() <= now)
            it = m_usedNonces.erase(it);
        else
            ++it;
    }
    if (m_usedNonces.size() > kMaxNonceEntries)
        m_usedNonces.clear();
}

void RelayServer::tick()
{
    const qint64 now = nowMs();
    replayNonceCleanup(now);

    const QVector<PeerSession *> peers = m_peers;
    for (PeerSession *peer : peers) {
        if (!peer || peer->finalized || peer->closing)
            continue;
        if (!peer->ready) {
            if (now - peer->connectedAt > kHelloTimeoutMs)
                failSession(peer, QString::fromLatin1(CloudProtocol::Code::kUnauthorized),
                            QStringLiteral("握手超时"));
            continue;
        }
        if (now - peer->lastSeen > m_config.deadTimeoutMs) {
            Log::warn(cloudScope(peer->sn),
                      QStringLiteral("[CLOUD_DEAD] %1 超过 %2ms 无数据")
                          .arg(peer->sn)
                          .arg(m_config.deadTimeoutMs));
            closeSession(peer, QStringLiteral("心跳超时"));
            continue;
        }
        if (now - peer->lastPing >= m_config.heartbeatMs) {
            peer->lastPing = now;
            sendFrame(peer, CloudProtocol::pingMessage(now));
        }
        if (!peer->socket)
            continue;
        // 背压：任一通道的下行目标积压过多时，暂停本连接读取
        int maxPending = 0;
        for (Channel *channel : peer->channels) {
            PeerSession *destination = (channel->a == peer) ? channel->b : channel->a;
            if (destination && destination->socket)
                maxPending = qMax(maxPending, static_cast<int>(destination->socket->bytesToWrite()));
        }
        const int target = maxPending > kHighWater
                               ? kThrottledReadBuffer
                               : (maxPending < kLowWater ? 0 : peer->socket->readBufferSize());
        if (peer->socket->readBufferSize() != target)
            peer->socket->setReadBufferSize(target);
    }
}

QJsonObject RelayServer::limitsJson() const
{
    QJsonObject limits;
    limits.insert(QStringLiteral("maxChannels"), m_config.maxChannelsPerNode);
    limits.insert(QStringLiteral("heartbeatMs"), m_config.heartbeatMs);
    limits.insert(QStringLiteral("deadTimeoutMs"), m_config.deadTimeoutMs);
    limits.insert(QStringLiteral("maxPayload"), CloudProtocol::kMaxPayload);
    return limits;
}

QJsonObject RelayServer::spoolInfo(const QString &sn) const
{
    QJsonObject spool;
    const bool spoolServed = m_spool != nullptr && m_config.spoolPort != 0;
    spool.insert(QStringLiteral("enabled"), spoolServed);
    spool.insert(QStringLiteral("ttlMs"), static_cast<double>(m_config.spoolTtlMs));
    spool.insert(QStringLiteral("quota"), static_cast<double>(m_config.maxSpoolBytesPerNode));
    QJsonArray objects;
    if (m_spool) {
        const QVector<SpoolObject> pending = m_db->objectsFor(sn);
        for (const SpoolObject &object : pending) {
            if (!object.committed)
                continue;
            QJsonObject item;
            item.insert(QStringLiteral("objectId"), object.objectId);
            item.insert(QStringLiteral("path"), object.path);
            item.insert(QStringLiteral("size"), static_cast<double>(object.size));
            item.insert(QStringLiteral("sha256"), object.sha256);
            item.insert(QStringLiteral("blockSize"), static_cast<double>(object.blockSize));
            item.insert(QStringLiteral("fromSn"), object.fromSn);
            item.insert(QStringLiteral("expiresAt"), static_cast<double>(object.expiresAt));
            objects.append(item);
            if (objects.size() >= 200)
                break;
        }
    }
    spool.insert(QStringLiteral("objects"), objects);
    return spool;
}

QJsonObject RelayServer::stateJson() const
{
    QJsonObject root;
    root.insert(QStringLiteral("running"), m_running);
    root.insert(QStringLiteral("tunnelPort"), m_config.tunnelPort);
    QJsonArray online;
    for (PeerSession *peer : m_peers) {
        if (!peer || !peer->ready || peer->finalized)
            continue;
        QJsonObject item;
        item.insert(QStringLiteral("sn"), peer->sn);
        item.insert(QStringLiteral("name"), peer->name);
        item.insert(QStringLiteral("sid"), peer->sid);
        item.insert(QStringLiteral("epoch"), static_cast<double>(peer->epoch));
        item.insert(QStringLiteral("address"), peer->address);
        item.insert(QStringLiteral("tls"), peer->tls);
        item.insert(QStringLiteral("channels"), peer->channels.size());
        item.insert(QStringLiteral("connectedAt"), static_cast<double>(peer->connectedAt));
        online.append(item);
    }
    root.insert(QStringLiteral("online"), online);

    QJsonArray channels;
    for (PeerSession *peer : m_peers) {
        if (!peer || peer->finalized)
            continue;
        for (Channel *channel : peer->channels) {
            if (!channel || channel->a != peer)
                continue;
            QJsonObject item;
            item.insert(QStringLiteral("cid"), static_cast<double>(channel->cloudId));
            item.insert(QStringLiteral("from"), channel->a ? channel->a->sn : QString());
            item.insert(QStringLiteral("to"), channel->b ? channel->b->sn : QString());
            item.insert(QStringLiteral("op"), channel->op);
            item.insert(QStringLiteral("path"), channel->path);
            item.insert(QStringLiteral("bytes"), static_cast<double>(channel->bytes));
            item.insert(QStringLiteral("openedAt"), static_cast<double>(channel->openedAt));
            channels.append(item);
        }
    }
    root.insert(QStringLiteral("channels"), channels);
    return root;
}

QJsonObject RelayServer::metricsJson() const
{
    int online = 0;
    int openChannels = 0;
    for (PeerSession *peer : m_peers) {
        if (!peer || peer->finalized)
            continue;
        if (peer->ready)
            ++online;
        openChannels += peer->channels.size();
    }
    QJsonObject metrics;
    metrics.insert(QStringLiteral("sessionsOnline"), online);
    metrics.insert(QStringLiteral("channelsOpen"), openChannels / 2);
    metrics.insert(QStringLiteral("channelsTotal"), static_cast<double>(m_channelsTotal));
    metrics.insert(QStringLiteral("framesIn"), static_cast<double>(m_framesIn));
    metrics.insert(QStringLiteral("framesOut"), static_cast<double>(m_framesOut));
    metrics.insert(QStringLiteral("bytesIn"), static_cast<double>(m_bytesIn));
    metrics.insert(QStringLiteral("bytesOut"), static_cast<double>(m_bytesOut));
    metrics.insert(QStringLiteral("connectionsTotal"), static_cast<double>(m_connTotal));
    metrics.insert(QStringLiteral("authFailures"), static_cast<double>(m_authFailuresTotal));
    return metrics;
}

QString RelayServer::metricsText() const
{
    const QJsonObject metrics = metricsJson();
    QString text;
    auto gauge = [&text](const QString &name, const QString &help, const QJsonValue &value) {
        text += QStringLiteral("# HELP %1 %2\n# TYPE %1 gauge\n%1 %3\n")
                    .arg(name, help, QString::number(value.toDouble(), 'f', 0));
    };
    gauge(QStringLiteral("fsrelay_sessions_online"), QStringLiteral("在线中继会话数"),
          metrics.value(QStringLiteral("sessionsOnline")));
    gauge(QStringLiteral("fsrelay_channels_open"), QStringLiteral("当前打开的通道数"),
          metrics.value(QStringLiteral("channelsOpen")));
    gauge(QStringLiteral("fsrelay_channels_total"), QStringLiteral("累计建立的通道数"),
          metrics.value(QStringLiteral("channelsTotal")));
    gauge(QStringLiteral("fsrelay_frames_in_total"), QStringLiteral("收到的帧数"),
          metrics.value(QStringLiteral("framesIn")));
    gauge(QStringLiteral("fsrelay_frames_out_total"), QStringLiteral("发出的帧数"),
          metrics.value(QStringLiteral("framesOut")));
    gauge(QStringLiteral("fsrelay_bytes_in_total"), QStringLiteral("收到的负载字节"),
          metrics.value(QStringLiteral("bytesIn")));
    gauge(QStringLiteral("fsrelay_bytes_out_total"), QStringLiteral("转发的负载字节"),
          metrics.value(QStringLiteral("bytesOut")));
    gauge(QStringLiteral("fsrelay_connections_total"), QStringLiteral("累计连接数"),
          metrics.value(QStringLiteral("connectionsTotal")));
    gauge(QStringLiteral("fsrelay_auth_failures_total"), QStringLiteral("鉴权失败次数"),
          metrics.value(QStringLiteral("authFailures")));
    if (m_spool) {
        gauge(QStringLiteral("fsrelay_spool_objects"), QStringLiteral("暂存对象数"),
              m_spool->objectCount());
        gauge(QStringLiteral("fsrelay_spool_bytes"), QStringLiteral("暂存占用字节"),
              static_cast<double>(m_spool->totalBytes()));
    }
    return text;
}
