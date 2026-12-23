#include "cloudmqttclient.h"

#include <QAbstractSocket>
#include <QCryptographicHash>
#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSslCertificate>
#include <QSslConfiguration>
#include <QSslSocket>
#include <QTcpSocket>
#include <QTimer>

#include "log.h"

namespace {

/** MQTT 剩余长度：7 位一组、最高位续位 */
QByteArray encodeRemaining(int length)
{
    QByteArray out;
    int value = qMax(0, length);
    do {
        quint8 digit = static_cast<quint8>(value % 128);
        value /= 128;
        if (value > 0)
            digit |= 0x80;
        out.append(static_cast<char>(digit));
    } while (value > 0);
    return out;
}

/** MQTT UTF-8 字符串：2 字节大端长度 + 内容 */
QByteArray encodeString(const QByteArray &text)
{
    QByteArray out;
    out.append(static_cast<char>((text.size() >> 8) & 0xFF));
    out.append(static_cast<char>(text.size() & 0xFF));
    out.append(text);
    return out;
}

bool readString(const QByteArray &body, int *pos, QString *out)
{
    if (*pos + 2 > body.size())
        return false;
    const int length = (static_cast<quint8>(body.at(*pos)) << 8)
                       | static_cast<quint8>(body.at(*pos + 1));
    *pos += 2;
    if (length < 0 || *pos + length > body.size())
        return false;
    *out = QString::fromUtf8(body.mid(*pos, length));
    *pos += length;
    return true;
}

QString digestOf(const QByteArray &sha256)
{
    return QString::fromLatin1(sha256.toHex());
}

QString mqttScope(const QString &sn)
{
    return QStringLiteral("CLOUD-MQTT:%1").arg(sn.isEmpty() ? QStringLiteral("-") : sn);
}

/** MQTT 主题过滤器匹配：'#' 匹配任意层级，'+' 匹配单层（本场景过滤器不含 $/ 规则） */
bool topicMatchesFilter(const QString &topic, const QString &filter)
{
    const QStringList topicLevels = topic.split(QLatin1Char('/'));
    const QStringList filterLevels = filter.split(QLatin1Char('/'));
    for (int i = 0; i < filterLevels.size(); ++i) {
        const QString &level = filterLevels.at(i);
        if (level == QLatin1String("#"))
            return true;
        if (i >= topicLevels.size())
            return false;
        if (level != QLatin1String("+") && level != topicLevels.at(i))
            return false;
    }
    return topicLevels.size() == filterLevels.size();
}

} // namespace

CloudMqttClient::CloudMqttClient(const Options &options, QObject *parent)
    : QObject(parent)
    , m_options(options)
{
}

CloudMqttClient::~CloudMqttClient() = default;

bool CloudMqttClient::start(QString *error)
{
    if (m_options.host.isEmpty()) {
        if (error)
            *error = QStringLiteral("MQTT 服务器地址未配置");
        return false;
    }
    if (m_socket) {
        if (error)
            *error = QStringLiteral("MQTT 客户端已启动");
        return false;
    }

    m_clientId = m_options.clientId.isEmpty()
                     ? QStringLiteral("fs-%1").arg(m_options.sn.isEmpty()
                                                       ? QStringLiteral("node")
                                                       : m_options.sn)
                           .toUtf8()
                     : m_options.clientId.toUtf8();
    QString prefix = m_options.topicPrefix;
    while (prefix.endsWith(QLatin1Char('/')))
        prefix.chop(1);
    m_statusTopic = QStringLiteral("%1/%2/status").arg(prefix, m_options.sn);
    m_probeTopic = QStringLiteral("%1/%2/probe").arg(prefix, m_options.sn);
    m_replyTopic = QStringLiteral("%1/%2/probe/reply").arg(prefix, m_options.sn);

    m_keepAlive = new QTimer(this);
    m_keepAlive->setInterval(qMax(1000, m_options.keepAliveSecs * 1000));
    connect(m_keepAlive, &QTimer::timeout, this, [this]() {
        if (!m_connected)
            return;
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        const qint64 idle = now - m_lastRxMs;
        // 两个心跳周期没有任何入站数据，认为链路已死，主动重连
        if (idle > static_cast<qint64>(m_options.keepAliveSecs) * 2000) {
            scheduleReconnect(QStringLiteral("MQTT 保活超时（%1 ms 无响应）").arg(idle));
            return;
        }
        // QoS1 发布超时未收到 PUBACK：链路不可靠，重连后重新上报状态
        for (auto it = m_pendingAcks.constBegin(); it != m_pendingAcks.constEnd(); ++it) {
            if (now - it.value() > qMax(500, m_options.publishTimeoutMs)) {
                scheduleReconnect(QStringLiteral("MQTT 发布确认超时（packetId %1）").arg(it.key()));
                return;
            }
        }
        // 标准 MQTT PINGREQ 心跳（固定间隔，默认 30 秒）
        sendPacket(0xC0, QByteArray());
        Log::debug(mqttScope(m_options.sn),
                   QStringLiteral("[CLOUD-MQTT] 发送心跳 PINGREQ（间隔 %1 秒）")
                       .arg(m_options.keepAliveSecs));
    });

    m_reconnect = new QTimer(this);
    m_reconnect->setSingleShot(true);
    connect(m_reconnect, &QTimer::timeout, this, [this]() { connectBroker(); });

    m_status = new QTimer(this);
    m_status->setInterval(qMax(5000, m_options.statusIntervalSecs * 1000));
    connect(m_status, &QTimer::timeout, this, [this]() { publishStatus(); });

    // 限流队列的延迟发送定时器（单次触发，按最小发送间隔排程）
    m_flushTimer = new QTimer(this);
    m_flushTimer->setSingleShot(true);
    connect(m_flushTimer, &QTimer::timeout, this, [this]() { flushQueue(); });

    connectBroker();
    return true;
}

