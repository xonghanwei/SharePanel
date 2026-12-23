#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStringList>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTextStream>
#include <QThread>

#include <functional>

#include "clioptions.h"
#include "cloudlink.h"
#include "cloudmqttclient.h"
#include "cloudoptions.h"
#include "nodeconfig.h"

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

bool writeFile(const QString &path, const QByteArray &data)
{
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return false;
    const bool ok = file.write(data) == data.size();
    file.close();
    return ok;
}

/** 事件循环驱动的等待（同线程里模拟 broker 时必须持续 processEvents） */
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

bool mqttReadString(const QByteArray &body, int *pos, QString *out)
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

QByteArray mqttPublishPacket(const QString &topic, const QByteArray &payload)
{
    QByteArray body = mqttString(topic);
    body.append(payload);
    QByteArray packet;
    packet.append(static_cast<char>(0x30));
    packet += encodeRemaining(body.size());
    packet += body;
    return packet;
}

/** 从缓冲区里切出一个完整 MQTT 报文；数据不足时继续从 socket 读 */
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

// ---------------------------------------------------------------- 用例

void testTcpOptions()
{
    section(QStringLiteral("TCP 隧道配置"));

    CloudTcpOptions defaults;
    CHECK(defaults.port == 9700);
    CHECK(defaults.useTls);
    CHECK(!defaults.enabled);
    CHECK(!defaults.configured());

    CloudTcpOptions options;
    options.enabled = true;
    options.host = QStringLiteral("relay.example.com");
    options.port = 9760;
    options.useTls = false;
    options.caFile = QStringLiteral("/etc/ca.pem");
    options.pin = QStringLiteral("AB:CD");
    options.insecure = true;
    options.token = QStringLiteral("fst_secret");
    options.spoolHost = QStringLiteral("spool.example.com");
    options.spoolPort = 9761;
    options.spoolUseTls = false;
    options.mode = QStringLiteral("relay");
    options.connectTimeoutSecs = 7;
    options.heartbeatSecs = 9;
    options.retryLimit = 3;
    options.maxChannels = 5;
    options.spoolDrainSecs = 30;

    CloudTcpOptions restored;
    restored.fromJson(options.toJson());
    CHECK(restored.enabled);
    CHECK(restored.host == options.host);
    CHECK(restored.port == options.port);
    CHECK(restored.useTls == options.useTls);
    CHECK(restored.caFile == options.caFile);
    CHECK(restored.pin == options.pin);
    CHECK(restored.insecure);
    CHECK(restored.token == options.token);
    CHECK(restored.spoolHost == options.spoolHost);
    CHECK(restored.spoolPort == options.spoolPort);
    CHECK(!restored.spoolUseTls);
    CHECK(restored.mode == QStringLiteral("relay"));
    CHECK(restored.connectTimeoutSecs == 7);
    CHECK(restored.heartbeatSecs == 9);
    CHECK(restored.retryLimit == 3);
    CHECK(restored.maxChannels == 5);
    CHECK(restored.spoolDrainSecs == 30);

    // 越界值必须收敛到合法区间，不能把坏配置带进监听/定时器
    QJsonObject broken;
    broken.insert(QStringLiteral("port"), 0);
    broken.insert(QStringLiteral("spoolPort"), 70000);
    broken.insert(QStringLiteral("connectTimeout"), 99999);
    broken.insert(QStringLiteral("heartbeat"), 0);
    broken.insert(QStringLiteral("retry"), -5);
    broken.insert(QStringLiteral("maxChannels"), 999);
    broken.insert(QStringLiteral("spoolDrain"), -1);
    broken.insert(QStringLiteral("mode"), QStringLiteral("bogus"));
    CloudTcpOptions clamped;
    clamped.fromJson(broken);
    CHECK(clamped.port == 9700);
    CHECK(clamped.spoolPort == 9701);
    CHECK(clamped.connectTimeoutSecs == 3600);
    CHECK(clamped.heartbeatSecs == 1);
    CHECK(clamped.retryLimit == 0);
    CHECK(clamped.maxChannels == 64);
    CHECK(clamped.spoolDrainSecs == 0);
    CHECK(clamped.mode == QStringLiteral("auto"));
}

