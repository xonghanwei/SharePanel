// P28 云端侧单元测试：MQTT 接入服务（心跳校验、会话清理、负荷与并发保护）
// 以及云端运行参数（CloudConfig）的默认值与命令行解析。
//
// 与 p28unittest.cpp（节点侧）配合，覆盖"云服务器连接功能"的两端：
//   节点侧：cloudoptions / clioptions / cloudlink / cloudmqttclient
//   云端侧：cloudconfig / mqttserver
#include <QCoreApplication>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QHostAddress>
#include <QJsonObject>
#include <QStringList>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTextStream>
#include <QThread>

#include <functional>

#include "cloudconfig.h"
#include "mqttserver.h"

#include <cstdio>

namespace {

int g_checks = 0;
int g_failures = 0;

void report(bool ok, const QString &name, const QString &detail = QString())
{
    ++g_checks;
    if (ok) {
        QTextStream(stdout) << "  PASS  " << name << "\n";
        return;
    }
    ++g_failures;
    QTextStream(stdout) << "  FAIL  " << name;
    if (!detail.isEmpty())
        QTextStream(stdout) << "  (" << detail << ")";
    QTextStream(stdout) << "\n";
}

#define CHECK(cond) report((cond), QStringLiteral(#cond))
#define CHECK_MSG(cond, detail) report((cond), QStringLiteral(#cond), (detail))

void section(const QString &name)
{
    QTextStream(stdout) << "\n[" << name << "]\n";
}

/** 事件循环驱动的等待（服务端与客户端同线程，必须持续 processEvents） */
bool waitFor(const std::function<bool()> &predicate, int timeoutMs)
{
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < timeoutMs) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        if (predicate())
            return true;
        QThread::msleep(5);
    }
    return predicate();
}

/** 探测一个空闲端口（MqttServer 不接受 0 端口，只能先探测再固定传入） */
quint16 freePort()
{
    QTcpServer probe;
    if (!probe.listen(QHostAddress::LocalHost, 0))
        return 0;
    const quint16 port = probe.serverPort();
    probe.close();
    return port;
}

// ---------------------------------------------------------------- MQTT 编解码

struct MqttPacket {
    quint8 header = 0;
    QByteArray body;
};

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

QByteArray mqttString(const QString &text)
{
    const QByteArray raw = text.toUtf8();
    QByteArray out;
    out.append(static_cast<char>((raw.size() >> 8) & 0xFF));
    out.append(static_cast<char>(raw.size() & 0xFF));
    out.append(raw);
    return out;
}

QByteArray mqttPacket(quint8 header, const QByteArray &body)
{
    QByteArray packet;
    packet.append(static_cast<char>(header));
    packet += encodeRemaining(body.size());
    packet += body;
    return packet;
}

QByteArray connectPacket(const QString &clientId, int keepAliveSecs = 30,
                         const QString &username = QString(),
                         const QString &password = QString())
{
    QByteArray body = mqttString(QStringLiteral("MQTT"));
    quint8 flags = 0x02; // clean session
    if (!username.isEmpty())
        flags |= 0x80;
    if (!password.isEmpty())
        flags |= 0x40;
    body.append(static_cast<char>(4)); // 协议级别 3.1.1
    body.append(static_cast<char>(flags));
    body.append(static_cast<char>((keepAliveSecs >> 8) & 0xFF));
    body.append(static_cast<char>(keepAliveSecs & 0xFF));
    body += mqttString(clientId);
    if (!username.isEmpty())
        body += mqttString(username);
    if (!password.isEmpty())
        body += mqttString(password);
    return mqttPacket(0x10, body);
}

QByteArray subscribePacket(quint16 packetId, const QStringList &filters)
{
    QByteArray body;
    body.append(static_cast<char>((packetId >> 8) & 0xFF));
    body.append(static_cast<char>(packetId & 0xFF));
    for (const QString &filter : filters) {
        body += mqttString(filter);
        body.append(static_cast<char>(1)); // 请求 QoS1
    }
    return mqttPacket(0x82, body);
}

