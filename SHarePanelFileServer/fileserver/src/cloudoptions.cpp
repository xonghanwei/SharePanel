#include "cloudoptions.h"

#include <QJsonValue>

namespace {

int readInt(const QJsonObject &object, const char *key, int fallback)
{
    const QJsonValue value = object.value(QLatin1String(key));
    return value.isDouble() ? value.toInt(fallback) : fallback;
}

bool readBool(const QJsonObject &object, const char *key, bool fallback)
{
    const QJsonValue value = object.value(QLatin1String(key));
    return value.isBool() ? value.toBool() : fallback;
}

QString readString(const QJsonObject &object, const char *key)
{
    return object.value(QLatin1String(key)).toString().trimmed();
}

/** 端口统一收敛到合法区间，越界回退默认值，避免坏配置把监听拖成 0 */
quint16 clampPort(int value, quint16 fallback)
{
    if (value <= 0 || value > 65535)
        return fallback;
    return static_cast<quint16>(value);
}

} // namespace

QJsonObject CloudTcpOptions::toJson() const
{
    QJsonObject object;
    object.insert(QStringLiteral("enabled"), enabled);
    object.insert(QStringLiteral("host"), host);
    object.insert(QStringLiteral("port"), static_cast<int>(port));
    object.insert(QStringLiteral("tls"), useTls);
    object.insert(QStringLiteral("ca"), caFile);
    object.insert(QStringLiteral("pin"), pin);
    object.insert(QStringLiteral("insecure"), insecure);
    object.insert(QStringLiteral("token"), token);
    object.insert(QStringLiteral("spoolHost"), spoolHost);
    object.insert(QStringLiteral("spoolPort"), static_cast<int>(spoolPort));
    object.insert(QStringLiteral("spoolTls"), spoolUseTls);
    object.insert(QStringLiteral("mode"), mode);
    object.insert(QStringLiteral("connectTimeout"), connectTimeoutSecs);
    object.insert(QStringLiteral("heartbeat"), heartbeatSecs);
    object.insert(QStringLiteral("retry"), retryLimit);
    object.insert(QStringLiteral("maxChannels"), maxChannels);
    object.insert(QStringLiteral("spoolDrain"), spoolDrainSecs);
    return object;
}

void CloudTcpOptions::fromJson(const QJsonObject &object)
{
    enabled = readBool(object, "enabled", enabled);
    host = readString(object, "host");
    port = clampPort(readInt(object, "port", port), 9700);
    useTls = readBool(object, "tls", useTls);
    caFile = readString(object, "ca");
    pin = readString(object, "pin");
    insecure = readBool(object, "insecure", insecure);
    token = readString(object, "token");
    spoolHost = readString(object, "spoolHost");
    spoolPort = clampPort(readInt(object, "spoolPort", spoolPort), 9701);
    spoolUseTls = readBool(object, "spoolTls", spoolUseTls);
    const QString modeText = readString(object, "mode").toLower();
    if (modeText == QLatin1String("auto") || modeText == QLatin1String("relay")
        || modeText == QLatin1String("spool"))
        mode = modeText;
    connectTimeoutSecs = qBound(1, readInt(object, "connectTimeout", connectTimeoutSecs), 3600);
    heartbeatSecs = qBound(1, readInt(object, "heartbeat", heartbeatSecs), 3600);
    retryLimit = qBound(0, readInt(object, "retry", retryLimit), 1000);
    maxChannels = qBound(1, readInt(object, "maxChannels", maxChannels), 64);
    spoolDrainSecs = qBound(0, readInt(object, "spoolDrain", spoolDrainSecs), 3600);
}

QJsonObject CloudTcpOptions::masked() const
{
    QJsonObject object;
    object.insert(QStringLiteral("configured"), configured());
    object.insert(QStringLiteral("enabled"), enabled);
    object.insert(QStringLiteral("tls"), useTls);
    object.insert(QStringLiteral("insecure"), insecure);
    object.insert(QStringLiteral("mode"), mode);
    object.insert(QStringLiteral("connectTimeout"), connectTimeoutSecs);
    object.insert(QStringLiteral("heartbeat"), heartbeatSecs);
    object.insert(QStringLiteral("retry"), retryLimit);
    object.insert(QStringLiteral("maxChannels"), maxChannels);
    object.insert(QStringLiteral("spoolDrain"), spoolDrainSecs);
    // 令牌只报告是否已配置，绝不回显
    object.insert(QStringLiteral("tokenConfigured"), !token.isEmpty());
    return object;
}