void testMqttOptions()
{
    section(QStringLiteral("MQTT 通道配置"));

    CloudMqttOptions defaults;
    CHECK(defaults.port == 1883);
    CHECK(!defaults.useTls);
    CHECK(defaults.qos == 1);
    CHECK(defaults.keepAliveSecs == 30);
    CHECK(defaults.statusIntervalSecs == 30);
    CHECK(defaults.topicPrefix == QStringLiteral("fsrelay/nodes"));
    CHECK(defaults.cleanSession);
    CHECK(defaults.minPublishIntervalMs == 200);
    CHECK(defaults.maxPayloadBytes == 65536);
    CHECK(defaults.maxQueuedMessages == 64);
    CHECK(!defaults.configured());

    CloudMqttOptions options;
    options.enabled = true;
    options.host = QStringLiteral("mqtt.example.com");
    options.port = 18830;
    options.useTls = true;
    options.caFile = QStringLiteral("/etc/mqtt-ca.pem");
    options.pin = QStringLiteral("1122");
    options.insecure = true;
    options.username = QStringLiteral("node");
    options.password = QStringLiteral("p@ss");
    options.clientId = QStringLiteral("fs-unit");
    options.topicPrefix = QStringLiteral("relay/test");
    options.qos = 0;
    options.keepAliveSecs = 45;
    options.connectTimeoutSecs = 6;
    options.publishTimeoutMs = 2500;
    options.reconnectMaxMs = 12000;
    options.statusIntervalSecs = 15;
    options.cleanSession = false;
    options.minPublishIntervalMs = 500;
    options.maxPayloadBytes = 2048;
    options.maxQueuedMessages = 8;

    CloudMqttOptions restored;
    restored.fromJson(options.toJson());
    CHECK(restored.enabled);
    CHECK(restored.host == options.host);
    CHECK(restored.port == 18830);
    CHECK(restored.useTls);
    CHECK(restored.caFile == options.caFile);
    CHECK(restored.pin == options.pin);
    CHECK(restored.insecure);
    CHECK(restored.username == options.username);
    CHECK(restored.password == options.password);
    CHECK(restored.clientId == options.clientId);
    CHECK(restored.topicPrefix == QStringLiteral("relay/test"));
    CHECK(restored.qos == 0);
    CHECK(restored.keepAliveSecs == 45);
    CHECK(restored.connectTimeoutSecs == 6);
    CHECK(restored.publishTimeoutMs == 2500);
    CHECK(restored.reconnectMaxMs == 12000);
    CHECK(restored.statusIntervalSecs == 15);
    CHECK(!restored.cleanSession);
    CHECK(restored.minPublishIntervalMs == 500);
    CHECK(restored.maxPayloadBytes == 2048);
    CHECK(restored.maxQueuedMessages == 8);

    QJsonObject broken;
    broken.insert(QStringLiteral("port"), -1);
    broken.insert(QStringLiteral("qos"), 5);
    broken.insert(QStringLiteral("keepAlive"), 1);
    broken.insert(QStringLiteral("connectTimeout"), 0);
    broken.insert(QStringLiteral("publishTimeout"), 1);
    broken.insert(QStringLiteral("reconnectMax"), 1);
    broken.insert(QStringLiteral("statusInterval"), 1);
    broken.insert(QStringLiteral("topicPrefix"), QString());
    broken.insert(QStringLiteral("minPublishInterval"), 99999);
    broken.insert(QStringLiteral("maxPayload"), 1);
    broken.insert(QStringLiteral("maxQueue"), 0);
    CloudMqttOptions clamped;
    clamped.fromJson(broken);
    CHECK(clamped.port == 1883);
    CHECK(clamped.qos == 1);
    CHECK(clamped.keepAliveSecs == 5);
    CHECK(clamped.connectTimeoutSecs == 1);
    CHECK(clamped.publishTimeoutMs == 500);
    CHECK(clamped.reconnectMaxMs == 1000);
    CHECK(clamped.statusIntervalSecs == 5);
    CHECK(clamped.topicPrefix == QStringLiteral("fsrelay/nodes"));
    CHECK(clamped.minPublishIntervalMs == 60000);
    CHECK(clamped.maxPayloadBytes == 256);
    CHECK(clamped.maxQueuedMessages == 1);
}