void CloudMqttClient::stop()
{
    m_stopping = true;
    if (m_keepAlive)
        m_keepAlive->stop();
    if (m_reconnect)
        m_reconnect->stop();
    if (m_status)
        m_status->stop();
    if (m_flushTimer)
        m_flushTimer->stop();
    clearQueue(QStringLiteral("客户端停止"));

    if (m_socket) {
        if (m_connected)
            sendPacket(0xE0, QByteArray());
        m_socket->disconnect(this);
        m_socket->abort();
        m_socket->deleteLater();
        m_socket = nullptr;
    }
    m_connected = false;
    m_state = QStringLiteral("stopped");
    m_rx.clear();
}

void CloudMqttClient::setTcpConnected(bool connected)
{
    if (m_tcpConnected == connected)
        return;
    m_tcpConnected = connected;
    publishStatus();
}

QJsonObject CloudMqttClient::statusJson() const
{
    QJsonObject object;
    object.insert(QStringLiteral("configured"), !m_options.host.isEmpty());
    object.insert(QStringLiteral("connected"), m_connected);
    object.insert(QStringLiteral("state"), m_state);
    object.insert(QStringLiteral("reconnects"), m_reconnects);
    if (!m_lastError.isEmpty())
        object.insert(QStringLiteral("lastError"), m_lastError);
    object.insert(QStringLiteral("tls"), m_options.useTls);
    object.insert(QStringLiteral("keepAlive"), m_options.keepAliveSecs);
    object.insert(QStringLiteral("heartbeatSecs"), m_options.keepAliveSecs);
    object.insert(QStringLiteral("qos"), m_options.qos);
    object.insert(QStringLiteral("statusInterval"), m_options.statusIntervalSecs);
    object.insert(QStringLiteral("topicPrefix"), m_options.topicPrefix);
    object.insert(QStringLiteral("minPublishIntervalMs"), m_options.minPublishIntervalMs);
    object.insert(QStringLiteral("maxPayloadBytes"), m_options.maxPayloadBytes);
    object.insert(QStringLiteral("maxQueuedMessages"), m_options.maxQueuedMessages);
    object.insert(QStringLiteral("queued"), m_queue.size());
    object.insert(QStringLiteral("throttled"), m_throttled);
    object.insert(QStringLiteral("dropped"), m_dropped);
    // 地址与账号密码一律不外泄
    return object;
}

