#include "cloudclient.h"

#include <QDateTime>
#include <QDir>
#include <QEventLoop>
#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRunnable>
#include <QSslCertificate>
#include <QSslConfiguration>
#include <QSslSocket>
#include <QTcpServer>
#include <QTcpSocket>
#include <QThreadPool>
#include <QTimer>
#include <QUuid>

#include "fileservice.h"
#include "log.h"
#include "protocol.h"

namespace {

constexpr qint64 kWindowBytes = 4 * 1024 * 1024;
constexpr qint64 kGrantBytes = 1024 * 1024;
constexpr int kMaxChunk = 64 * 1024;

qint64 nowMs()
{
    return QDateTime::currentMSecsSinceEpoch();
}

QString cloudScope(const QString &sn)
{
    return QStringLiteral("C:%1").arg(sn.right(6));
}

/** 暂存上传任务：把收完的临时文件写进云端暂存区（阻塞 I/O 放线程池） */
class SpoolUploadTask : public QRunnable
{
public:
    SpoolUploadTask(QPointer<CloudClient> client, CloudSpool *spool, quint32 cid,
                    const QString &localPath, const QString &targetSn, const QString &remotePath)
        : m_client(client)
        , m_spool(spool)
        , m_cid(cid)
        , m_localPath(localPath)
        , m_targetSn(targetSn)
        , m_remotePath(remotePath)
    {
    }

    void run() override
    {
        QString objectId;
        QString error;
        bool ok = m_spool && m_spool->uploadFile(m_localPath, m_targetSn, m_remotePath, &objectId,
                                                 &error);
        if (!ok && error.isEmpty())
            error = QStringLiteral("暂存服务不可用");
        if (auto *client = m_client.data()) {
            QMetaObject::invokeMethod(
                client,
                [client, cid = m_cid, ok, error]() {
                    if (client)
                        client->onSpoolUploaded(cid, ok, error);
                },
                Qt::QueuedConnection);
        }
    }

private:
    QPointer<CloudClient> m_client;
    CloudSpool *m_spool = nullptr;
    quint32 m_cid = 0;
    QString m_localPath;
    QString m_targetSn;
    QString m_remotePath;
};

/** 暂存箱巡检：把投递给本节点的对象拉回 store-dir 并清理 */
class SpoolDrainTask : public QRunnable
{
public:
    SpoolDrainTask(QPointer<CloudClient> client, CloudSpool *spool, const QString &storeDir)
        : m_client(client)
        , m_spool(spool)
        , m_storeDir(storeDir)
    {
    }

    void run() override
    {
        QString error;
        QVector<CloudSpool::ObjectInfo> objects;
        if (!m_spool || !m_spool->listObjects(&objects, &error)) {
            if (!error.isEmpty())
                Log::warn(Log::listenerScope(), QStringLiteral("[SPOOL_LIST] %1").arg(error));
        } else if (!objects.isEmpty()) {
            int fetched = 0;
            int skipped = 0;
            int failed = 0;
            for (const CloudSpool::ObjectInfo &object : objects) {
                QString finalPath;
                QString resolveError;
                if (!FileService::resolveRemotePath(m_storeDir, object.path, false, &finalPath,
                                                    &resolveError)) {
                    ++failed;
                    Log::warn(Log::listenerScope(),
                              QStringLiteral("[SPOOL_SKIP] 对象 %1 路径非法（%2）：%3")
                                  .arg(object.objectId, object.path, resolveError));
                    continue;
                }
                if (FileService::fileSize(finalPath) == object.size) {
                    QString sha;
                    QString hashError;
                    if (FileService::computeSha256(finalPath, &sha, &hashError)
                        && sha.compare(object.sha256, Qt::CaseInsensitive) == 0) {
                        m_spool->removeObject(object.objectId, nullptr);
                        ++skipped;
                        continue;
                    }
                }
                QString downloadError;
                if (!m_spool->downloadObject(object, finalPath, &downloadError)) {
                    ++failed;
                    Log::warn(Log::listenerScope(),
                              QStringLiteral("[SPOOL_FAIL] 取回 %1 失败：%2")
                                  .arg(object.path, downloadError));
                    continue;
                }
                m_spool->removeObject(object.objectId, nullptr);
                ++fetched;
            }
            Log::info(Log::listenerScope(),
                      QStringLiteral("[SPOOL_DRAIN] 暂存箱 %1 个对象：取回 %2，已存在 %3，失败 %4")
                          .arg(objects.size())
                          .arg(fetched)
                          .arg(skipped)
                          .arg(failed));
        }
        if (auto *client = m_client.data()) {
            QMetaObject::invokeMethod(
                client, [client]() {
                    if (client)
                        client->onDrainFinished();
                },
                Qt::QueuedConnection);
        }
    }

private:
    QPointer<CloudClient> m_client;
    CloudSpool *m_spool = nullptr;
    QString m_storeDir;
};

} // namespace