void testMasked()
{
    section(QStringLiteral("脱敏输出"));

    CloudSettings settings;
    settings.enabled = true;
    settings.tcp.enabled = true;
    settings.tcp.host = QStringLiteral("10.20.30.40");
    settings.tcp.port = 9760;
    settings.tcp.token = QStringLiteral("fst_tcp_secret");
    settings.tcp.caFile = QStringLiteral("/secret/ca.pem");
    settings.tcp.pin = QStringLiteral("DEADBEEF");
    settings.mqtt.enabled = true;
    settings.mqtt.host = QStringLiteral("mqtt.internal.example");
    settings.mqtt.port = 18830;
    settings.mqtt.username = QStringLiteral("internal-user");
    settings.mqtt.password = QStringLiteral("internal-password");
    settings.mqtt.topicPrefix = QStringLiteral("relay/nodes");

    CHECK(settings.anyProtocolEnabled());

    const QJsonObject masked = settings.masked();
    const QByteArray text = QJsonDocument(masked).toJson(QJsonDocument::Compact);
    const QString asText = QString::fromUtf8(text);

    CHECK(masked.contains(QStringLiteral("tcp")));
    CHECK(masked.contains(QStringLiteral("mqtt")));
    CHECK(masked.value(QStringLiteral("tcp")).toObject().value(QStringLiteral("configured")).toBool());
    CHECK(masked.value(QStringLiteral("mqtt")).toObject().value(QStringLiteral("configured")).toBool());
    CHECK(masked.value(QStringLiteral("tcp")).toObject().value(QStringLiteral("tokenConfigured")).toBool());
    CHECK(masked.value(QStringLiteral("mqtt")).toObject().value(QStringLiteral("authConfigured")).toBool());

    const QStringList secrets{QStringLiteral("10.20.30.40"), QStringLiteral("9760"),
                              QStringLiteral("18830"), QStringLiteral("mqtt.internal.example"),
                              QStringLiteral("fst_tcp_secret"), QStringLiteral("internal-user"),
                              QStringLiteral("internal-password"), QStringLiteral("DEADBEEF"),
                              QStringLiteral("ca.pem"), QStringLiteral("host"),
                              QStringLiteral("port")};
    for (const QString &secret : secrets)
        CHECK_MSG(!asText.contains(secret), secret);

    // 总开关关闭时，即使两个协议各自 enabled 也不算启用
    CloudSettings disabled;
    disabled.tcp.enabled = true;
    disabled.mqtt.enabled = true;
    CHECK(!disabled.anyProtocolEnabled());
}

void testNodeConfigPersistence()
{
    section(QStringLiteral("node.json 持久化"));

    QTemporaryDir dir;
    CHECK(dir.isValid());
    if (!dir.isValid())
        return;

    NodeConfig node;
    QString error;
    CHECK(node.load(dir.path(), QStringLiteral("unit-node"), &error));
    if (!error.isEmpty())
        QTextStream(stdout) << "    load error: " << error << "\n";
    CHECK(!node.sn().isEmpty());
    CHECK(node.nodeName() == QStringLiteral("unit-node"));

    CloudSettings settings;
    settings.enabled = true;
    settings.tcp.enabled = true;
    settings.tcp.host = QStringLiteral("127.0.0.1");
    settings.tcp.port = 9760;
    settings.tcp.token = QStringLiteral("fst_unit");
    settings.mqtt.enabled = true;
    settings.mqtt.host = QStringLiteral("127.0.0.1");
    settings.mqtt.port = 18830;
    settings.mqtt.qos = 0;

    CHECK(node.setCloudSettings(settings.toJson(), &error));

    // 重新加载：配置应完整读回，且身份字段不受影响
    NodeConfig reloaded;
    CHECK(reloaded.load(dir.path(), QStringLiteral("unit-node"), &error));
    CHECK(reloaded.sn() == node.sn());
    CHECK(reloaded.nodeName() == node.nodeName());
    const CloudSettings back = CloudSettings::fromJson(reloaded.cloudSettings());
    CHECK(back.enabled);
    CHECK(back.tcp.host == QStringLiteral("127.0.0.1"));
    CHECK(back.tcp.port == 9760);
    CHECK(back.tcp.token == QStringLiteral("fst_unit"));
    CHECK(back.mqtt.host == QStringLiteral("127.0.0.1"));
    CHECK(back.mqtt.port == 18830);
    CHECK(back.mqtt.qos == 0);

    // 只改 cloud 键不能把其它字段写丢
    CHECK(reloaded.addSeed(QStringLiteral("10.0.0.9")));
    CloudSettings changed = back;
    changed.mqtt.keepAliveSecs = 42;
    CHECK(reloaded.setCloudSettings(changed.toJson(), &error));
    CHECK(reloaded.save());

    NodeConfig again;
    CHECK(again.load(dir.path(), QStringLiteral("unit-node"), &error));
    CHECK(again.seeds().contains(QStringLiteral("10.0.0.9")));
    const CloudSettings changedBack = CloudSettings::fromJson(again.cloudSettings());
    CHECK(changedBack.mqtt.keepAliveSecs == 42);
    // 两套配置互不覆盖
    CHECK(changedBack.tcp.heartbeatSecs == back.tcp.heartbeatSecs);
    CHECK(changedBack.tcp.token == QStringLiteral("fst_unit"));
}