QByteArray publishPacket(const QString &topic, const QByteArray &payload, int qos = 0,
                         quint16 packetId = 0)
{
    QByteArray body = mqttString(topic);
    if (qos > 0) {
        body.append(static_cast<char>((packetId >> 8) & 0xFF));
        body.append(static_cast<char>(packetId & 0xFF));
    }
    body.append(payload);
    return mqttPacket(static_cast<quint8>(0x30 | ((qos & 0x03) << 1)), body);
}

QByteArray pingReqPacket()
{
    return mqttPacket(0xC0, QByteArray());
}

bool readPacket(QTcpSocket &socket, QByteArray *buffer, MqttPacket *packet, int timeoutMs)
{
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < timeoutMs) {
        if (buffer->size() >= 2) {
            int multiplier = 1;
            int remaining = 0;
            int index = 1;
            bool complete = false;
            while (index < buffer->size() && index <= 4) {
                const quint8 digit = static_cast<quint8>(buffer->at(index));
                remaining += (digit & 0x7F) * multiplier;
                multiplier *= 128;
                ++index;
                if ((digit & 0x80) == 0) {
                    complete = true;
                    break;
                }
            }
            if (complete && buffer->size() >= index + remaining) {
                packet->header = static_cast<quint8>(buffer->at(0));
                packet->body = buffer->mid(index, remaining);
                buffer->remove(0, index + remaining);
                return true;
            }
        }
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        if (socket.bytesAvailable() <= 0)
            socket.waitForReadyRead(20);
        *buffer += socket.readAll();
    }
    return false;
}

/** 建一条到测试服务端的连接；失败返回 nullptr */
QTcpSocket *openSocket(quint16 port, int timeoutMs = 5000)
{
    QTcpSocket *socket = new QTcpSocket;
    socket->connectToHost(QHostAddress::LocalHost, port);
    if (!waitFor([&]() { return socket->state() == QAbstractSocket::ConnectedState; },
                 timeoutMs)) {
        delete socket;
        return nullptr;
    }
    return socket;
}

/** 完成 CONNECT 握手；成功返回 true（此时已收到 CONNACK） */
bool handshake(QTcpSocket &socket, QByteArray *buffer, const QString &clientId,
               quint8 *connAckCode = nullptr)
{
    socket.write(connectPacket(clientId));
    socket.flush();
    MqttPacket packet;
    if (!readPacket(socket, buffer, &packet, 5000))
        return false;
    if (packet.header != 0x20 || packet.body.size() < 2)
        return false;
    if (connAckCode)
        *connAckCode = static_cast<quint8>(packet.body.at(1));
    return true;
}

int statsInt(const MqttServer &server, const char *key)
{
    return server.statsJson().value(QLatin1String(key)).toInt();
}

// ---------------------------------------------------------------- 用例

void testCloudConfigDefaults()
{
    section(QStringLiteral("云端运行参数默认值"));

    const CloudConfig config = parseCloudOptions(QStringList());
    CHECK_MSG(config.error.isEmpty(), config.error);
    CHECK(config.tunnelPort == 9700);
    CHECK(config.spoolPort == 9701);
    CHECK(config.adminPort == 0); // 纯中继：管理面默认不监听
    CHECK(!config.presence);
    CHECK(!config.allowPlaintext);
    // MQTT 接入默认关闭，保持纯中继形态
    CHECK(config.mqttPort == 0);
    CHECK(config.mqttHeartbeatSecs == 30);
    CHECK(config.mqttSweepMs == 2000);
    CHECK(config.mqttMaxPayload == 65536);
    CHECK(config.mqttMaxClients == 256);
    CHECK(config.mqttUser.isEmpty());
    CHECK(config.mqttPassword.isEmpty());
}

