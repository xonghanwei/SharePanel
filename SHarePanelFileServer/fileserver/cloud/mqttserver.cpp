#include "mqttserver.h"

#include <QAbstractSocket>
#include <QDateTime>
#include <QHostAddress>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>

#include "log.h"

namespace {

QString mqttScope()
{
    return QStringLiteral("CLOUD-MQTT");
}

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

/** MQTT 主题过滤：支持 + 单层与 # 多层通配 */
bool topicMatches(const QString &filter, const QString &topic)
{
    if (filter == topic)
        return true;
    const QStringList levels = filter.split(QLatin1Char('/'));
    const QStringList parts = topic.split(QLatin1Char('/'));
    for (int i = 0; i < levels.size(); ++i) {
        if (levels.at(i) == QLatin1String("#"))
            return true;
        if (i >= parts.size())
            return false;
        if (levels.at(i) == QLatin1String("+"))
            continue;
        if (levels.at(i) != parts.at(i))
            return false;
    }
    return levels.size() == parts.size();
}

} // namespace

MqttServer::MqttServer(const Options &options, QObject *parent)
    : QObject(parent)
    , m_options(options)
{
}

MqttServer::~MqttServer()
{
    stop();
}

bool MqttServer::start(QString *error)
{
    if (m_server) {
        if (error)
            *error = QStringLiteral("MQTT 接入服务已启动");
        return false;
    }
    if (m_options.port == 0) {
        if (error)
            *error = QStringLiteral("MQTT 接入端口为 0（未启用）");
        return false;
    }

    m_server = new QTcpServer(this);
    QHostAddress address;
    if (!address.setAddress(m_options.listenAddress))
        address = QHostAddress::Any;
    if (!m_server->listen(address, m_options.port)) {
        if (error)
            *error = QStringLiteral("MQTT 接入监听失败：%1").arg(m_server->errorString());
        delete m_server;
        m_server = nullptr;
        return false;
    }
    connect(m_server, &QTcpServer::newConnection, this, &MqttServer::onNewConnection);

    m_sweep = new QTimer(this);
    m_sweep->setInterval(qMax(500, m_options.sweepIntervalMs));
    connect(m_sweep, &QTimer::timeout, this, &MqttServer::sweepSessions);
    m_sweep->start();

    Log::info(mqttScope(),
              QStringLiteral("[CLOUD-MQTT] 接入已监听 %1:%2（心跳超时 %3 秒，巡检 %4 ms，"
                             "单条负荷上限 %5 字节，并发上限 %6）")
                  .arg(m_options.listenAddress)
                  .arg(m_options.port)
                  .arg(m_options.heartbeatTimeoutSecs)
                  .arg(m_sweep->interval())
                  .arg(m_options.maxPayloadBytes)
                  .arg(m_options.maxClients));
    return true;
}

void MqttServer::stop()
{
    if (m_sweep) {
        m_sweep->stop();
        m_sweep->deleteLater();
        m_sweep = nullptr;
    }
    const QList<Session *> sessions = m_sessions;
    m_sessions.clear();
    for (Session *session : sessions) {
        if (session->socket) {
            session->socket->disconnect(this);
            session->socket->abort();
            session->socket->deleteLater();
        }
        delete session;
    }
    if (m_server) {
        m_server->close();
        m_server->deleteLater();
        m_server = nullptr;
        Log::info(mqttScope(), QStringLiteral("[CLOUD-MQTT] 接入服务已停止"));
    }
}

bool MqttServer::listening() const
{
    return m_server && m_server->isListening();
}

quint16 MqttServer::port() const
{
    return m_server ? m_server->serverPort() : 0;
}

QJsonObject MqttServer::statsJson() const
{
    QJsonObject object;
    object.insert(QStringLiteral("listening"), listening());
    object.insert(QStringLiteral("port"), static_cast<int>(port()));
    object.insert(QStringLiteral("sessions"), m_sessions.size());
    object.insert(QStringLiteral("connectedTotal"), static_cast<double>(m_connectedTotal));
    object.insert(QStringLiteral("heartbeatTimeouts"), static_cast<double>(m_timeoutTotal));
    object.insert(QStringLiteral("payloadRejected"), static_cast<double>(m_payloadRejectedTotal));
    object.insert(QStringLiteral("rejected"), static_cast<double>(m_rejectedTotal));
    object.insert(QStringLiteral("delivered"), static_cast<double>(m_deliveredTotal));
    object.insert(QStringLiteral("heartbeatTimeoutSecs"), m_options.heartbeatTimeoutSecs);
    object.insert(QStringLiteral("maxPayloadBytes"), m_options.maxPayloadBytes);
    object.insert(QStringLiteral("maxClients"), m_options.maxClients);
    return object;
}