CloudClient::CloudClient(const Options &options, QObject *parent)
    : QObject(parent)
    , m_options(options)
{
}

CloudClient::~CloudClient()
{
    stop();
}

void CloudClient::updateReadyState(bool ready)
{
    if (m_ready == ready)
        return;
    m_ready = ready;
    emit readyChanged(ready);
}

bool CloudClient::start(QString *error)
{
    QString urlError;
    if (!CloudTransport::parseUrl(m_options.url, 9700, &m_tls, &m_host, &m_port, &urlError)) {
        if (error)
            *error = QStringLiteral("云端入口地址非法：%1").arg(urlError);
        return false;
    }
    m_spoolUrl = m_options.spoolUrl;

    m_bridge = new QTcpServer(this);
    // 重连时优先复用上一次的桥接端口：出站任务在启动时已把目标固定为该端口。
    if (m_options.bridgePort != 0)
        m_bridge->listen(QHostAddress::LocalHost, m_options.bridgePort);
    if (!m_bridge->isListening() && !m_bridge->listen(QHostAddress::LocalHost, 0)) {
        if (error)
            *error = QStringLiteral("本地桥接端口监听失败：%1").arg(m_bridge->errorString());
        return false;
    }
    m_bridgePort = m_bridge->serverPort();
    connect(m_bridge, &QTcpServer::newConnection, this, [this]() {
        while (QTcpSocket *socket = m_bridge->nextPendingConnection())
            onLocalConnected(socket);
    });

    m_heartbeat = new QTimer(this);
    m_heartbeat->setInterval(qMax(1000, m_options.heartbeatMs));
    connect(m_heartbeat, &QTimer::timeout, this, [this]() {
        if (!m_tunnel || m_tunnel->state() != QAbstractSocket::ConnectedState)
            return;
        if (m_missedPongs >= 3) {
            m_lastError = QStringLiteral("心跳超时（连续 %1 次无 pong）").arg(m_missedPongs);
            Log::warn(cloudScope(m_options.sn), QStringLiteral("[CLOUD] %1").arg(m_lastError));
            m_tunnel->abort();
            return;
        }
        ++m_missedPongs;
        send(CloudProtocol::pingMessage(nowMs()));
    });
    m_heartbeat->start();

    m_reconnect = new QTimer(this);
    m_reconnect->setSingleShot(true);
    connect(m_reconnect, &QTimer::timeout, this, [this]() { connectCloud(); });

    m_drain = new QTimer(this);
    if (m_options.spoolDrainSecs > 0) {
        m_drain->setInterval(m_options.spoolDrainSecs * 1000);
        connect(m_drain, &QTimer::timeout, this, [this]() { drainSpool(); });
        m_drain->start();
    }

    m_spoolPool = new QThreadPool(this);
    m_spoolPool->setMaxThreadCount(2);

    connectCloud();
    return true;
}

void CloudClient::stop()
{
    m_stopping = true;
    if (m_reconnect)
        m_reconnect->stop();
    if (m_heartbeat)
        m_heartbeat->stop();
    if (m_drain)
        m_drain->stop();
    if (m_spoolPool) {
        m_spoolPool->clear();
        m_spoolPool->waitForDone(5000);
    }
    const QVector<Channel *> channels = m_channels;
    m_channels.clear();
    for (Channel *channel : channels)
        releaseChannel(channel, true);
    if (m_tunnel) {        m_tunnel->abort();
        m_tunnel->deleteLater();
        m_tunnel = nullptr;
    }
    if (m_bridge) {
        m_bridge->close();
        m_bridge->deleteLater();
        m_bridge = nullptr;
    }
    updateReadyState(false);
}

bool CloudClient::waitReady(int timeoutMs)
{
    if (m_ready)
        return true;
    QEventLoop loop;
    QTimer timer;
    timer.setSingleShot(true);
    connect(&timer, &QTimer::timeout, &loop, &QEventLoop::quit);
    connect(this, &CloudClient::readyChanged, &loop, [&loop](bool ready) {
        if (ready)
            loop.quit();
    });
    timer.start(qMax(100, timeoutMs));
    loop.exec();
    return m_ready;
}