void CloudMqttClient::connectBroker()
{
    if (m_stopping)
        return;
    if (m_socket) {
        m_socket->disconnect(this);
        m_socket->abort();
        m_socket->deleteLater();
        m_socket = nullptr;
    }
    m_rx.clear();
    m_connected = false;
    m_state = QStringLiteral("connecting");

    if (m_options.useTls) {
        auto *ssl = new QSslSocket(this);
        QSslConfiguration config = QSslConfiguration::defaultConfiguration();
        // 钉扎或跳过校验时先放开链校验，握手后再按指纹做强校验
        if (m_options.insecure || !m_options.pin.isEmpty())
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
                [this, ssl](const QList<QSslError> &) {
                    if (m_options.insecure)
                        ssl->ignoreSslErrors();
                });
        connect(ssl, &QSslSocket::encrypted, this, [this, ssl]() {
            if (!m_options.pin.isEmpty()) {
                QString expected = m_options.pin;
                expected.remove(QLatin1Char(':'));
                const QString actual =
                    digestOf(ssl->peerCertificate().digest(QCryptographicHash::Sha256));
                if (actual.compare(expected, Qt::CaseInsensitive) != 0) {
                    scheduleReconnect(QStringLiteral("MQTT 证书指纹不匹配"));
                    return;
                }
            }
            onSocketConnected();
        });
        connect(ssl, &QSslSocket::readyRead, this, &CloudMqttClient::onReadyRead);
        connect(ssl, &QSslSocket::disconnected, this, &CloudMqttClient::onSocketClosed);
        ssl->connectToHostEncrypted(m_options.host, m_options.port);
        m_socket = ssl;
    } else {
        auto *socket = new QTcpSocket(this);
        connect(socket, &QTcpSocket::connected, this, &CloudMqttClient::onSocketConnected);
        connect(socket, &QTcpSocket::readyRead, this, &CloudMqttClient::onReadyRead);
        connect(socket, &QTcpSocket::disconnected, this, &CloudMqttClient::onSocketClosed);
        socket->connectToHost(m_options.host, m_options.port);
        m_socket = socket;
    }

    // 建连超时：到点仍未收到 CONNACK 就放弃本次连接
    const int timeoutMs = qMax(1000, m_options.connectTimeoutMs);
    QTimer::singleShot(timeoutMs, this, [this]() {
        if (!m_socket || m_connected || m_state != QLatin1String("connecting"))
            return;
        scheduleReconnect(QStringLiteral("MQTT 建连超时（%1 ms）").arg(m_options.connectTimeoutMs));
    });
}

void CloudMqttClient::onSocketConnected()
{
    m_lastRxMs = QDateTime::currentMSecsSinceEpoch();
    sendConnect();
}

void CloudMqttClient::sendConnect()
{
    QByteArray body;
    body += encodeString(QByteArrayLiteral("MQTT"));
    body.append(static_cast<char>(4)); // 协议级别 3.1.1

    quint8 flags = 0;
    if (m_options.cleanSession)
        flags |= 0x02;
    if (!m_options.username.isEmpty())
        flags |= 0x80;
    if (!m_options.password.isEmpty())
        flags |= 0x40;
    body.append(static_cast<char>(flags));

    const int keepAlive = qMax(5, m_options.keepAliveSecs);
    body.append(static_cast<char>((keepAlive >> 8) & 0xFF));
    body.append(static_cast<char>(keepAlive & 0xFF));

    body += encodeString(m_clientId);
    if (!m_options.username.isEmpty())
        body += encodeString(m_options.username.toUtf8());
    if (!m_options.password.isEmpty())
        body += encodeString(m_options.password.toUtf8());

    sendPacket(0x10, body);
}

void CloudMqttClient::subscribe()
{
    // 内置探测订阅 + 业务扩展订阅（文件分发等），CONNACK 后统一发送
    sendSubscribe(m_probeTopic);
    for (const QString &filter : m_extraFilters)
        sendSubscribe(filter);
}

void CloudMqttClient::sendSubscribe(const QString &filter)
{
    if (filter.isEmpty())
        return;
    QByteArray body;
    const quint16 packetId = nextPacketId();
    body.append(static_cast<char>((packetId >> 8) & 0xFF));
    body.append(static_cast<char>(packetId & 0xFF));
    body += encodeString(filter.toUtf8());
    body.append(static_cast<char>(qBound(0, m_options.qos, 1)));
    sendPacket(0x82, body);
}

bool CloudMqttClient::subscribeFilter(const QString &filter)
{
    const QString trimmed = filter.trimmed();
    if (trimmed.isEmpty())
        return false;
    if (m_extraFilters.contains(trimmed))
        return true;
    m_extraFilters.append(trimmed);
    if (m_connected)
        sendSubscribe(trimmed);
    return true;
}