void MqttServer::onNewConnection()
{
    while (m_server && m_server->hasPendingConnections()) {
        QTcpSocket *socket = m_server->nextPendingConnection();
        if (m_sessions.size() >= qMax(1, m_options.maxClients)) {
            ++m_rejectedTotal;
            Log::warn(mqttScope(),
                      QStringLiteral("[CLOUD-MQTT] 并发已满（上限 %1），拒绝新连接 %2")
                          .arg(m_options.maxClients)
                          .arg(socket->peerAddress().toString()));
            socket->abort();
            socket->deleteLater();
            continue;
        }
        Session *session = new Session;
        session->socket = socket;
        session->peer = socket->peerAddress().toString();
        session->connectedAtMs = QDateTime::currentMSecsSinceEpoch();
        session->lastActivityMs = session->connectedAtMs;
        m_sessions.append(session);

        connect(socket, &QTcpSocket::readyRead, this, [this, socket]() { onReadyRead(socket); });
        connect(socket, &QTcpSocket::disconnected, this, [this, socket]() { onDisconnected(socket); });
        Log::debug(mqttScope(),
                   QStringLiteral("[CLOUD-MQTT] 新连接 %1（当前会话 %2）")
                       .arg(session->peer)
                       .arg(m_sessions.size()));
    }
}

void MqttServer::onReadyRead(QTcpSocket *socket)
{
    Session *session = sessionFor(socket);
    if (!session)
        return;
    session->rx += socket->readAll();
    session->lastActivityMs = QDateTime::currentMSecsSinceEpoch();

    // 报文上限：负荷阈值之外再留一点协议头余量，防止恶意长度把内存吃满
    const int hardLimit = qMax(1024, m_options.maxPayloadBytes) + 4096;

    while (session->rx.size() >= 2) {
        const quint8 header = static_cast<quint8>(session->rx.at(0));
        int multiplier = 1;
        int remaining = 0;
        int index = 1;
        bool complete = false;
        while (index < session->rx.size() && index <= 4) {
            const quint8 digit = static_cast<quint8>(session->rx.at(index));
            remaining += (digit & 0x7F) * multiplier;
            multiplier *= 128;
            ++index;
            if ((digit & 0x80) == 0) {
                complete = true;
                break;
            }
        }
        if (!complete)
            return;
        if (remaining > hardLimit) {
            ++m_payloadRejectedTotal;
            Log::warn(mqttScope(),
                      QStringLiteral("[CLOUD-MQTT] 报文超限（%1 字节 > 上限 %2），断开 %3")
                          .arg(remaining)
                          .arg(hardLimit)
                          .arg(session->clientId.isEmpty() ? session->peer : session->clientId));
            closeSession(session, QStringLiteral("报文长度超过负荷上限"), false);
            return;
        }
        if (session->rx.size() < index + remaining)
            return;
        const QByteArray body = session->rx.mid(index, remaining);
        session->rx.remove(0, index + remaining);
        handlePacket(session, header, body);
        if (!m_sessions.contains(session))
            return; // 报文处理里已断开
    }
}

void MqttServer::onDisconnected(QTcpSocket *socket)
{
    Session *session = sessionFor(socket);
    if (!session)
        return;
    m_sessions.removeAll(session);
    Log::info(mqttScope(),
              QStringLiteral("[CLOUD-MQTT] 客户端断开：clientId=%1（会话剩余 %2）")
                  .arg(session->clientId.isEmpty() ? session->peer : session->clientId)
                  .arg(m_sessions.size()));
    delete session;
}

void MqttServer::handlePacket(Session *session, quint8 header, const QByteArray &body)
{
    const quint8 type = static_cast<quint8>(header >> 4);
    session->lastActivityMs = QDateTime::currentMSecsSinceEpoch();
    switch (type) {
    case 1: // CONNECT
        handleConnect(session, body);
        break;
    case 3: // PUBLISH
        handlePublish(session, header, body);
        break;
    case 8: // SUBSCRIBE
        handleSubscribe(session, body);
        break;
    case 12: // PINGREQ：标准心跳，回 PINGRESP
        sendPacket(session, 0xD0, QByteArray());
        Log::debug(mqttScope(),
                   QStringLiteral("[CLOUD-MQTT] 收到心跳 PINGREQ：clientId=%1")
                       .arg(session->clientId.isEmpty() ? session->peer : session->clientId));
        break;
    case 14: // DISCONNECT
        closeSession(session, QStringLiteral("客户端主动断开"), false);
        break;
    default:
        Log::warn(mqttScope(),
                  QStringLiteral("[CLOUD-MQTT] 非法报文类型 %1，断开 %2")
                      .arg(type)
                      .arg(session->peer));
        closeSession(session, QStringLiteral("非法报文"), false);
        break;
    }
}