void CloudClient::connectCloud()
{
    if (m_stopping || m_reconnectBlocked)
        return;
    if (m_tunnel) {
        m_tunnel->abort();
        m_tunnel->deleteLater();
        m_tunnel = nullptr;
    }
    m_rx.clear();
    updateReadyState(false);

    QTcpSocket *socket = nullptr;
    if (m_tls) {
        auto *ssl = new QSslSocket(this);
        QSslConfiguration config = QSslConfiguration::defaultConfiguration();
        if (m_options.insecure)
            ssl->setPeerVerifyMode(QSslSocket::VerifyNone);
        if (!m_options.caFile.isEmpty()) {
            const QList<QSslCertificate> extra = QSslCertificate::fromPath(m_options.caFile);
            if (!extra.isEmpty()) {
                QList<QSslCertificate> list = config.caCertificates();
                list.append(extra);
                config.setCaCertificates(list);
            }
        }
        ssl->setSslConfiguration(config);
        connect(ssl, QOverload<const QList<QSslError> &>::of(&QSslSocket::sslErrors), this,
                [this, ssl](const QList<QSslError> &errors) {
                    QString expected = m_options.pin;
                    expected.remove(QLatin1Char(':'));
                    const QString actual = QString::fromLatin1(
                        ssl->peerCertificate().digest(QCryptographicHash::Sha256).toHex());
                    const bool pinned = !expected.isEmpty()
                                        && actual.compare(expected, Qt::CaseInsensitive) == 0;
                    if (m_options.insecure || pinned) {
                        ssl->ignoreSslErrors();
                        return;
                    }
                    QStringList texts;
                    for (const QSslError &error : errors)
                        texts << error.errorString();
                    m_lastError = QStringLiteral("TLS 校验失败：%1").arg(texts.join(QLatin1Char(';')));
                    Log::error(cloudScope(m_options.sn), QStringLiteral("[CLOUD] %1").arg(m_lastError));
                    ssl->abort();
                });
        ssl->connectToHostEncrypted(m_host, m_port);
        socket = ssl;
    } else {
        socket = new QTcpSocket(this);
        socket->connectToHost(m_host, m_port);
    }
    m_tunnel = socket;

    connect(socket, &QTcpSocket::connected, this, [this]() { onTunnelConnected(); });
    connect(socket, &QTcpSocket::readyRead, this, [this]() { onTunnelReadyRead(); });
    connect(socket, &QTcpSocket::disconnected, this, [this]() {
        onTunnelClosed(QStringLiteral("连接已断开"));
    });
#if QT_VERSION >= QT_VERSION_CHECK(5, 15, 0)
    connect(socket, &QAbstractSocket::errorOccurred, this, [this](QAbstractSocket::SocketError) {
        onTunnelClosed(m_tunnel ? m_tunnel->errorString() : QStringLiteral("套接字错误"));
    });
#else
    connect(socket, QOverload<QAbstractSocket::SocketError>::of(&QAbstractSocket::error), this,
            [this](QAbstractSocket::SocketError) {
                onTunnelClosed(m_tunnel ? m_tunnel->errorString() : QStringLiteral("套接字错误"));
            });
#endif
}

void CloudClient::onTunnelConnected()
{
    m_missedPongs = 0;
    m_lastPong = nowMs();
    QStringList caps{QStringLiteral("relay"), QStringLiteral("spool")};
    send(CloudProtocol::helloMessage(m_options.sn, m_options.name, caps, QString()));
    Log::info(cloudScope(m_options.sn),
              QStringLiteral("[CLOUD] 已连接 %1:%2（%3），发送 hello")
                  .arg(m_host)
                  .arg(static_cast<int>(m_port))
                  .arg(m_tls ? QStringLiteral("TLS") : QStringLiteral("明文")));
}

void CloudClient::onTunnelReadyRead()
{
    m_rx.append(m_tunnel->readAll());
    for (;;) {
        const CloudProtocol::DecodeResult result = m_rx.next();
        if (result.status == CloudProtocol::DecodeStatus::NeedMore)
            break;
        if (result.status == CloudProtocol::DecodeStatus::Error) {
            m_lastError = QStringLiteral("帧解析失败：%1").arg(result.error);
            Log::warn(cloudScope(m_options.sn), QStringLiteral("[CLOUD] %1").arg(m_lastError));
            m_tunnel->abort();
            break;
        }
        handleFrame(result.frame.header, result.frame.payload);
        if (!m_tunnel)
            break;
    }
}

void CloudClient::onTunnelClosed(const QString &reason)
{
    if (m_stopping)
        return;
    updateReadyState(false);
    // 隧道断开后，所有通道都失去意义：关闭本地连接，让出站任务重连重试。
    const QVector<Channel *> channels = m_channels;
    m_channels.clear();
    for (Channel *channel : channels)
        releaseChannel(channel, true);
    scheduleReconnect(reason);
}

void CloudClient::scheduleReconnect(const QString &reason)
{
    if (m_stopping || m_reconnectBlocked)
        return;
    ++m_reconnects;
    if (m_options.retryLimit > 0 && m_reconnects > m_options.retryLimit) {
        m_lastError = QStringLiteral("重连次数已达上限 %1：%2")
                          .arg(m_options.retryLimit)
                          .arg(reason);
        Log::error(cloudScope(m_options.sn), QStringLiteral("[CLOUD] %1").arg(m_lastError));
        return;
    }
    const int delayMs = qMin(30000, 1000 << qMin(5, m_reconnects - 1));
    m_lastError = reason;
    Log::warn(cloudScope(m_options.sn),
              QStringLiteral("[CLOUD] %1，%2 秒后第 %3 次重连")
                  .arg(reason)
                  .arg(delayMs / 1000.0, 0, 'f', 1)
                  .arg(m_reconnects));
    if (m_reconnect)
        m_reconnect->start(delayMs);
}