void testCloudConfigMqttArgs()
{
    section(QStringLiteral("云端 MQTT 参数解析"));

    // parseCloudOptions 与 QCoreApplication::arguments() 同构：第 0 项是程序名，需占位
    const QString program = QStringLiteral("FileServerCloud");
    const CloudConfig config = parseCloudOptions(
        {program, QStringLiteral("--data-dir"), QStringLiteral("D:/tmp/cloud"),
         QStringLiteral("--mqtt-port"), QStringLiteral("12883"),
         QStringLiteral("--mqtt-heartbeat"), QStringLiteral("5"),
         QStringLiteral("--mqtt-sweep"), QStringLiteral("400"),
         QStringLiteral("--mqtt-max-payload"), QStringLiteral("2MB"),
         QStringLiteral("--mqtt-max-clients"), QStringLiteral("8"),
         QStringLiteral("--mqtt-user"), QStringLiteral("relay"),
         QStringLiteral("--mqtt-password"), QStringLiteral("secret")});
    CHECK_MSG(config.error.isEmpty(), config.error);
    CHECK(config.mqttPort == 12883);
    CHECK(config.mqttHeartbeatSecs == 5);
    CHECK(config.mqttSweepMs == 400);
    CHECK(config.mqttMaxPayload == 2LL * 1024 * 1024);
    CHECK(config.mqttMaxClients == 8);
    CHECK(config.mqttUser == QStringLiteral("relay"));
    CHECK(config.mqttPassword == QStringLiteral("secret"));

    // KB 单位与 "=" 形式
    const CloudConfig sized = parseCloudOptions(
        {program, QStringLiteral("--mqtt-max-payload=1KB"), QStringLiteral("--mqtt-sweep=600")});
    CHECK_MSG(sized.error.isEmpty(), sized.error);
    CHECK(sized.mqttMaxPayload == 1024);
    CHECK(sized.mqttSweepMs == 600);
}

void testCloudConfigInvalid()
{
    section(QStringLiteral("云端 MQTT 参数非法值"));

    struct Case {
        QStringList args;
        const char *keyword;
    };
    const QList<Case> cases = {
        {{QStringLiteral("--mqtt-port"), QStringLiteral("abc")}, "--mqtt-port"},
        {{QStringLiteral("--mqtt-port")}, "--mqtt-port"},
        {{QStringLiteral("--mqtt-heartbeat"), QStringLiteral("0")}, "--mqtt-heartbeat"},
        {{QStringLiteral("--mqtt-sweep"), QStringLiteral("100")}, "--mqtt-sweep"},
        {{QStringLiteral("--mqtt-max-payload"), QStringLiteral("100")}, "--mqtt-max-payload"},
        {{QStringLiteral("--mqtt-max-payload"), QStringLiteral("abc")}, "--mqtt-max-payload"},
        {{QStringLiteral("--mqtt-max-clients"), QStringLiteral("0")}, "--mqtt-max-clients"},
    };
    for (const Case &item : cases) {
        QStringList args = item.args;
        args.prepend(QStringLiteral("FileServerCloud")); // 第 0 项为程序名
        const CloudConfig config = parseCloudOptions(args);
        CHECK_MSG(!config.error.isEmpty(), QString::fromLatin1(item.keyword));
        CHECK_MSG(config.error.contains(QString::fromLatin1(item.keyword)), config.error);
    }
}