void MqttServer::handleConnect(Session *session, const QByteArray &body)
{
    if (session->connected) {
        closeSession(session, QStringLiteral("重复 CONNECT"), false);
        return;
    }

    int pos = 0;
    QString protocolName;
    if (!readString(body, &pos, &protocolName) || protocolName != QLatin1String("MQTT")) {
        closeSession(session, QStringLiteral("协议名非法"), false);
        return;
    }
    if (pos + 4 > body.size()) {
        closeSession(session, QStringLiteral("CONNECT 报文不完整"), false);
        return;
    }
    const quint8 level = static_cast<quint8>(body.at(pos));
    const quint8 flags = static_cast<quint8>(body.at(pos + 1));
    const int keepAlive = (static_cast<quint8>(body.at(pos + 2)) << 8)
                          | static_cast<quint8>(body.at(pos + 3));
    pos += 4;

    QString clientId;
    if (!readString(body, &pos, &clientId))
        clientId.clear();
    QString username;
    QString password;
    if (flags & 0x80)
        readString(body, &pos, &username);
    if (flags & 0x40)
        readString(body, &pos, &password);

    Q_UNUSED(level)

    if (!m_options.allowAnonymous()
        && (username != m_options.username || password != m_options.password)) {
        ++m_rejectedTotal;
        Log::warn(mqttScope(),
                  QStringLiteral("[CLOUD-MQTT] 鉴权失败：clientId=%1，来源 %2")
                      .arg(clientId.isEmpty() ? QStringLiteral("-") : clientId)
                      .arg(session->peer));
        sendPacket(session, 0x20, QByteArray::fromHex("0004")); // 返回码 4：用户名或密码错误
        closeSession(session, QStringLiteral("鉴权失败"), false);
        return;
    }

    session->clientId = clientId.isEmpty()
                            ? QStringLiteral("anon-%1").arg(session->peer)
                            : clientId;
    session->connected = true;
    session->lastActivityMs = QDateTime::currentMSecsSinceEpoch();
    ++m_connectedTotal;

    sendPacket(session, 0x20, QByteArray::fromHex("0000")); // CONNACK 成功
    Log::info(mqttScope(),
              QStringLiteral("[CLOUD-MQTT] 客户端已连接：clientId=%1，来源 %2，keepalive=%3 秒")
                  .arg(session->clientId, session->peer)
                  .arg(keepAlive));
}

void MqttServer::handleSubscribe(Session *session, const QByteArray &body)
{
    if (!session->connected) {
        closeSession(session, QStringLiteral("未完成 CONNECT 即订阅"), false);
        return;
    }
    if (body.size() < 2)
        return;
    const quint16 packetId = static_cast<quint16>((static_cast<quint8>(body.at(0)) << 8)
                                                  | static_cast<quint8>(body.at(1)));
    int pos = 2;
    QByteArray granted;
    while (pos < body.size()) {
        QString filter;
        if (!readString(body, &pos, &filter))
            break;
        if (pos >= body.size())
            break;
        const quint8 qos = static_cast<quint8>(body.at(pos));
        pos += 1;
        if (!session->subscriptions.contains(filter))
            session->subscriptions.append(filter);
        granted.append(static_cast<char>(qBound<quint8>(0, qos, 1)));
    }

    QByteArray ack;
    ack.append(static_cast<char>((packetId >> 8) & 0xFF));
    ack.append(static_cast<char>(packetId & 0xFF));
    ack.append(granted);
    sendPacket(session, 0x90, ack);
    Log::debug(mqttScope(),
               QStringLiteral("[CLOUD-MQTT] clientId=%1 订阅 %2 条主题")
                   .arg(session->clientId)
                   .arg(granted.size()));
}