void CloudClient::send(const QJsonObject &header, const QByteArray &payload)
{
    if (!m_tunnel || m_tunnel->state() != QAbstractSocket::ConnectedState)
        return;
    m_tunnel->write(CloudProtocol::encodeFrame(header, payload));
}

void CloudClient::handleFrame(const QJsonObject &header, const QByteArray &payload)
{
    const QString type = header.value(QStringLiteral("t")).toString();
    if (type == QLatin1String(CloudProtocol::Type::kAuth)) {
        const QString nonce = header.value(QStringLiteral("nonce")).toString();
        const qint64 ts = static_cast<qint64>(header.value(QStringLiteral("ts")).toDouble());
        const QString mac = CloudProtocol::computeMac(m_options.token.toUtf8(), m_options.sn,
                                                      nonce, ts);
        send(CloudProtocol::authReplyMessage(mac, ts));
        return;
    }
    if (type == QLatin1String(CloudProtocol::Type::kReady)) {
        handleReady(header);
        return;
    }
    if (type == QLatin1String(CloudProtocol::Type::kPing)) {
        send(CloudProtocol::pongMessage(
            static_cast<qint64>(header.value(QStringLiteral("ts")).toDouble())));
        return;
    }
    if (type == QLatin1String(CloudProtocol::Type::kPong)) {
        m_missedPongs = 0;
        m_lastPong = nowMs();
        return;
    }
    if (type == QLatin1String(CloudProtocol::Type::kPresence)) {
        const QString peer = header.value(QStringLiteral("sn")).toString();
        const bool online = header.value(QStringLiteral("online")).toBool();
        Log::debug(cloudScope(m_options.sn),
                   QStringLiteral("[CLOUD_PRESENCE] %1 %2")
                       .arg(peer, online ? QStringLiteral("上线") : QStringLiteral("离线")));
        return;
    }
    if (type == QLatin1String(CloudProtocol::Type::kOpen)) {
        handleOpen(header);
        return;
    }
    if (type == QLatin1String(CloudProtocol::Type::kOpenOk)
        || type == QLatin1String(CloudProtocol::Type::kOpenErr)) {
        handleOpenResult(header);
        return;
    }
    if (type == QLatin1String(CloudProtocol::Type::kData)) {
        handleRemoteData(header, payload);
        return;
    }
    if (type == QLatin1String(CloudProtocol::Type::kWindow)) {
        handleWindow(header);
        return;
    }
    if (type == QLatin1String(CloudProtocol::Type::kClose)) {
        handleClose(header);
        return;
    }
    if (type == QLatin1String(CloudProtocol::Type::kError)) {
        const QString code = header.value(QStringLiteral("code")).toString();
        const QString message = header.value(QStringLiteral("message")).toString();
        m_lastError = QStringLiteral("%1：%2").arg(code, message);
        Log::warn(cloudScope(m_options.sn),
                  QStringLiteral("[CLOUD_ERR] %1").arg(m_lastError));
        if (code == QLatin1String(CloudProtocol::Code::kSuperseded)
            || code == QLatin1String(CloudProtocol::Code::kUnauthorized)
            || code == QLatin1String(CloudProtocol::Code::kForbidden)) {
            // 抢占/鉴权失败是终态：继续重连只会反复失败。
            m_reconnectBlocked = true;
        }
        return;
    }
    if (type == QLatin1String(CloudProtocol::Type::kDrain)) {
        Log::warn(cloudScope(m_options.sn), QStringLiteral("[CLOUD] 云端要求排空，停止新通道"));
        return;
    }
}

void CloudClient::handleReady(const QJsonObject &ready)
{
    m_lastReady = ready;
    m_sid = ready.value(QStringLiteral("sid")).toString();
    m_epoch = static_cast<qint64>(ready.value(QStringLiteral("epoch")).toDouble());
    m_reconnects = 0;
    m_lastError.clear();
    updateReadyState(true);
    Log::info(cloudScope(m_options.sn),
              QStringLiteral("[CLOUD_READY] 已上线：sid=%1 epoch=%2 通道上限=%3 桥接端口=%4")
                  .arg(m_sid)
                  .arg(m_epoch)
                  .arg(ready.value(QStringLiteral("limits"))
                           .toObject()
                           .value(QStringLiteral("maxChannels"))
                           .toInt())
                  .arg(m_bridgePort));
    const QJsonObject spool = ready.value(QStringLiteral("spool")).toObject();
    if (spool.value(QStringLiteral("enabled")).toBool(false)) {
        const int pending = spool.value(QStringLiteral("objects")).toArray().size();
        Log::info(cloudScope(m_options.sn),
                  QStringLiteral("[CLOUD_SPOOL] 暂存已启用：TTL %1 小时，待收 %2 个对象")
                      .arg(spool.value(QStringLiteral("ttlMs")).toDouble() / 3600000.0, 0, 'f', 1)
                      .arg(pending));
        if (pending > 0)
            drainSpool();
    }
}