QJsonObject CloudMqttOptions::toJson() const
{
    QJsonObject object;
    object.insert(QStringLiteral("enabled"), enabled);
    object.insert(QStringLiteral("host"), host);
    object.insert(QStringLiteral("port"), static_cast<int>(port));
    object.insert(QStringLiteral("tls"), useTls);
    object.insert(QStringLiteral("ca"), caFile);
    object.insert(QStringLiteral("pin"), pin);
    object.insert(QStringLiteral("insecure"), insecure);
    object.insert(QStringLiteral("username"), username);
    object.insert(QStringLiteral("password"), password);
    object.insert(QStringLiteral("clientId"), clientId);
    object.insert(QStringLiteral("topicPrefix"), topicPrefix);
    object.insert(QStringLiteral("qos"), qos);
    object.insert(QStringLiteral("keepAlive"), keepAliveSecs);
    object.insert(QStringLiteral("connectTimeout"), connectTimeoutSecs);
    object.insert(QStringLiteral("publishTimeout"), publishTimeoutMs);
    object.insert(QStringLiteral("reconnectMax"), reconnectMaxMs);
    object.insert(QStringLiteral("statusInterval"), statusIntervalSecs);
    object.insert(QStringLiteral("cleanSession"), cleanSession);
    object.insert(QStringLiteral("minPublishInterval"), minPublishIntervalMs);
    object.insert(QStringLiteral("maxPayload"), maxPayloadBytes);
    object.insert(QStringLiteral("maxQueue"), maxQueuedMessages);
    return object;
}

void CloudMqttOptions::fromJson(const QJsonObject &object)
{
    enabled = readBool(object, "enabled", enabled);
    host = readString(object, "host");
    port = clampPort(readInt(object, "port", port), 1883);
    useTls = readBool(object, "tls", useTls);
    caFile = readString(object, "ca");
    pin = readString(object, "pin");
    insecure = readBool(object, "insecure", insecure);
    username = readString(object, "username");
    password = object.value(QStringLiteral("password")).toString();
    clientId = readString(object, "clientId");
    const QString prefix = readString(object, "topicPrefix");
    if (!prefix.isEmpty())
        topicPrefix = prefix;
    qos = qBound(0, readInt(object, "qos", qos), 1);
    keepAliveSecs = qBound(5, readInt(object, "keepAlive", keepAliveSecs), 3600);
    connectTimeoutSecs = qBound(1, readInt(object, "connectTimeout", connectTimeoutSecs), 300);
    publishTimeoutMs = qBound(500, readInt(object, "publishTimeout", publishTimeoutMs), 120000);
    reconnectMaxMs = qBound(1000, readInt(object, "reconnectMax", reconnectMaxMs), 600000);
    statusIntervalSecs = qBound(5, readInt(object, "statusInterval", statusIntervalSecs), 3600);
    cleanSession = readBool(object, "cleanSession", cleanSession);
    minPublishIntervalMs = qBound(0, readInt(object, "minPublishInterval", minPublishIntervalMs), 60000);
    maxPayloadBytes = qBound(256, readInt(object, "maxPayload", maxPayloadBytes), 16 * 1024 * 1024);
    maxQueuedMessages = qBound(1, readInt(object, "maxQueue", maxQueuedMessages), 10000);
}

QJsonObject CloudMqttOptions::masked() const
{
    QJsonObject object;
    object.insert(QStringLiteral("configured"), configured());
    object.insert(QStringLiteral("enabled"), enabled);
    object.insert(QStringLiteral("tls"), useTls);
    object.insert(QStringLiteral("insecure"), insecure);
    object.insert(QStringLiteral("clientId"), clientId);
    object.insert(QStringLiteral("topicPrefix"), topicPrefix);
    object.insert(QStringLiteral("qos"), qos);
    object.insert(QStringLiteral("keepAlive"), keepAliveSecs);
    object.insert(QStringLiteral("connectTimeout"), connectTimeoutSecs);
    object.insert(QStringLiteral("publishTimeout"), publishTimeoutMs);
    object.insert(QStringLiteral("reconnectMax"), reconnectMaxMs);
    object.insert(QStringLiteral("statusInterval"), statusIntervalSecs);
    object.insert(QStringLiteral("cleanSession"), cleanSession);
    object.insert(QStringLiteral("minPublishInterval"), minPublishIntervalMs);
    object.insert(QStringLiteral("maxPayload"), maxPayloadBytes);
    object.insert(QStringLiteral("maxQueue"), maxQueuedMessages);
    object.insert(QStringLiteral("authConfigured"), !username.isEmpty());
    return object;
}

QJsonObject CloudSettings::toJson() const
{
    QJsonObject object;
    object.insert(QStringLiteral("enabled"), enabled);
    object.insert(QStringLiteral("tcp"), tcp.toJson());
    object.insert(QStringLiteral("mqtt"), mqtt.toJson());
    return object;
}

CloudSettings CloudSettings::fromJson(const QJsonObject &object)
{
    CloudSettings settings;
    settings.enabled = readBool(object, "enabled", false);
    settings.tcp.fromJson(object.value(QStringLiteral("tcp")).toObject());
    settings.mqtt.fromJson(object.value(QStringLiteral("mqtt")).toObject());
    return settings;
}

QJsonObject CloudSettings::masked() const
{
    QJsonObject object;
    object.insert(QStringLiteral("enabled"), enabled);
    object.insert(QStringLiteral("anyProtocolEnabled"), anyProtocolEnabled());
    object.insert(QStringLiteral("tcp"), tcp.masked());
    object.insert(QStringLiteral("mqtt"), mqtt.masked());
    return object;
}