void testMqttServerLifecycle()
{
    section(QStringLiteral("MqttServer 生命周期与统计"));

    MqttServer::Options disabled;
    disabled.port = 0; // 默认关闭
    MqttServer offServer(disabled);
    QString error;
    CHECK(!offServer.start(&error));
    CHECK_MSG(error.contains(QStringLiteral("未启用")), error);
    CHECK(!offServer.listening());
    CHECK(offServer.port() == 0);

    MqttServer::Options options;
    options.port = freePort();
    options.heartbeatTimeoutSecs = 3;
    options.sweepIntervalMs = 500;
    options.maxPayloadBytes = 4096;
    options.maxClients = 4;
    CHECK(options.port != 0);
    MqttServer server(options);
    error.clear();
    CHECK_MSG(server.start(&error), error);
    CHECK(server.listening());
    CHECK(server.port() == options.port);

    const QJsonObject stats = server.statsJson();
    CHECK(stats.value(QStringLiteral("listening")).toBool());
    CHECK(stats.value(QStringLiteral("sessions")).toInt() == 0);
    CHECK(stats.value(QStringLiteral("heartbeatTimeoutSecs")).toInt() == 3);
    CHECK(stats.value(QStringLiteral("maxPayloadBytes")).toInt() == 4096);
    CHECK(stats.value(QStringLiteral("maxClients")).toInt() == 4);
    CHECK(stats.value(QStringLiteral("heartbeatTimeouts")).toInt() == 0);

    // 重复启动必须失败且给出可读原因
    CHECK(!server.start(&error));

    server.stop();
    CHECK(!server.listening());
    CHECK(server.port() == 0);
}

void testMqttHandshakeAndPing()
{
    section(QStringLiteral("CONNECT/SUBSCRIBE/PINGREQ 握手"));

    MqttServer::Options options;
    options.port = freePort();
    options.heartbeatTimeoutSecs = 10;
    options.sweepIntervalMs = 500;
    MqttServer server(options);
    QString error;
    CHECK_MSG(server.start(&error), error);

    QTcpSocket *socket = openSocket(server.port());
    CHECK(socket != nullptr);
    if (!socket) {
        server.stop();
        return;
    }

    QByteArray buffer;
    quint8 connAckCode = 0xFF;
    CHECK_MSG(handshake(*socket, &buffer, QStringLiteral("unit-cloud-a"), &connAckCode),
              QStringLiteral("未收到 CONNACK"));
    CHECK(connAckCode == 0x00); // 匿名接入允许
    CHECK(statsInt(server, "sessions") == 1);
    CHECK(statsInt(server, "connectedTotal") == 1);

    // 订阅：SUBACK 回显 packetId 与授予 QoS
    socket->write(subscribePacket(7, {QStringLiteral("fsrelay/nodes/+/status")}));
    socket->flush();
    MqttPacket packet;
    CHECK(readPacket(*socket, &buffer, &packet, 5000));
    CHECK(packet.header == 0x90);
    CHECK(packet.body.size() == 3);
    if (packet.body.size() == 3) {
        CHECK(static_cast<quint8>(packet.body.at(0)) == 0);
        CHECK(static_cast<quint8>(packet.body.at(1)) == 7);
        CHECK(static_cast<quint8>(packet.body.at(2)) == 1);
    }

    // 标准心跳：PINGREQ -> PINGRESP
    socket->write(pingReqPacket());
    socket->flush();
    CHECK(readPacket(*socket, &buffer, &packet, 5000));
    CHECK(packet.header == 0xD0);
    CHECK(packet.body.isEmpty());

    // 主动 DISCONNECT：会话被清理
    socket->write(mqttPacket(0xE0, QByteArray()));
    socket->flush();
    CHECK(waitFor([&]() { return statsInt(server, "sessions") == 0; }, 3000));
    CHECK(statsInt(server, "heartbeatTimeouts") == 0);

    socket->disconnectFromHost();
    delete socket;
    server.stop();
}