bool CloudClient::peerAllowed(const QString &sn) const
{
    if (m_options.allowSns.isEmpty())
        return true;
    for (const QString &item : m_options.allowSns) {
        if (item == QLatin1String("*") || item.compare(sn, Qt::CaseInsensitive) == 0)
            return true;
    }
    return false;
}

void CloudClient::handleOpen(const QJsonObject &header)
{
    const quint32 cid = static_cast<quint32>(header.value(QStringLiteral("cid")).toInt());
    const QString peer = header.value(QStringLiteral("peer")).toString();
    const QString op = header.value(QStringLiteral("op")).toString();
    if (!peerAllowed(peer)) {
        send(CloudProtocol::openErrMessage(cid, QString::fromLatin1(CloudProtocol::Code::kForbidden),
                                           false, QStringLiteral("不在 --cloud-allow-sn 允许列表")));
        return;
    }
    if (m_channels.size() >= m_options.maxChannels) {
        send(CloudProtocol::openErrMessage(cid, QString::fromLatin1(CloudProtocol::Code::kBusy), true,
                                           QStringLiteral("并发通道已达上限")));
        return;
    }

    auto *socket = new QTcpSocket(this);
    auto *channel = new Channel;
    channel->cid = cid;
    channel->local = socket;
    channel->inbound = true;
    channel->peer = peer;
    channel->op = op;
    channel->credit = kWindowBytes;
    m_channels.append(channel);

    connect(socket, &QTcpSocket::readyRead, this, [this, channel]() { pumpLocal(channel); });
    connect(socket, &QTcpSocket::disconnected, this, [this, channel]() {
        closeChannel(channel, QStringLiteral("local_closed"), true);
    });
    connect(socket, &QTcpSocket::connected, this, [this, channel]() {
        channel->opened = true;
        send(CloudProtocol::openOkMessage(channel->cid, m_options.sn, m_epoch));
        pumpLocal(channel);
    });
    connect(socket, &QTcpSocket::errorOccurred, this, [this, channel](QAbstractSocket::SocketError) {
        if (!channel->opened) {
            send(CloudProtocol::openErrMessage(
                channel->cid, QString::fromLatin1(CloudProtocol::Code::kRelayUnavailable), true,
                QStringLiteral("本机入站端口不可用")));
            closeChannel(channel, QStringLiteral("local_connect_failed"), false);
        }
    });
    Log::debug(cloudScope(m_options.sn),
               QStringLiteral("[CLOUD_IN] %1 请求通道 cid=%2（op=%3）").arg(peer).arg(cid).arg(op));
    socket->connectToHost(QHostAddress::LocalHost, m_options.localPort);
}

void CloudClient::handleOpenResult(const QJsonObject &header)
{
    const quint32 cid = static_cast<quint32>(header.value(QStringLiteral("cid")).toInt());
    Channel *channel = channelOf(cid);
    if (!channel)
        return;
    const QString type = header.value(QStringLiteral("t")).toString();
    if (type == QLatin1String(CloudProtocol::Type::kOpenOk)) {
        channel->opened = true;
        channel->credit = kWindowBytes;
        connect(channel->local, &QTcpSocket::readyRead, this,
                [this, channel]() { pumpLocal(channel); });
        pumpLocal(channel);
        return;
    }

    const QString code = header.value(QStringLiteral("code")).toString();
    const QString message = header.value(QStringLiteral("message")).toString();
    Log::warn(cloudScope(m_options.sn),
              QStringLiteral("[CLOUD_OPEN_ERR] cid=%1 %2（%3）").arg(cid).arg(code, message));

    const bool canSpool = m_options.mode != QLatin1String("relay")
                          && channel->op != QLatin1String("pull");
    if (code == QLatin1String(CloudProtocol::Code::kTargetOffline) && canSpool) {
        startSink(channel, message);
        return;
    }
    failChannel(channel, code, message);
}

void CloudClient::handleRemoteData(const QJsonObject &header, const QByteArray &payload)
{
    const quint32 cid = static_cast<quint32>(header.value(QStringLiteral("cid")).toInt());
    Channel *channel = channelOf(cid);
    if (!channel || !channel->local)
        return;
    channel->local->write(payload);
    channel->grantPending += payload.size();
    if (channel->grantPending >= kGrantBytes) {
        send(CloudProtocol::windowMessage(cid, static_cast<int>(channel->grantPending)));
        channel->grantPending = 0;
    }
}