bool CloudMqttClient::topicMatchesAnyFilter(const QString &topic) const
{
    for (const QString &filter : m_extraFilters) {
        if (topicMatchesFilter(topic, filter))
            return true;
    }
    return false;
}

void CloudMqttClient::publishJson(const QString &topic, const QJsonObject &payload, bool retain)
{
    QString error;
    const QByteArray data = QJsonDocument(payload).toJson(QJsonDocument::Compact);
    if (!publish(topic, data, retain, &error))
        Log::warn(mqttScope(m_options.sn),
                  QStringLiteral("[CLOUD-MQTT] %1（主题 %2）").arg(error, topic));
}

bool CloudMqttClient::publish(const QString &topic, const QByteArray &payload, bool retain,
                             QString *error)
{
    return publish(topic, payload, retain, m_options.qos, error);
}

bool CloudMqttClient::publish(const QString &topic, const QByteArray &payload, bool retain, int qos,
                             QString *error)
{
    qos = qBound(0, qos, 1);
    // 1) 数据负荷限制：单条消息超过阈值直接拒绝，避免把 broker 打爆
    if (payload.size() > m_options.maxPayloadBytes) {
        ++m_dropped;
        const QString message =
            QStringLiteral("MQTT 消息负荷超限：%1 字节 > 上限 %2 字节")
                .arg(payload.size())
                .arg(m_options.maxPayloadBytes);
        Log::warn(mqttScope(m_options.sn),
                  QStringLiteral("[CLOUD-MQTT] %1（主题 %2）").arg(message, topic));
        if (error)
            *error = message;
        return false;
    }
    if (!m_connected || !m_socket) {
        if (error)
            *error = QStringLiteral("MQTT 通道未连接，消息未发送");
        return false;
    }

    // 2) 发送频率限制：不足最小间隔就进入缓存队列
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    const qint64 interval = qMax(0, m_options.minPublishIntervalMs);
    if (m_queue.isEmpty() && (m_lastPublishMs == 0 || now - m_lastPublishMs >= interval)) {
        sendPublishNow(topic, payload, retain, qos);
        m_lastPublishMs = now;
        return true;
    }

    if (m_queue.size() >= qMax(1, m_options.maxQueuedMessages)) {
        ++m_dropped;
        const QString message =
            QStringLiteral("MQTT 发送队列已满（上限 %1 条），消息被丢弃")
                .arg(m_options.maxQueuedMessages);
        Log::warn(mqttScope(m_options.sn),
                  QStringLiteral("[CLOUD-MQTT] %1（主题 %2）").arg(message, topic));
        if (error)
            *error = message;
        return false;
    }

    PendingPublish item;
    item.topic = topic;
    item.payload = payload;
    item.retain = retain;
    item.qos = qos;
    m_queue.enqueue(item);
    ++m_throttled;
    // 埋点：限流首次触发与每 20 条打一次，避免高频消息把日志刷爆
    if (m_throttled == 1 || m_throttled % 20 == 0) {
        Log::info(mqttScope(m_options.sn),
                  QStringLiteral("[CLOUD-MQTT] 触发发送限流（最小间隔 %1 ms），已缓存 %2 条，累计 %3 条")
                      .arg(interval)
                      .arg(m_queue.size())
                      .arg(m_throttled));
    }
    scheduleFlush();
    return true;
}

void CloudMqttClient::sendPublishNow(const QString &topic, const QByteArray &payload, bool retain,
                                    int qos)
{
    qos = qBound(0, qos, 1);
    QByteArray body;
    body += encodeString(topic.toUtf8());
    if (qos > 0) {
        const quint16 packetId = nextPacketId();
        body.append(static_cast<char>((packetId >> 8) & 0xFF));
        body.append(static_cast<char>(packetId & 0xFF));
        m_pendingAcks.insert(packetId, QDateTime::currentMSecsSinceEpoch());
    }
    body.append(payload);

    quint8 header = static_cast<quint8>(0x30 | (qos << 1));
    if (retain)
        header |= 0x01;
    sendPacket(header, body);
}