void testCliParsing()
{
    section(QStringLiteral("命令行解析"));

    {
        const CliResult result = parseCliOptions({QStringLiteral("fileserver")});
        CHECK(result.status == CliStatus::Ok);
        CHECK(!result.options.hasCloud());
        CHECK(!result.options.hasCloudMqtt());
        CHECK(result.options.cloudTcpPort == 9700);
        CHECK(result.options.cloudHeartbeat == 15);
        CHECK(result.options.cloudMqttPort == 1883);
        CHECK(result.options.cloudMqttTopicPrefix == QStringLiteral("fsrelay/nodes"));
        CHECK(result.options.cloudMqttQos == 1);
        CHECK(result.options.cloudMqttKeepAlive == 30);
        CHECK(result.options.cloudMqttMinInterval == 200);
        CHECK(result.options.cloudMqttMaxPayload == 65536);
        CHECK(result.options.cloudMqttMaxQueue == 64);
    }

    {
        // 心跳/限流/负荷阈值均可配置
        const CliResult result = parseCliOptions(
            {QStringLiteral("fileserver"), QStringLiteral("--cloud-mqtt-host"),
             QStringLiteral("h"), QStringLiteral("--cloud-mqtt-heartbeat"),
             QStringLiteral("30"), QStringLiteral("--cloud-mqtt-min-interval"),
             QStringLiteral("500"), QStringLiteral("--cloud-mqtt-max-payload"),
             QStringLiteral("2048"), QStringLiteral("--cloud-mqtt-max-queue"),
             QStringLiteral("8")});
        CHECK(result.status == CliStatus::Ok);
        CHECK(result.options.cloudMqttKeepAlive == 30);
        CHECK(result.options.cloudMqttMinInterval == 500);
        CHECK(result.options.cloudMqttMaxPayload == 2048);
        CHECK(result.options.cloudMqttMaxQueue == 8);
    }

    {
        const CliResult result = parseCliOptions(
            {QStringLiteral("fileserver"), QStringLiteral("--cloud-mqtt-max-payload"),
             QStringLiteral("8")});
        CHECK(result.status == CliStatus::Error);
        CHECK_MSG(result.error.contains(QStringLiteral("--cloud-mqtt-max-payload")), result.error);
    }

    {
        // --cloud-url 的端口不能被 --cloud-tcp-port 的默认值覆盖（历史缺陷回归）
        const CliResult result = parseCliOptions(
            {QStringLiteral("fileserver"), QStringLiteral("--cloud-url"),
             QStringLiteral("fs://127.0.0.1:9760"), QStringLiteral("--cloud-token"),
             QStringLiteral("fst_unit")});
        CHECK(result.status == CliStatus::Ok);
        CHECK(result.options.hasCloud());
        CHECK(result.options.cloudTcpHost == QStringLiteral("127.0.0.1"));
        CHECK(result.options.cloudTcpPort == 9760);
        CHECK(!result.options.cloudTcpTls);
        CHECK(result.options.cloudToken == QStringLiteral("fst_unit"));
    }

    {
        // 显式端口优先于 URL 端口
        const CliResult result = parseCliOptions(
            {QStringLiteral("fileserver"), QStringLiteral("--cloud-url"),
             QStringLiteral("fs://h:9700"), QStringLiteral("--cloud-token"),
             QStringLiteral("t"), QStringLiteral("--cloud-tcp-port"),
             QStringLiteral("9800")});
        CHECK(result.status == CliStatus::Ok);
        CHECK(result.options.cloudTcpPort == 9800);
        CHECK(result.options.cloudTcpHost == QStringLiteral("h"));
    }

    {
        // 仅 TCP 的拆分写法
        const CliResult result = parseCliOptions(
            {QStringLiteral("fileserver"), QStringLiteral("--cloud-tcp-host"),
             QStringLiteral("relay"), QStringLiteral("--cloud-tcp-port"),
             QStringLiteral("9801"), QStringLiteral("--cloud-tcp-plain"),
             QStringLiteral("--cloud-token"), QStringLiteral("t"),
             QStringLiteral("--cloud-heartbeat"), QStringLiteral("20")});
        CHECK(result.status == CliStatus::Ok);
        CHECK(result.options.cloudTcpHost == QStringLiteral("relay"));
        CHECK(result.options.cloudTcpPort == 9801);
        CHECK(!result.options.cloudTcpTls);
        CHECK(result.options.cloudHeartbeat == 20);
        CHECK(!result.options.hasCloudMqtt());
    }

    {
        // 仅 MQTT：不应被当成 TCP 云端模式
        const CliResult result = parseCliOptions(
            {QStringLiteral("fileserver"), QStringLiteral("--cloud-mqtt-host"),
             QStringLiteral("127.0.0.1"), QStringLiteral("--cloud-mqtt-port"),
             QStringLiteral("18830"), QStringLiteral("--cloud-mqtt-qos"),
             QStringLiteral("0"), QStringLiteral("--cloud-mqtt-keepalive"),
             QStringLiteral("45"), QStringLiteral("--cloud-mqtt-topic-prefix"),
             QStringLiteral("relay/unit"), QStringLiteral("--cloud-mqtt-client-id"),
             QStringLiteral("fs-unit")});
        CHECK(result.status == CliStatus::Ok);
        CHECK(!result.options.hasCloud());
        CHECK(result.options.hasCloudMqtt());
        CHECK(result.options.cloudMqttPort == 18830);
        CHECK(result.options.cloudMqttQos == 0);
        CHECK(result.options.cloudMqttKeepAlive == 45);
        CHECK(result.options.cloudMqttTopicPrefix == QStringLiteral("relay/unit"));
        CHECK(result.options.cloudMqttClientId == QStringLiteral("fs-unit"));
        CHECK(!result.options.cloudMqttTls);
    }

    {
        // 密码文件读取并去除首尾空白
        QTemporaryDir dir;
        const QString path = dir.path() + QStringLiteral("/mqtt.pass");
        CHECK(writeFile(path, QByteArrayLiteral("  s3cret \n")));
        const CliResult result = parseCliOptions(
            {QStringLiteral("fileserver"), QStringLiteral("--cloud-mqtt-host"),
             QStringLiteral("h"), QStringLiteral("--cloud-mqtt-password-file"), path});
        CHECK(result.status == CliStatus::Ok);
        CHECK(result.options.cloudMqttPassword == QStringLiteral("s3cret"));
    }

    {
        const CliResult result = parseCliOptions(
            {QStringLiteral("fileserver"), QStringLiteral("--cloud-mqtt-host"),
             QStringLiteral("h"), QStringLiteral("--cloud-mqtt-qos"), QStringLiteral("5")});
        CHECK(result.status == CliStatus::Error);
        CHECK_MSG(result.error.contains(QStringLiteral("--cloud-mqtt-qos")), result.error);
    }

    {
        const CliResult result = parseCliOptions(
            {QStringLiteral("fileserver"), QStringLiteral("--cloud-tcp-host"),
             QStringLiteral("h"), QStringLiteral("--cloud-tcp-port"), QStringLiteral("0")});
        CHECK(result.status == CliStatus::Error);
        CHECK_MSG(result.error.contains(QStringLiteral("--cloud-tcp-port")), result.error);
    }

    {
        const CliResult result = parseCliOptions(
            {QStringLiteral("fileserver"), QStringLiteral("--cloud-heartbeat"),
             QStringLiteral("0")});
        CHECK(result.status == CliStatus::Error);
        CHECK_MSG(result.error.contains(QStringLiteral("--cloud-heartbeat")), result.error);
    }
}