void MqttServer::handlePublish(Session *session, quint8 header, const QByteArray &body)
{
    if (!session->connected) {
        closeSession(session, QStringLiteral("未完成 CONNECT 即发布"), false);
        return;
    }
    const int qos = (header >> 1) & 0x03;
    int pos = 0;
    QString topic;
    if (!readString(body, &pos, &topic)) {
        closeSession(session, QStringLiteral("PUBLISH 主题非法"), false);
        return;
    }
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
        sendPacket(session, 0x40, ack);
    }

    const QByteArray payload = body.mid(pos);
    if (payload.size() > m_options.maxPayloadBytes) {
        ++m_payloadRejectedTotal;
        Log::warn(mqttScope(),
                  QStringLiteral("[CLOUD-MQTT] 消息负荷超限：clientId=%1，%2 字节 > 上限 %3，断开连接")
                      .arg(session->clientId)
                      .arg(payload.size())
                      .arg(m_options.maxPayloadBytes));
        closeSession(session, QStringLiteral("消息负荷超限"), false);
        return;
    }

    ++session->publishCount;
    session->lastActivityMs = QDateTime::currentMSecsSinceEpoch();
    const bool retain = (header & 0x01) != 0;
    const int receivers = deliver(topic, payload);
    Q_UNUSED(retain)
    Log::debug(mqttScope(),
               QStringLiteral("[CLOUD-MQTT] 转发消息：主题 %1，%2 字节，%3 个订阅者")
                   .arg(topic)
                   .arg(payload.size())
                   .arg(receivers));
}

void MqttServer::sendPacket(Session *session, quint8 header, const QByteArray &body)
{
    if (!session || !session->socket)
        return;
    if (session->socket->state() != QAbstractSocket::ConnectedState)
        return;
    QByteArray packet;
    packet.append(static_cast<char>(header));
    packet += encodeRemaining(body.size());
    packet += body;
    session->socket->write(packet);
    session->socket->flush();
}

int MqttServer::deliver(const QString &topic, const QByteArray &payload)
{
    int receivers = 0;
    for (Session *session : m_sessions) {
        if (!session->connected)
            continue;
        bool matched = false;
        for (const QString &filter : session->subscriptions) {
            if (topicMatches(filter, topic)) {
                matched = true;
                break;
            }
        }
        if (!matched)
            continue;
        QByteArray body;
        body += encodeString(topic.toUtf8());
        body.append(payload);
        sendPacket(session, 0x30, body);
        ++receivers;
    }
    m_deliveredTotal += receivers;
    return receivers;
}

void MqttServer::sweepSessions()
{
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    const qint64 timeoutMs = static_cast<qint64>(qMax(1, m_options.heartbeatTimeoutSecs)) * 1000;

    QList<Session *> expired;
    for (Session *session : m_sessions) {
        const qint64 reference = session->connected ? session->lastActivityMs
                                                    : session->connectedAtMs;
        if (now - reference > timeoutMs)
            expired.append(session);
    }
    for (Session *session : expired) {
        const QString clientId =
            session->clientId.isEmpty() ? session->peer : session->clientId;
        const qint64 idle = now - (session->connected ? session->lastActivityMs
                                                      : session->connectedAtMs);
        Log::warn(mqttScope(),
                  QStringLiteral("[CLOUD-MQTT] 心跳/活动超时：clientId=%1，%2 ms 未收到有效报文"
                                 "（阈值 %3 秒），主动断开并清理会话")
                      .arg(clientId)
                      .arg(idle)
                      .arg(m_options.heartbeatTimeoutSecs));
        closeSession(session, QStringLiteral("心跳/活动超时"), true);
    }
}

void MqttServer::closeSession(Session *session, const QString &reason, bool timeout)
{
    if (!session)
        return;
    const bool known = m_sessions.removeAll(session) > 0;
    if (!known) {
        delete session;
        return;
    }
    if (timeout)
        ++m_timeoutTotal; // 心跳/活动超时计数（运维指标 heartbeatTimeouts）
    const QString clientId = session->clientId.isEmpty() ? session->peer : session->clientId;
    if (!timeout) {
        Log::info(mqttScope(),
                  QStringLiteral("[CLOUD-MQTT] 关闭会话：clientId=%1（%2）").arg(clientId, reason));
    }

    QTcpSocket *socket = session->socket;
    if (socket && session->connected)
        sendPacket(session, 0xE0, QByteArray()); // 标准 DISCONNECT
    session->socket = nullptr;
    if (socket) {
        socket->disconnect(this);
        socket->flush();
        socket->disconnectFromHost();
        if (socket->state() != QAbstractSocket::UnconnectedState)
            socket->abort();
        socket->deleteLater();
    }
    delete session;
}

MqttServer::Session *MqttServer::sessionFor(QTcpSocket *socket) const
{
    for (Session *session : m_sessions) {
        if (session->socket == socket)
            return session;
    }
    return nullptr;
}