void CloudMqttClient::scheduleFlush()
{
    if (!m_flushTimer || m_queue.isEmpty() || !m_connected)
        return;
    const qint64 interval = qMax(0, m_options.minPublishIntervalMs);
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    const qint64 due = m_lastPublishMs == 0 ? 0 : m_lastPublishMs + interval - now;
    m_flushTimer->start(static_cast<int>(qMax<qint64>(1, due)));
}

void CloudMqttClient::flushQueue()
{
    if (!m_connected || !m_socket || m_queue.isEmpty())
        return;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    const qint64 interval = qMax(0, m_options.minPublishIntervalMs);
    if (m_lastPublishMs != 0 && now - m_lastPublishMs < interval) {
        scheduleFlush();
        return;
    }
    const PendingPublish item = m_queue.dequeue();
    sendPublishNow(item.topic, item.payload, item.retain, item.qos);
    m_lastPublishMs = now;
    if (!m_queue.isEmpty())
        scheduleFlush();
}

void CloudMqttClient::clearQueue(const QString &reason)
{
    if (m_queue.isEmpty())
        return;
    const int dropped = m_queue.size();
    m_dropped += dropped;
    m_queue.clear();
    Log::warn(mqttScope(m_options.sn),
              QStringLiteral("[CLOUD-MQTT] 清空发送队列：%1 条未发送（%2）").arg(dropped).arg(reason));
}

void CloudMqttClient::publishStatus()
{
    if (!m_connected)
        return;
    QJsonObject object;
    object.insert(QStringLiteral("sn"), m_options.sn);
    object.insert(QStringLiteral("name"), m_options.name);
    object.insert(QStringLiteral("ver"), m_options.version);
    // 每个节点都同时具备 tcp 与 mqtt 两种连接能力，此处固定上报两条协议
    object.insert(QStringLiteral("protocols"), QJsonArray{QStringLiteral("tcp"),
                                                          QStringLiteral("mqtt")});
    object.insert(QStringLiteral("tcpConnected"), m_tcpConnected);
    object.insert(QStringLiteral("mqttConnected"), m_connected);
    object.insert(QStringLiteral("ts"), static_cast<double>(QDateTime::currentMSecsSinceEpoch()));
    publishJson(m_statusTopic, object, true);
}

void CloudMqttClient::sendPacket(quint8 header, const QByteArray &body)
{
    if (!m_socket || m_socket->state() != QAbstractSocket::ConnectedState)
        return;
    QByteArray packet;
    packet.append(static_cast<char>(header));
    packet += encodeRemaining(body.size());
    packet += body;
    m_socket->write(packet);
    m_socket->flush();
}

void CloudMqttClient::onReadyRead()
{
    if (!m_socket)
        return;
    m_rx += m_socket->readAll();
    m_lastRxMs = QDateTime::currentMSecsSinceEpoch();

    while (m_rx.size() >= 2) {
        const quint8 header = static_cast<quint8>(m_rx.at(0));
        int multiplier = 1;
        int remaining = 0;
        int index = 1;
        bool complete = false;
        while (index < m_rx.size() && index <= 4) {
            const quint8 digit = static_cast<quint8>(m_rx.at(index));
            remaining += (digit & 0x7F) * multiplier;
            multiplier *= 128;
            ++index;
            if ((digit & 0x80) == 0) {
                complete = true;
                break;
            }
        }
        if (!complete)
            return; // 长度字段还没收全
        if (m_rx.size() < index + remaining) {
            if (remaining > 4 * 1024 * 1024) {
                scheduleReconnect(QStringLiteral("MQTT 报文过大（%1 字节）").arg(remaining));
                return;
            }
            return; // 报文体还没收全
        }
        const QByteArray body = m_rx.mid(index, remaining);
        m_rx.remove(0, index + remaining);
        handlePacket(header, body);
    }
}