void testCloudLinkStatus()
{
    section(QStringLiteral("CloudLink 状态与脱敏"));

    CloudLink link;
    link.setIdentity(QStringLiteral("FS-20261212-UNITAA"), QStringLiteral("unit"));

    CloudSettings disabled;
    QString error;
    CHECK(link.apply(disabled, &error));
    CHECK(error.isEmpty());
    CHECK(link.bridgePort() == 0);

    const QJsonObject status = link.statusJson();
    CHECK(status.contains(QStringLiteral("tcp")));
    CHECK(status.contains(QStringLiteral("mqtt")));
    const QJsonArray protocols = status.value(QStringLiteral("protocols")).toArray();
    CHECK(protocols.size() == 2);
    CHECK(protocols.contains(QJsonValue(QStringLiteral("tcp"))));
    CHECK(protocols.contains(QJsonValue(QStringLiteral("mqtt"))));
    CHECK(!status.value(QStringLiteral("tcp")).toObject().value(QStringLiteral("connected")).toBool());
    CHECK(!status.value(QStringLiteral("mqtt")).toObject().value(QStringLiteral("connected")).toBool());

    // 启用 TCP 但缺少令牌 / 缺少地址：必须失败且错误可读
    CloudSettings broken;
    broken.enabled = true;
    broken.tcp.enabled = true;
    broken.tcp.host = QStringLiteral("127.0.0.1");
    broken.tcp.port = 9760;
    CHECK(!link.apply(broken, &error));
    CHECK_MSG(error.contains(QStringLiteral("令牌")), error);
    CHECK(!link.tcpReady());

    broken.tcp.token = QStringLiteral("fst_unit");
    broken.tcp.host.clear();
    CHECK(!link.apply(broken, &error));
    CHECK_MSG(error.contains(QStringLiteral("TCP")), error);

    // MQTT 单独启用但没有地址
    CloudSettings mqttOnly;
    mqttOnly.enabled = true;
    mqttOnly.mqtt.enabled = true;
    CHECK(!link.apply(mqttOnly, &error));
    CHECK_MSG(error.contains(QStringLiteral("MQTT")), error);

    // 带密钥的配置：脱敏结果不得出现地址与凭据，状态同样不含地址
    CloudSettings secret;
    secret.enabled = false;
    secret.tcp.host = QStringLiteral("10.1.2.3");
    secret.tcp.port = 9760;
    secret.tcp.token = QStringLiteral("fst_tcp_secret");
    secret.mqtt.host = QStringLiteral("10.1.2.4");
    secret.mqtt.port = 18830;
    secret.mqtt.password = QStringLiteral("mqtt-secret");
    error.clear();
    CHECK(link.apply(secret, &error));
    const QByteArray maskedText =
        QJsonDocument(link.maskedSettings()).toJson(QJsonDocument::Compact);
    const QByteArray statusText = QJsonDocument(link.statusJson()).toJson(QJsonDocument::Compact);
    for (const QString &secretText : {QStringLiteral("10.1.2.3"), QStringLiteral("10.1.2.4"),
                                      QStringLiteral("9760"), QStringLiteral("18830"),
                                      QStringLiteral("fst_tcp_secret"),
                                      QStringLiteral("mqtt-secret")}) {
        CHECK_MSG(!maskedText.contains(secretText.toUtf8()), secretText);
        CHECK_MSG(!statusText.contains(secretText.toUtf8()), secretText);
    }

    // 阈值属于非敏感项：MQTT 段应明文给出心跳与限流/负荷上限
    const QJsonObject mqttStatus =
        link.statusJson().value(QStringLiteral("mqtt")).toObject();
    CHECK(mqttStatus.value(QStringLiteral("heartbeatSecs")).toInt() == 30);
    CHECK(mqttStatus.value(QStringLiteral("minPublishIntervalMs")).toInt() == 200);
    CHECK(mqttStatus.value(QStringLiteral("maxPayloadBytes")).toInt() == 65536);
    CHECK(mqttStatus.value(QStringLiteral("maxQueuedMessages")).toInt() == 64);

    // 同线程下线程安全入口直接委托
    CHECK(link.applyThreadSafe(disabled, &error));
    CHECK(link.statusJson().value(QStringLiteral("enabled")).toBool() == false);
}