void testMqttForward()
{
    section(QStringLiteral("主题转发与计量"));

    MqttServer::Options options;
    options.port = freePort();
    options.heartbeatTimeoutSecs = 10;
    MqttServer server(options);
    QString error;
    CHECK_MSG(server.start(&error), error);

    QTcpSocket *subscriber = openSocket(server.port());
    QTcpSocket *publisher = openSocket(server.port());
    CHECK(subscriber != nullptr);
    CHECK(publisher != nullptr);
    if (!subscriber || !publisher) {
        delete subscriber;
        delete publisher;
        server.stop();
        return;
    }

    QByteArray subBuffer;
    QByteArray pubBuffer;
    CHECK(handshake(*subscriber, &subBuffer, QStringLiteral("unit-sub")));
    CHECK(handshake(*publisher, &pubBuffer, QStringLiteral("unit-pub")));
    CHECK(statsInt(server, "sessions") == 2);

    subscriber->write(subscribePacket(1, {QStringLiteral("fsrelay/nodes/+/status")}));
    subscriber->flush();
    MqttPacket packet;
    CHECK(readPacket(*subscriber, &subBuffer, &packet, 5000));
    CHECK(packet.header == 0x90);

    // QoS0 发布：订阅者收到同主题同负载
    const QByteArray payload = QByteArrayLiteral("{\"mqttConnected\":true}");
    publisher->write(publishPacket(QStringLiteral("fsrelay/nodes/FS-20261212-C00001/status"),
                                   payload, 0));
    publisher->flush();
    CHECK(readPacket(*subscriber, &subBuffer, &packet, 5000));
    CHECK(packet.header == 0x30);
    int pos = 0;
    QString topic;
    CHECK(packet.body.size() > 2);
    if (packet.body.size() > 2) {
        const int topicLength = (static_cast<quint8>(packet.body.at(0)) << 8)
                                | static_cast<quint8>(packet.body.at(1));
        topic = QString::fromUtf8(packet.body.mid(2, topicLength));
        pos = 2 + topicLength;
    }
    CHECK(topic == QStringLiteral("fsrelay/nodes/FS-20261212-C00001/status"));
    CHECK_MSG(packet.body.mid(pos) == payload, QString::fromUtf8(packet.body.mid(pos)));
    CHECK(statsInt(server, "delivered") == 1);

    // QoS1 发布：先回 PUBACK，再转发
    publisher->write(publishPacket(QStringLiteral("fsrelay/nodes/FS-20261212-C00001/status"),
                                   QByteArrayLiteral("{}"), 1, 9));
    publisher->flush();
    CHECK(readPacket(*publisher, &pubBuffer, &packet, 5000));
    CHECK(packet.header == 0x40);
    CHECK(packet.body.size() == 2);
    if (packet.body.size() == 2) {
        CHECK(static_cast<quint8>(packet.body.at(0)) == 0);
        CHECK(static_cast<quint8>(packet.body.at(1)) == 9);
    }
    CHECK(readPacket(*subscriber, &subBuffer, &packet, 5000));
    CHECK(packet.header == 0x30);
    CHECK(statsInt(server, "delivered") == 2);

    // 未匹配的主题不投递
    publisher->write(publishPacket(QStringLiteral("other/topic"), QByteArrayLiteral("x"), 0));
    publisher->flush();
    waitFor([]() { return false; }, 300); // 给服务端处理时间
    CHECK(statsInt(server, "delivered") == 2);

    subscriber->disconnectFromHost();
    publisher->disconnectFromHost();
    delete subscriber;
    delete publisher;
    server.stop();
}

void testHeartbeatTimeout()
{
    section(QStringLiteral("云端心跳校验：空闲会话被主动清理"));

    MqttServer::Options options;
    options.port = freePort();
    options.heartbeatTimeoutSecs = 1; // 1 秒阈值便于观察
    options.sweepIntervalMs = 500;
    MqttServer server(options);
    QString error;
    CHECK_MSG(server.start(&error), error);

    QTcpSocket *socket = openSocket(server.port());
    CHECK(socket != nullptr);
    if (!socket) {
        server.stop();
        return;
    }
    QByteArray buffer;
    CHECK(handshake(*socket, &buffer, QStringLiteral("unit-idle")));
    CHECK(statsInt(server, "sessions") == 1);

    // 之后完全静默：服务端应下发 DISCONNECT(0xE0) 或直接关闭连接
    bool gotDisconnect = false;
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < 6000 && !gotDisconnect) {
        MqttPacket packet;
        if (readPacket(*socket, &buffer, &packet, 300) && packet.header == 0xE0)
            gotDisconnect = true;
        if (socket->state() == QAbstractSocket::UnconnectedState)
            break;
    }
    CHECK_MSG(gotDisconnect, QStringLiteral("未收到 DISCONNECT 0xE0"));
    CHECK(waitFor([&]() { return statsInt(server, "sessions") == 0; }, 3000));
    CHECK(statsInt(server, "heartbeatTimeouts") == 1);

    socket->abort();
    delete socket;
    server.stop();
}