void CloudClient::handleWindow(const QJsonObject &header)
{
    const quint32 cid = static_cast<quint32>(header.value(QStringLiteral("cid")).toInt());
    Channel *channel = channelOf(cid);
    if (!channel)
        return;
    channel->credit += header.value(QStringLiteral("credit")).toInt();
    if (channel->credit > 0)
        pumpLocal(channel);
}

void CloudClient::handleClose(const QJsonObject &header)
{
    const quint32 cid = static_cast<quint32>(header.value(QStringLiteral("cid")).toInt());
    Channel *channel = channelOf(cid);
    if (!channel)
        return;
    closeChannel(channel, QStringLiteral("peer_close"), false);
}

void CloudClient::onLocalConnected(QTcpSocket *socket)
{
    if (!m_ready || m_options.targetSn.isEmpty()) {
        Log::warn(cloudScope(m_options.sn),
                  QStringLiteral("[CLOUD_BRIDGE] 云端未就绪或未指定 --to-sn，拒绝本地连接"));
        socket->abort();
        socket->deleteLater();
        return;
    }
    if (m_channels.size() >= m_options.maxChannels) {
        socket->abort();
        socket->deleteLater();
        return;
    }
    auto *channel = new Channel;
    channel->cid = takeCid();
    channel->local = socket;
    channel->peer = m_options.targetSn;
    channel->op = m_options.op;
    channel->credit = kWindowBytes;
    m_channels.append(channel);
    connect(socket, &QTcpSocket::disconnected, this, [this, channel]() {
        closeChannel(channel, QStringLiteral("local_closed"), true);
    });
    send(CloudProtocol::openMessage(channel->cid, m_options.targetSn, m_options.op, QString()));
    Log::debug(cloudScope(m_options.sn),
               QStringLiteral("[CLOUD_OUT] 本地连接 → open cid=%1 peer=%2")
                   .arg(channel->cid)
                   .arg(m_options.targetSn));
}

void CloudClient::pumpLocal(Channel *channel)
{
    if (!channel || !channel->local || channel->closing)
        return;
    if (channel->sink)
        return;
    if (!channel->opened)
        return;
    while (channel->credit > 0) {
        const qint64 want = qMin<qint64>(kMaxChunk, channel->credit);
        const QByteArray data = channel->local->read(want);
        if (data.isEmpty())
            break;
        channel->credit -= data.size();
        send(CloudProtocol::dataHeader(channel->cid, data), data);
    }
}

void CloudClient::startSink(Channel *channel, const QString &reason)
{
    if (!m_spool || !m_spool->valid()) {
        failChannel(channel, QStringLiteral("spool_expired"),
                    QStringLiteral("目标离线且暂存不可用"));
        return;
    }
    channel->sink = true;
    channel->opened = false;
    Log::info(cloudScope(m_options.sn),
              QStringLiteral("[CLOUD_SPOOL_FALLBACK] 目标 %1 离线（%2），本次改走云端暂存")
                  .arg(channel->peer, reason));
    disconnect(channel->local, &QTcpSocket::readyRead, this, nullptr);
    connect(channel->local, &QTcpSocket::readyRead, this,
            [this, channel]() { handleSinkFrames(channel); });
    channel->local->setReadBufferSize(0);
    handleSinkFrames(channel);
}