void testMqttProtocol()
{
    section(QStringLiteral("MQTT 协议实现（本地假 broker）"));

    QTcpServer broker;
    CHECK(broker.listen(QHostAddress::LocalHost, 0));

    CloudMqttClient::Options options;
    options.host = QStringLiteral("127.0.0.1");
    options.port = broker.serverPort();
    options.qos = 0;
    options.keepAliveSecs = 5;
    options.statusIntervalSecs = 30;
    options.topicPrefix = QStringLiteral("fsrelay/nodes");
    options.sn = QStringLiteral("FS-20261212-UNITAA");
    options.name = QStringLiteral("unit-node");
    options.version = QStringLiteral("test");
    options.clientId = QStringLiteral("fs-unit");
    options.minPublishIntervalMs = 1000; // 便于在测试里观察到限流队列
    options.maxPayloadBytes = 256;
    options.maxQueuedMessages = 2;

    CloudMqttClient client(options);
    QString error;
    CHECK(client.start(&error));
    if (!error.isEmpty())
        QTextStream(stdout) << "    start error: " << error << "\n";
    CHECK(client.state() == QStringLiteral("connecting"));

    CHECK(waitFor([&]() { return broker.hasPendingConnections(); }, 5000));
    QTcpSocket *peer = broker.nextPendingConnection();
    CHECK(peer != nullptr);
    if (!peer) {
        client.stop();
        return;
    }

    QByteArray buffer;
    MqttPacket packet;
    CHECK(readPacket(*peer, &buffer, &packet, 5000));
    CHECK(packet.header == 0x10);

    int pos = 0;
    QString protocolName;
    CHECK(mqttReadString(packet.body, &pos, &protocolName));
    CHECK(protocolName == QStringLiteral("MQTT"));
    CHECK(static_cast<quint8>(packet.body.at(pos)) == 4); // 3.1.1
    const quint8 connectFlags = static_cast<quint8>(packet.body.at(pos + 1));
    CHECK((connectFlags & 0x02) != 0); // clean session
    CHECK((connectFlags & 0x80) == 0); // 未配置用户名
    const int keepAlive = (static_cast<quint8>(packet.body.at(pos + 2)) << 8)
                          | static_cast<quint8>(packet.body.at(pos + 3));
    CHECK(keepAlive == 5);
    pos += 4;
    QString clientId;
    CHECK(mqttReadString(packet.body, &pos, &clientId));
    CHECK(clientId == QStringLiteral("fs-unit"));

    // CONNACK 成功
    peer->write(QByteArray::fromHex("20020000"));
    peer->flush();
    CHECK(waitFor([&]() { return client.connected(); }, 3000));
    CHECK(client.state() == QStringLiteral("connected"));

    // 订阅探测主题
    CHECK(readPacket(*peer, &buffer, &packet, 5000));
    CHECK(packet.header == 0x82);
    // packetId(2) + topic + qos
    int subPos = 2;
    QString subscribeTopic;
    CHECK(mqttReadString(packet.body, &subPos, &subscribeTopic));
    CHECK(subscribeTopic == QStringLiteral("fsrelay/nodes/FS-20261212-UNITAA/probe"));

    // 上线状态：带 retain 的 PUBLISH
    CHECK(readPacket(*peer, &buffer, &packet, 5000));
    CHECK((packet.header & 0xF0) == 0x30);
    CHECK((packet.header & 0x01) != 0); // retain
    int pubPos = 0;
    QString statusTopic;
    CHECK(mqttReadString(packet.body, &pubPos, &statusTopic));
    CHECK(statusTopic == QStringLiteral("fsrelay/nodes/FS-20261212-UNITAA/status"));
    const QJsonObject statusPayload =
        QJsonDocument::fromJson(packet.body.mid(pubPos)).object();
    CHECK(statusPayload.value(QStringLiteral("sn")).toString()
          == QStringLiteral("FS-20261212-UNITAA"));
    QJsonArray protocols = statusPayload.value(QStringLiteral("protocols")).toArray();
    CHECK(protocols.size() == 2);
    CHECK(protocols.contains(QJsonValue(QStringLiteral("tcp"))));
    CHECK(protocols.contains(QJsonValue(QStringLiteral("mqtt"))));
    CHECK(statusPayload.value(QStringLiteral("mqttConnected")).toBool());
    CHECK(!statusPayload.value(QStringLiteral("tcpConnected")).toBool());

    // 探测应答
    peer->write(mqttPublishPacket(
        QStringLiteral("fsrelay/nodes/FS-20261212-UNITAA/probe"),
        QByteArrayLiteral("{\"probe\":1}")));
    peer->flush();
    CHECK(readPacket(*peer, &buffer, &packet, 5000));
    CHECK((packet.header & 0xF0) == 0x30);
    int replyPos = 0;
    QString replyTopic;
    CHECK(mqttReadString(packet.body, &replyPos, &replyTopic));
    CHECK(replyTopic == QStringLiteral("fsrelay/nodes/FS-20261212-UNITAA/probe/reply"));
    const QJsonObject replyPayload =
        QJsonDocument::fromJson(packet.body.mid(replyPos)).object();
    CHECK(replyPayload.value(QStringLiteral("sn")).toString()
          == QStringLiteral("FS-20261212-UNITAA"));
    CHECK(replyPayload.value(QStringLiteral("protocols")).toArray().size() == 2);

    // ---- 数据负荷限制：超过阈值的消息拒绝发送并返回错误 ----
    QString publishError;
    CHECK(!client.publish(QStringLiteral("fsrelay/nodes/x/big"), QByteArray(512, 'a'), false,
                          &publishError));
    CHECK_MSG(publishError.contains(QStringLiteral("负荷")), publishError);

    // ---- 发送频率限制：不足最小间隔进入队列，队列满则丢弃 ----
    CHECK(client.publish(QStringLiteral("q/1"), QByteArrayLiteral("one"), false, &publishError));
    CHECK(client.publish(QStringLiteral("q/2"), QByteArrayLiteral("two"), false, &publishError));
    CHECK(client.queuedCount() == 2);
    CHECK(client.throttledCount() >= 2);
    CHECK(!client.publish(QStringLiteral("q/3"), QByteArrayLiteral("three"), false, &publishError));
    CHECK_MSG(publishError.contains(QStringLiteral("队列已满")), publishError);
    CHECK(client.droppedCount() == 2); // 1 条负荷超限 + 1 条队列满

    // 运行状态必须暴露心跳与限流/负荷阈值，便于 Web 与运维观测
    const QJsonObject mqttStatus = client.statusJson();
    CHECK(mqttStatus.value(QStringLiteral("heartbeatSecs")).toInt() == 5);
    CHECK(mqttStatus.value(QStringLiteral("minPublishIntervalMs")).toInt() == 1000);
    CHECK(mqttStatus.value(QStringLiteral("maxPayloadBytes")).toInt() == 256);
    CHECK(mqttStatus.value(QStringLiteral("maxQueuedMessages")).toInt() == 2);
    CHECK(mqttStatus.value(QStringLiteral("queued")).toInt() == 2);
    CHECK(mqttStatus.value(QStringLiteral("throttled")).toInt() >= 2);
    CHECK(mqttStatus.value(QStringLiteral("dropped")).toInt() == 2);

    // 队列按最小间隔逐条发出，顺序保持 FIFO
    for (const QString &expected : {QStringLiteral("q/1"), QStringLiteral("q/2")}) {
        CHECK(readPacket(*peer, &buffer, &packet, 4000));
        CHECK((packet.header & 0xF0) == 0x30);
        int queuePos = 0;
        QString queuedTopic;
        CHECK(mqttReadString(packet.body, &queuePos, &queuedTopic));
        CHECK(queuedTopic == expected);
    }
    CHECK(client.queuedCount() == 0);

    // 断链时必须清空待发队列，避免重连后补发过期状态
    CHECK(client.publish(QStringLiteral("q/4"), QByteArrayLiteral("four"), false, &publishError));
    CHECK(client.queuedCount() == 1);
    client.stop();
    CHECK(client.queuedCount() == 0);
    CHECK(client.droppedCount() == 3); // 清队列计入丢弃
    CHECK(!client.connected());
    CHECK(client.state() == QStringLiteral("stopped"));
    peer->disconnectFromHost();
    peer->deleteLater();

    // ---- 客户端心跳：固定间隔发送标准 PINGREQ ----
    QTcpServer heartbeatBroker;
    CHECK(heartbeatBroker.listen(QHostAddress::LocalHost, 0));
    CloudMqttClient::Options heartbeatOptions;
    heartbeatOptions.host = QStringLiteral("127.0.0.1");
    heartbeatOptions.port = heartbeatBroker.serverPort();
    heartbeatOptions.qos = 0;
    heartbeatOptions.keepAliveSecs = 1;
    heartbeatOptions.statusIntervalSecs = 30;
    heartbeatOptions.sn = QStringLiteral("FS-20261212-HB0001");
    heartbeatOptions.name = QStringLiteral("hb");
    heartbeatOptions.clientId = QStringLiteral("fs-hb");
    CloudMqttClient heartbeatClient(heartbeatOptions);
    CHECK(heartbeatClient.start(&error));
    CHECK(waitFor([&]() { return heartbeatBroker.hasPendingConnections(); }, 5000));
    QTcpSocket *heartbeatPeer = heartbeatBroker.nextPendingConnection();
    CHECK(heartbeatPeer != nullptr);
    if (heartbeatPeer) {
        QByteArray heartbeatBuffer;
        MqttPacket heartbeatPacket;
        CHECK(readPacket(*heartbeatPeer, &heartbeatBuffer, &heartbeatPacket, 5000));
        CHECK(heartbeatPacket.header == 0x10);
        heartbeatPeer->write(QByteArray::fromHex("20020000"));
        heartbeatPeer->flush();
        CHECK(waitFor([&]() { return heartbeatClient.connected(); }, 3000));

        bool gotPingReq = false;
        QElapsedTimer heartbeatTimer;
        heartbeatTimer.start();
        while (heartbeatTimer.elapsed() < 5000 && heartbeatPeer->state() == QAbstractSocket::ConnectedState) {
            MqttPacket incoming;
            if (!readPacket(*heartbeatPeer, &heartbeatBuffer, &incoming, 1500))
                break;
            if (incoming.header == 0xC0) {
                gotPingReq = true;
                break;
            }
        }
        CHECK_MSG(gotPingReq, QStringLiteral("未在 5 秒内收到 PINGREQ"));
        heartbeatClient.stop();
        heartbeatPeer->disconnectFromHost();
        heartbeatPeer->deleteLater();
    } else {
        heartbeatClient.stop();
    }
}

} // namespace

int main(int argc, char *argv[])
{
    QCoreApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("P28UnitTest"));
    QCoreApplication::setApplicationVersion(QStringLiteral("2.0.0"));

    testTcpOptions();
    testMqttOptions();
    testMasked();
    testNodeConfigPersistence();
    testCliParsing();
    testCloudLinkStatus();
    testMqttProtocol();

    QTextStream(stdout) << "\n通过 " << (g_checks - g_failures) << " 项，失败 " << g_failures
                        << " 项（共 " << g_checks << " 项）\n";
    return g_failures == 0 ? 0 : 1;
}