void testHeartbeatKeepAlive()
{
    section(QStringLiteral("云端心跳校验：持续 PINGREQ 保持在线"));

    MqttServer::Options options;
    options.port = freePort();
    options.heartbeatTimeoutSecs = 1;
    options.sweepIntervalMs = 500;
    MqttServer server(options);
    QString error;
    CHECK_MSG(server.start(&error), error);

    QTcpSocket *socket = openSocket(server.port());
    CHECK(socket != nullptr);
    if (!socket) {
        server.stop();
        return;
    }
    QByteArray buffer;
    CHECK(handshake(*socket, &buffer, QStringLiteral("unit-alive")));

    // 跨越两个心跳阈值（> 2 秒）持续发 PINGREQ，会话必须保持
    bool allPong = true;
    for (int i = 0; i < 6; ++i) {
        socket->write(pingReqPacket());
        socket->flush();
        MqttPacket packet;
        if (!readPacket(*socket, &buffer, &packet, 2000) || packet.header != 0xD0) {
            allPong = false;
            break;
        }
        waitFor([]() { return false; }, 300);
    }
    CHECK_MSG(allPong, QStringLiteral("PINGRESP 未按序返回"));
    CHECK(statsInt(server, "sessions") == 1);
    CHECK(statsInt(server, "heartbeatTimeouts") == 0);

    socket->disconnectFromHost();
    delete socket;
    server.stop();
}

void testPayloadReject()
{
    section(QStringLiteral("云端负荷保护：超限消息断开连接"));

    MqttServer::Options options;
    options.port = freePort();
    options.heartbeatTimeoutSecs = 10;
    options.maxPayloadBytes = 64;
    MqttServer server(options);
    QString error;
    CHECK_MSG(server.start(&error), error);

    QTcpSocket *socket = openSocket(server.port());
    CHECK(socket != nullptr);
    if (!socket) {
        server.stop();
        return;
    }
    QByteArray buffer;
    CHECK(handshake(*socket, &buffer, QStringLiteral("unit-big")));

    socket->write(publishPacket(QStringLiteral("fsrelay/nodes/x/status"),
                                QByteArray(128, 'a'), 0));
    socket->flush();

    bool gotDisconnect = false;
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < 5000) {
        MqttPacket packet;
        if (!readPacket(*socket, &buffer, &packet, 400))
            break;
        if (packet.header == 0xE0) {
            gotDisconnect = true;
            break;
        }
    }
    CHECK_MSG(gotDisconnect, QStringLiteral("超限后未收到 DISCONNECT"));
    CHECK(statsInt(server, "payloadRejected") == 1);
    CHECK(waitFor([&]() { return statsInt(server, "sessions") == 0; }, 3000));

    socket->abort();
    delete socket;
    server.stop();
}