bool CloudClient::handleSinkFrames(Channel *channel)
{
    if (!channel || !channel->local)
        return false;
    channel->rx.append(channel->local->readAll());
    for (;;) {
        const int nl = channel->rx.indexOf('\n');
        if (nl < 0)
            return true;
        bool ok = false;
        const QJsonObject head = Protocol::decode(channel->rx.left(nl), &ok);
        if (!ok) {
            abortSink(channel, QStringLiteral("bad_request"),
                      QStringLiteral("暂存回退收到非法内层帧"));
            return false;
        }
        const int len = head.value(QStringLiteral("len")).toInt(0);
        if (channel->rx.size() < nl + 1 + len)
            return true;
        const QByteArray payload = channel->rx.mid(nl + 1, len);
        channel->rx.remove(0, nl + 1 + len);

        const QString type = head.value(QStringLiteral("t")).toString();
        if (type == QLatin1String("beat"))
            continue;
        if (type == QLatin1String("req")) {
            const QString op = head.value(QStringLiteral("op")).toString();
            if (op != QLatin1String("push") && op != QLatin1String("send")) {
                abortSink(channel, QStringLiteral("unsupported"),
                          QStringLiteral("云端暂存只承接推送（op=%1）").arg(op));
                return false;
            }
            channel->expectSize = static_cast<qint64>(
                head.value(QStringLiteral("size")).toDouble(-1));
            channel->expectSha = head.value(QStringLiteral("sha256")).toString().trimmed().toLower();
            channel->targetPath = head.value(QStringLiteral("path")).toString();
            channel->sinkId = head.value(QStringLiteral("id")).toString();
            channel->written = 0;
            channel->expectOffset = 0;
            channel->hash.reset();
            if (channel->expectSize < 0 || channel->expectSha.isEmpty()
                || channel->targetPath.isEmpty()) {
                abortSink(channel, QStringLiteral("bad_request"),
                          QStringLiteral("req 缺少 size/sha256/path"));
                return false;
            }
            QDir dir(m_options.storeDir + QStringLiteral("/.cloudspool"));
            if (!dir.mkpath(QStringLiteral("."))) {
                abortSink(channel, QStringLiteral("no_space"),
                          QStringLiteral("无法创建暂存临时目录"));
                return false;
            }
            channel->spoolTemp = dir.filePath(
                QStringLiteral("spool-%1.part")
                    .arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
            channel->spoolFile.reset(new QFile(channel->spoolTemp));
            if (!channel->spoolFile->open(QIODevice::WriteOnly | QIODevice::Truncate)) {
                abortSink(channel, QStringLiteral("no_space"),
                          QStringLiteral("无法创建暂存临时文件"));
                return false;
            }
            channel->local->write(Protocol::encode(
                Protocol::readyMessage(3, channel->sinkId, channel->expectSize,
                                       channel->expectSha, 0, m_options.chunkSize)));
            continue;
        }
        if (type == QLatin1String("data")) {
            if (!channel->spoolFile) {
                abortSink(channel, QStringLiteral("bad_request"), QStringLiteral("未收到 req"));
                return false;
            }
            if (!Protocol::crc32Matches(payload, head.value(QStringLiteral("crc32")).toString())) {
                abortSink(channel, QStringLiteral("frame_corrupt"), QStringLiteral("数据帧 CRC 不一致"));
                return false;
            }
            const qint64 offset = static_cast<qint64>(
                head.value(QStringLiteral("offset")).toDouble(-1));
            if (offset != channel->expectOffset) {
                abortSink(channel, QStringLiteral("range_invalid"),
                          QStringLiteral("数据偏移不连续：期望 %1，实际 %2")
                              .arg(channel->expectOffset)
                              .arg(offset));
                return false;
            }
            if (channel->spoolFile->write(payload) != payload.size()) {
                abortSink(channel, QStringLiteral("no_space"), QStringLiteral("写入暂存临时文件失败"));
                return false;
            }
            channel->hash.addData(payload);
            channel->written += payload.size();
            channel->expectOffset += payload.size();
            continue;
        }
        if (type == QLatin1String("done")) {
            if (!channel->spoolFile || channel->uploading) {
                abortSink(channel, QStringLiteral("bad_request"), QStringLiteral("未收到 req"));
                return false;
            }
            channel->spoolFile->close();
            if (channel->written != channel->expectSize) {
                abortSink(channel, QStringLiteral("bad_request"),
                          QStringLiteral("长度不一致：期望 %1，实际 %2")
                              .arg(channel->expectSize)
                              .arg(channel->written));
                return false;
            }
            const QString actual = QString::fromLatin1(channel->hash.result().toHex());
            if (actual.compare(channel->expectSha, Qt::CaseInsensitive) != 0) {
                abortSink(channel, QStringLiteral("hash_mismatch"),
                          QStringLiteral("SHA-256 不一致"));
                return false;
            }
            channel->uploading = true;
            if (m_spoolPool) {
                m_spoolPool->start(new SpoolUploadTask(QPointer<CloudClient>(this), m_spool,
                                                       channel->cid, channel->spoolTemp,
                                                       m_options.targetSn, channel->targetPath));
            } else {
                onSpoolUploaded(channel->cid, false, QStringLiteral("内部线程池不可用"));
            }
            return true;
        }
        if (type == QLatin1String("cancel")) {
            abortSink(channel, QStringLiteral("aborted"),
                      head.value(QStringLiteral("reason")).toString());
            return false;
        }
    }
}

void CloudClient::abortSink(Channel *channel, const QString &code, const QString &message)
{
    if (!channel)
        return;
    Log::warn(cloudScope(m_options.sn),
              QStringLiteral("[CLOUD_SPOOL_ABORT] cid=%1 %2（%3）")
                  .arg(channel->cid)
                  .arg(code, message));
    // 云端不接受 error 帧（通道此时尚未建立），只把错误回给本地出站任务。
    if (channel->local) {
        channel->local->write(Protocol::encode(
            Protocol::errorMessage(channel->sinkId, code, message, false)));
        channel->local->disconnectFromHost();
    }
    closeChannel(channel, QStringLiteral("spool_abort"), false);
}

void CloudClient::failChannel(Channel *channel, const QString &code, const QString &message)
{
    if (!channel)
        return;
    if (channel->local && !channel->sink) {
        channel->local->write(Protocol::encode(
            Protocol::errorMessage(QString(), code, message, CloudProtocol::isRetryable(code))));
        channel->local->disconnectFromHost();
    }
    closeChannel(channel, code, false);
}

void CloudClient::onSpoolUploaded(quint32 cid, bool ok, const QString &error)
{
    Channel *channel = channelOf(cid);
    if (!channel) {
        Log::warn(cloudScope(m_options.sn),
                  QStringLiteral("[CLOUD_SPOOL] cid=%1 上传结束时通道已关闭（%2）")
                      .arg(cid)
                      .arg(ok ? QStringLiteral("成功") : error));
        return;
    }
    if (!ok) {
        abortSink(channel, QStringLiteral("spool_expired"), error);
        return;
    }
    if (channel->local) {
        channel->local->write(Protocol::encode(Protocol::okMessage(
            channel->sinkId, channel->expectSize, channel->expectSha, false, true)));
        channel->local->disconnectFromHost();
    }
    Log::info(cloudScope(m_options.sn),
              QStringLiteral("[CLOUD_SPOOL_OK] cid=%1 已入暂存箱：%2 → %3（对端上线后自动取回）")
                  .arg(cid)
                  .arg(channel->targetPath, channel->peer));
    if (!channel->spoolTemp.isEmpty())
        QFile::remove(channel->spoolTemp);
    closeChannel(channel, QStringLiteral("spooled"), false);
}

void CloudClient::drainSpool()
{
    if (m_draining || !m_spool || !m_spool->valid() || m_stopping || !m_ready)
        return;
    m_draining = true;
    m_spoolPool->start(new SpoolDrainTask(QPointer<CloudClient>(this), m_spool,
                                          m_options.storeDir));
}

void CloudClient::onDrainFinished()
{
    m_draining = false;
}

void CloudClient::closeChannel(Channel *channel, const QString &reason, bool notifyPeer)
{
    if (!channel || channel->closing)
        return;
    channel->closing = true;
    if (notifyPeer)
        send(CloudProtocol::closeMessage(channel->cid, QStringLiteral("both"), reason));
    if (!channel->spoolTemp.isEmpty() && !channel->uploading)
        QFile::remove(channel->spoolTemp);
    m_channels.removeOne(channel);
    releaseChannel(channel, false);
    Log::debug(cloudScope(m_options.sn),
               QStringLiteral("[CLOUD_CH_CLOSE] %1").arg(reason));
}

/**
 * 释放通道：先断开本地 socket 到本对象的所有信号（避免回调再摸已删的 Channel），
 * 再把 Channel 的析构挂到 socket 的 destroyed 上——soket 最后一个回调一定晚于
 * 所有排队信号，从而杜绝 use-after-free。
 */
void CloudClient::releaseChannel(Channel *channel, bool abortSocket)
{
    if (!channel)
        return;
    QTcpSocket *socket = channel->local;
    channel->local = nullptr;
    if (!socket) {
        delete channel;
        return;
    }
    QObject::disconnect(socket, nullptr, this, nullptr);
    if (abortSocket) {
        socket->abort();
        socket->deleteLater();
    } else {
        socket->disconnectFromHost();
        if (socket->state() == QAbstractSocket::UnconnectedState)
            socket->deleteLater();
        else
            connect(socket, &QAbstractSocket::disconnected, socket, &QObject::deleteLater);
    }
    connect(socket, &QObject::destroyed, this, [channel]() { delete channel; });
    // 兜底：对端迟迟不 FIN 时也要回收，避免通道泄漏。
    QTimer::singleShot(10000, socket, &QObject::deleteLater);
}

CloudClient::Channel *CloudClient::channelOf(quint32 cid) const
{
    for (Channel *channel : m_channels) {
        if (channel->cid == cid)
            return channel;
    }
    return nullptr;
}

quint32 CloudClient::takeCid()
{
    for (int attempt = 0; attempt < 1000; ++attempt) {
        const quint32 cid = m_nextCid++;
        if (m_nextCid == 0)
            m_nextCid = 1;
        if (!channelOf(cid))
            return cid;
    }
    return m_nextCid++;
}

QJsonObject CloudClient::state() const
{
    QJsonObject object;
    object.insert(QStringLiteral("url"), m_options.url);
    object.insert(QStringLiteral("spoolUrl"), m_spoolUrl);
    object.insert(QStringLiteral("tls"), m_tls);
    object.insert(QStringLiteral("sn"), m_options.sn);
    object.insert(QStringLiteral("targetSn"), m_options.targetSn);
    object.insert(QStringLiteral("mode"), m_options.mode);
    object.insert(QStringLiteral("ready"), m_ready);
    object.insert(QStringLiteral("sid"), m_sid);
    object.insert(QStringLiteral("epoch"), static_cast<double>(m_epoch));
    object.insert(QStringLiteral("bridgePort"), static_cast<int>(m_bridgePort));
    object.insert(QStringLiteral("channels"), m_channels.size());
    object.insert(QStringLiteral("reconnects"), m_reconnects);
    object.insert(QStringLiteral("lastError"), m_lastError);
    object.insert(QStringLiteral("spoolFallback"), m_options.mode != QLatin1String("relay"));
    return object;
}