void CloudMqttClient::handlePacket(quint8 header, const QByteArray &body)
{
    const quint8 type = static_cast<quint8>(header >> 4);
    switch (type) {
    case 2: { // CONNACK
        if (body.size() < 2)
            return;
        const quint8 code = static_cast<quint8>(body.at(1));
        if (code != 0) {
            scheduleReconnect(QStringLiteral("MQTT 连接被拒绝（返回码 %1）").arg(code));
            return;
        }
        m_connected = true;
        m_state = QStringLiteral("connected");
        m_lastError.clear();
        m_reconnects = 0;
        m_backoffMs = 0;
        m_lastRxMs = QDateTime::currentMSecsSinceEpoch();
        if (m_keepAlive)
            m_keepAlive->start();
        if (m_status)
            m_status->start();
        subscribe();
        publishStatus();
        Log::info(mqttScope(m_options.sn),
                  QStringLiteral("[CLOUD-MQTT] 已连接，状态主题 %1").arg(m_statusTopic));
        emit changed();
        break;
    }
    case 3: // PUBLISH
        handlePublish(header, body);
        break;
    case 4: { // PUBACK
        if (body.size() >= 2) {
            const quint16 packetId = static_cast<quint16>((static_cast<quint8>(body.at(0)) << 8)
                                                          | static_cast<quint8>(body.at(1)));
            m_pendingAcks.remove(packetId);
        }
        break;
    }
    case 9: // SUBACK
        break;
    case 13: // PINGRESP
        break;
    default:
        break;
    }
}

void CloudMqttClient::handlePublish(quint8 header, const QByteArray &body)
{
    const int qos = (header >> 1) & 0x03;
    int pos = 0;
    QString topic;
    if (!readString(body, &pos, &topic))
        return;

    quint16 packetId = 0;
    if (qos > 0) {
        if (pos + 2 > body.size())
            return;
        packetId = static_cast<quint16>((static_cast<quint8>(body.at(pos)) << 8)
                                        | static_cast<quint8>(body.at(pos + 1)));
        pos += 2;
        QByteArray ack;
        ack.append(static_cast<char>((packetId >> 8) & 0xFF));
        ack.append(static_cast<char>(packetId & 0xFF));
        sendPacket(0x40, ack);
    }

    const QByteArray payload = body.mid(pos);
    // 业务扩展订阅（如 fsdist/v1/#）：交给上层处理；内置探测主题仍走本地应答
    if (topicMatchesAnyFilter(topic)) {
        emit messageReceived(topic, payload);
        if (topic != m_probeTopic)
            return;
    } else if (topic != m_probeTopic) {
        return;
    }

    // 探测通道：收到 probe 即回一条带本节点身份与双协议状态的应答
    QJsonObject reply;
    reply.insert(QStringLiteral("sn"), m_options.sn);
    reply.insert(QStringLiteral("name"), m_options.name);
    reply.insert(QStringLiteral("protocols"),
                 QJsonArray{QStringLiteral("tcp"), QStringLiteral("mqtt")});
    reply.insert(QStringLiteral("tcpConnected"), m_tcpConnected);
    reply.insert(QStringLiteral("mqttConnected"), m_connected);
    reply.insert(QStringLiteral("echo"), QString::fromUtf8(payload.left(512)));
    reply.insert(QStringLiteral("ts"), static_cast<double>(QDateTime::currentMSecsSinceEpoch()));
    publishJson(m_replyTopic, reply, false);
}

void CloudMqttClient::onSocketClosed()
{
    if (m_stopping)
        return;
    scheduleReconnect(QStringLiteral("MQTT 连接已断开"));
}

void CloudMqttClient::scheduleReconnect(const QString &reason)
{
    if (m_stopping)
        return;
    m_connected = false;
    m_state = QStringLiteral("reconnecting");
    m_lastError = reason;
    if (m_keepAlive)
        m_keepAlive->stop();
    if (m_status)
        m_status->stop();
    if (m_socket) {
        m_socket->disconnect(this);
        m_socket->abort();
        m_socket->deleteLater();
        m_socket = nullptr;
    }
    m_rx.clear();
    m_pendingAcks.clear();
    if (m_flushTimer)
        m_flushTimer->stop();
    clearQueue(QStringLiteral("连接断开"));
    ++m_reconnects;

    m_backoffMs = m_backoffMs <= 0 ? 1000 : qMin(m_backoffMs * 2, m_options.reconnectMaxMs);
    Log::warn(mqttScope(m_options.sn),
              QStringLiteral("[CLOUD-MQTT] %1，%2 ms 后重连").arg(reason).arg(m_backoffMs));
    if (m_reconnect)
        m_reconnect->start(m_backoffMs);
    emit changed();
}

quint16 CloudMqttClient::nextPacketId()
{
    if (++m_nextPacketId == 0)
        m_nextPacketId = 1;
    return m_nextPacketId;
}