void testMaxClients()
{
    section(QStringLiteral("云端并发上限"));

    MqttServer::Options options;
    options.port = freePort();
    options.heartbeatTimeoutSecs = 10;
    options.maxClients = 1;
    MqttServer server(options);
    QString error;
    CHECK_MSG(server.start(&error), error);

    QTcpSocket *first = openSocket(server.port());
    CHECK(first != nullptr);
    if (!first) {
        server.stop();
        return;
    }
    QByteArray buffer;
    CHECK(handshake(*first, &buffer, QStringLiteral("unit-first")));
    CHECK(statsInt(server, "sessions") == 1);

    QTcpSocket *second = new QTcpSocket;
    second->connectToHost(QHostAddress::LocalHost, server.port());
    CHECK(waitFor([&]() {
        const int rejected = statsInt(server, "rejected");
        const bool closed = second->state() == QAbstractSocket::UnconnectedState
                            || second->state() == QAbstractSocket::ConnectingState;
        return rejected >= 1 && closed;
    }, 5000));
    CHECK(statsInt(server, "rejected") == 1);
    CHECK(statsInt(server, "sessions") == 1); // 既有会话不受影响

    second->abort();
    delete second;
    first->disconnectFromHost();
    delete first;
    server.stop();
}

void testAuth()
{
    section(QStringLiteral("云端 MQTT 鉴权"));

    MqttServer::Options options;
    options.port = freePort();
    options.heartbeatTimeoutSecs = 10;
    options.username = QStringLiteral("relay");
    options.password = QStringLiteral("secret");
    CHECK(!options.allowAnonymous());
    MqttServer server(options);
    QString error;
    CHECK_MSG(server.start(&error), error);

    // 错误密码：CONNACK 返回码 4，连接随即关闭
    QTcpSocket *bad = openSocket(server.port());
    CHECK(bad != nullptr);
    if (bad) {
        QByteArray buffer;
        bad->write(connectPacket(QStringLiteral("unit-bad"), 30, QStringLiteral("relay"),
                                 QStringLiteral("wrong")));
        bad->flush();
        MqttPacket packet;
        CHECK(readPacket(*bad, &buffer, &packet, 5000));
        CHECK(packet.header == 0x20);
        CHECK(packet.body.size() == 2);
        if (packet.body.size() == 2)
            CHECK(static_cast<quint8>(packet.body.at(1)) == 4);
        CHECK(waitFor([&]() { return statsInt(server, "rejected") == 1; }, 3000));
        CHECK(waitFor([&]() { return statsInt(server, "sessions") == 0; }, 3000));
        bad->abort();
        delete bad;
    }

    // 正确凭据：CONNACK 0，正常入表
    QTcpSocket *good = openSocket(server.port());
    CHECK(good != nullptr);
    if (good) {
        QByteArray buffer;
        quint8 code = 0xFF;
        good->write(connectPacket(QStringLiteral("unit-good"), 30, QStringLiteral("relay"),
                                  QStringLiteral("secret")));
        good->flush();
        MqttPacket packet;
        CHECK(readPacket(*good, &buffer, &packet, 5000));
        CHECK(packet.header == 0x20);
        if (packet.body.size() == 2)
            code = static_cast<quint8>(packet.body.at(1));
        CHECK(code == 0x00);
        CHECK(statsInt(server, "sessions") == 1);
        CHECK(statsInt(server, "connectedTotal") == 1);
        good->disconnectFromHost();
        delete good;
    }

    server.stop();
}

} // namespace

int main(int argc, char *argv[])
{
    QCoreApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("P28CloudUnitTest"));
    QCoreApplication::setApplicationVersion(QStringLiteral("1.0.0"));

    testCloudConfigDefaults();
    testCloudConfigMqttArgs();
    testCloudConfigInvalid();
    testMqttServerLifecycle();
    testMqttHandshakeAndPing();
    testMqttForward();
    testHeartbeatTimeout();
    testHeartbeatKeepAlive();
    testPayloadReject();
    testMaxClients();
    testAuth();

    QTextStream(stdout) << "\n通过 " << (g_checks - g_failures) << " 项，失败 " << g_failures
                        << " 项（共 " << g_checks << " 项）\n";
    return g_failures == 0 ? 0 : 1;
}
