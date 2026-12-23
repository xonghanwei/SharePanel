#include "cloudlink.h"

#include <QCoreApplication>
#include <QJsonArray>
#include <QMetaObject>
#include <QMutexLocker>
#include <QThread>

#include "cloudclient.h"
#include "cloudmqttclient.h"
#include "cloudspool.h"
#include "log.h"

CloudLink::CloudLink(QObject *parent)
    : QObject(parent)
{
    refreshSnapshot();
}

CloudLink::~CloudLink()
{
    teardown();
}

void CloudLink::setIdentity(const QString &sn, const QString &name)
{
    m_sn = sn;
    m_name = name;
}

void CloudLink::setRuntime(const QString &storeDir, quint16 localPort, int chunkSize,
                           const QString &op, const QStringList &allowSns,
                           const QString &targetSn)
{
    m_storeDir = storeDir;
    m_localPort = localPort;
    m_chunkSize = chunkSize;
    if (!op.isEmpty())
        m_op = op;
    m_allowSns = allowSns;
    m_targetSn = targetSn;
}

QString CloudLink::tcpUrl(const CloudTcpOptions &options) const
{
    return QStringLiteral("%1://%2:%3")
        .arg(options.useTls ? QStringLiteral("fstls") : QStringLiteral("fs"), options.host)
        .arg(static_cast<int>(options.port));
}

QString CloudLink::spoolUrl(const CloudTcpOptions &options) const
{
    const QString host = options.spoolHost.isEmpty() ? options.host : options.spoolHost;
    const int port = options.spoolPort == 0 ? static_cast<int>(options.port) + 1
                                            : static_cast<int>(options.spoolPort);
    return QStringLiteral("%1://%2:%3")
        .arg(options.spoolUseTls ? QStringLiteral("fstls") : QStringLiteral("fs"), host)
        .arg(port);
}

bool CloudLink::start(const CloudSettings &settings, QString *error)
{
    if (QThread::currentThread() != thread()) {
        if (error)
            *error = QStringLiteral("CloudLink::start 必须在主线程调用");
        return false;
    }
    return apply(settings, error);
}

void CloudLink::stop()
{
    teardown();
    refreshSnapshot();
    emit changed();
}

bool CloudLink::apply(const CloudSettings &settings, QString *error)
{
    if (QThread::currentThread() != thread()) {
        if (error)
            *error = QStringLiteral("CloudLink::apply 必须在主线程调用");
        return false;
    }

    // 记住旧桥接端口：出站任务在进程启动时已把它写死为目标端口。
    if (m_cloudClient)
        m_bridgePort = m_cloudClient->bridgePort();

    teardown();
    {
        QMutexLocker locker(&m_mutex);
        m_settings = settings;
    }
    m_started = settings.enabled;

    QStringList errors;
    if (settings.enabled) {
        if (settings.tcp.enabled) {
            QString tcpError;
            if (!startTcp(settings.tcp, &tcpError) && !tcpError.isEmpty())
                errors.append(tcpError);
        }
        if (settings.mqtt.enabled) {
            QString mqttError;
            if (!startMqtt(settings.mqtt, &mqttError) && !mqttError.isEmpty())
                errors.append(mqttError);
        }
    }

    refreshSnapshot();
    emit changed();

    if (!errors.isEmpty()) {
        if (error)
            *error = errors.join(QStringLiteral("；"));
        return false;
    }
    return true;
}

bool CloudLink::applyThreadSafe(const CloudSettings &settings, QString *error)
{
    if (QThread::currentThread() == thread())
        return apply(settings, error);

    bool ok = false;
    QString message;
    QMetaObject::invokeMethod(
        this,
        [this, settings, &ok, &message]() {
            ok = apply(settings, &message);
        },
        Qt::BlockingQueuedConnection);
    if (error)
        *error = message;
    return ok;
}

void CloudLink::teardown()
{
    if (m_mqtt) {
        m_mqtt->stop();
        m_mqtt->disconnect(this);
        m_mqtt->deleteLater();
        m_mqtt = nullptr;
    }
    if (m_cloudClient) {
        m_cloudClient->stop();
        m_cloudClient->disconnect(this);
        m_cloudClient->deleteLater();
        m_cloudClient = nullptr;
    }
    // CloudClient::stop() 已等待暂存线程池收尾，此处可安全释放暂存客户端
    delete m_spool;
    m_spool = nullptr;

    m_tcpReady = false;
    m_mqttReady = false;
    m_tcpState = QStringLiteral("idle");
    m_mqttState = QStringLiteral("idle");
    m_started = false;
}

bool CloudLink::startTcp(const CloudTcpOptions &options, QString *error)
{
    if (!options.configured()) {
        if (error)
            *error = QStringLiteral("TCP 隧道未配置云服务器地址");
        m_tcpState = QStringLiteral("unconfigured");
        m_tcpError = error ? *error : QString();
        return false;
    }
    if (options.token.isEmpty()) {
        if (error)
            *error = QStringLiteral("TCP 隧道缺少节点令牌（--cloud-token 或 Web 覆写）");
        m_tcpState = QStringLiteral("unconfigured");
        m_tcpError = error ? *error : QString();
        return false;
    }

    CloudSpool::Options spoolOptions;
    spoolOptions.url = spoolUrl(options);
    spoolOptions.token = options.token;
    spoolOptions.sn = m_sn;
    spoolOptions.caFile = options.caFile;
    spoolOptions.pin = options.pin;
    spoolOptions.insecure = options.insecure;
    spoolOptions.timeoutMs = qMax(5000, options.connectTimeoutSecs * 1000);
    spoolOptions.retries = 2;
    spoolOptions.blockSize = 0;
    m_spool = new CloudSpool(spoolOptions);
    if (!m_spool->valid()) {
        delete m_spool;
        m_spool = nullptr;
        if (error)
            *error = QStringLiteral("暂存客户端初始化失败（检查地址与令牌）");
        m_tcpState = QStringLiteral("unconfigured");
        m_tcpError = error ? *error : QString();
        return false;
    }

    CloudClient::Options cloudOptions;
    cloudOptions.url = tcpUrl(options);
    cloudOptions.spoolUrl = spoolOptions.url;
    cloudOptions.token = options.token;
    cloudOptions.sn = m_sn;
    cloudOptions.name = m_name;
    cloudOptions.caFile = options.caFile;
    cloudOptions.pin = options.pin;
    cloudOptions.insecure = options.insecure;
    cloudOptions.mode = options.mode;
    cloudOptions.op = m_op;
    cloudOptions.allowSns = m_allowSns;
    cloudOptions.storeDir = m_storeDir;
    cloudOptions.targetSn = m_targetSn;
    cloudOptions.connectTimeoutMs = options.connectTimeoutSecs * 1000;
    cloudOptions.retryLimit = options.retryLimit;
    cloudOptions.heartbeatMs = options.heartbeatSecs * 1000;
    cloudOptions.maxChannels = options.maxChannels;
    cloudOptions.spoolDrainSecs = options.spoolDrainSecs;
    cloudOptions.localPort = m_localPort;
    cloudOptions.bridgePort = m_bridgePort;
    cloudOptions.chunkSize = m_chunkSize;

    m_cloudClient = new CloudClient(cloudOptions, this);
    m_cloudClient->setSpool(m_spool);
    connect(m_cloudClient, &CloudClient::readyChanged, this, [this](bool ready) {
        m_tcpReady = ready;
        m_tcpState = ready ? QStringLiteral("connected") : QStringLiteral("reconnecting");
        m_tcpError = ready ? QString() : m_cloudClient->lastError();
        if (!ready && m_cloudClient)
            ++m_tcpReconnects;
        if (m_mqtt)
            m_mqtt->setTcpConnected(ready);
        refreshSnapshot();
        emit changed();
    });

    QString startError;
    if (!m_cloudClient->start(&startError)) {
        m_tcpState = QStringLiteral("error");
        m_tcpError = startError;
        delete m_spool;
        m_spool = nullptr;
        m_cloudClient->deleteLater();
        m_cloudClient = nullptr;
        if (error)
            *error = startError;
        return false;
    }

    m_bridgePort = m_cloudClient->bridgePort();
    m_tcpState = QStringLiteral("connecting");
    m_tcpError.clear();
    Log::info(Log::listenerScope(),
              QStringLiteral("[CLOUD] TCP 隧道已启动（模式 %1，桥接端口 %2）")
                  .arg(options.mode)
                  .arg(m_bridgePort));
    return true;
}

bool CloudLink::startMqtt(const CloudMqttOptions &options, QString *error)
{
    if (!options.configured()) {
        if (error)
            *error = QStringLiteral("MQTT 通道未配置服务器地址");
        m_mqttState = QStringLiteral("unconfigured");
        m_mqttError = error ? *error : QString();
        return false;
    }

    CloudMqttClient::Options mqttOptions;
    mqttOptions.host = options.host;
    mqttOptions.port = options.port;
    mqttOptions.useTls = options.useTls;
    mqttOptions.caFile = options.caFile;
    mqttOptions.pin = options.pin;
    mqttOptions.insecure = options.insecure;
    mqttOptions.username = options.username;
    mqttOptions.password = options.password;
    mqttOptions.clientId = options.clientId;
    mqttOptions.topicPrefix = options.topicPrefix;
    mqttOptions.sn = m_sn;
    mqttOptions.name = m_name;
    mqttOptions.version = QCoreApplication::applicationVersion();
    mqttOptions.qos = options.qos;
    mqttOptions.keepAliveSecs = options.keepAliveSecs;
    mqttOptions.connectTimeoutMs = options.connectTimeoutSecs * 1000;
    mqttOptions.publishTimeoutMs = options.publishTimeoutMs;
    mqttOptions.reconnectMaxMs = options.reconnectMaxMs;
    mqttOptions.statusIntervalSecs = options.statusIntervalSecs;
    mqttOptions.cleanSession = options.cleanSession;
    mqttOptions.minPublishIntervalMs = options.minPublishIntervalMs;
    mqttOptions.maxPayloadBytes = options.maxPayloadBytes;
    mqttOptions.maxQueuedMessages = options.maxQueuedMessages;

    m_mqtt = new CloudMqttClient(mqttOptions, this);
    connect(m_mqtt, &CloudMqttClient::changed, this, [this]() {
        if (!m_mqtt)
            return;
        m_mqttReady = m_mqtt->connected();
        m_mqttState = m_mqtt->state();
        m_mqttError = m_mqtt->lastError();
        m_mqttReconnects = m_mqtt->reconnects();
        refreshSnapshot();
        emit changed();
    });

    QString startError;
    if (!m_mqtt->start(&startError)) {
        m_mqttState = QStringLiteral("error");
        m_mqttError = startError;
        m_mqtt->deleteLater();
        m_mqtt = nullptr;
        if (error)
            *error = startError;
        return false;
    }

    m_mqtt->setTcpConnected(m_tcpReady);
    m_mqttState = QStringLiteral("connecting");
    m_mqttError.clear();
    Log::info(Log::listenerScope(), QStringLiteral("[CLOUD-MQTT] MQTT 状态通道已启动"));
    return true;
}

CloudSettings CloudLink::settings() const
{
    QMutexLocker locker(&m_mutex);
    return m_settings;
}

QJsonObject CloudLink::maskedSettings() const
{
    QMutexLocker locker(&m_mutex);
    return m_maskedCache;
}

QJsonObject CloudLink::statusJson() const
{
    QMutexLocker locker(&m_mutex);
    return m_statusCache;
}

quint16 CloudLink::bridgePort() const
{
    return m_bridgePort;
}

CloudMqttClient *CloudLink::mqttClient() const
{
    return m_mqtt;
}

CloudSpool *CloudLink::spool() const
{
    return m_spool;
}

bool CloudLink::tcpReady() const
{
    QMutexLocker locker(&m_mutex);
    return m_statusCache.value(QStringLiteral("tcp")).toObject().value(QStringLiteral("connected")).toBool();
}

bool CloudLink::mqttReady() const
{
    QMutexLocker locker(&m_mutex);
    return m_statusCache.value(QStringLiteral("mqtt")).toObject().value(QStringLiteral("connected")).toBool();
}

bool CloudLink::waitTcpReady(int timeoutMs)
{
    if (!m_cloudClient)
        return false;
    const bool ready = m_cloudClient->waitReady(timeoutMs);
    refreshSnapshot();
    return ready;
}

void CloudLink::refreshSnapshot()
{
    QMutexLocker locker(&m_mutex);

    QJsonObject tcp;
    tcp.insert(QStringLiteral("enabled"), m_settings.tcp.enabled);
    tcp.insert(QStringLiteral("configured"), m_settings.tcp.configured());
    tcp.insert(QStringLiteral("connected"), m_tcpReady);
    tcp.insert(QStringLiteral("state"), m_tcpState);
    tcp.insert(QStringLiteral("reconnects"), m_tcpReconnects);
    if (!m_tcpError.isEmpty())
        tcp.insert(QStringLiteral("lastError"), m_tcpError);

    QJsonObject mqtt;
    mqtt.insert(QStringLiteral("enabled"), m_settings.mqtt.enabled);
    mqtt.insert(QStringLiteral("configured"), m_settings.mqtt.configured());
    mqtt.insert(QStringLiteral("connected"), m_mqttReady);
    mqtt.insert(QStringLiteral("state"), m_mqttState);
    mqtt.insert(QStringLiteral("reconnects"), m_mqttReconnects);
    mqtt.insert(QStringLiteral("qos"), m_settings.mqtt.qos);
    mqtt.insert(QStringLiteral("keepAlive"), m_settings.mqtt.keepAliveSecs);
    mqtt.insert(QStringLiteral("heartbeatSecs"), m_settings.mqtt.keepAliveSecs);
    mqtt.insert(QStringLiteral("topicPrefix"), m_settings.mqtt.topicPrefix);
    mqtt.insert(QStringLiteral("minPublishIntervalMs"), m_settings.mqtt.minPublishIntervalMs);
    mqtt.insert(QStringLiteral("maxPayloadBytes"), m_settings.mqtt.maxPayloadBytes);
    mqtt.insert(QStringLiteral("maxQueuedMessages"), m_settings.mqtt.maxQueuedMessages);
    if (m_mqtt) {
        mqtt.insert(QStringLiteral("queued"), m_mqtt->queuedCount());
        mqtt.insert(QStringLiteral("throttled"), m_mqtt->throttledCount());
        mqtt.insert(QStringLiteral("dropped"), m_mqtt->droppedCount());
    }
    if (!m_mqttError.isEmpty())
        mqtt.insert(QStringLiteral("lastError"), m_mqttError);

    QJsonObject status;
    status.insert(QStringLiteral("enabled"), m_settings.enabled);
    status.insert(QStringLiteral("started"), m_started);
    status.insert(QStringLiteral("bridgePort"), static_cast<int>(m_bridgePort));
    status.insert(QStringLiteral("tcp"), tcp);
    status.insert(QStringLiteral("mqtt"), mqtt);
    // 两条协议同时具备，仅在上报状态中列出，不含任何地址
    status.insert(QStringLiteral("protocols"),
                  QJsonArray{QStringLiteral("tcp"), QStringLiteral("mqtt")});
    m_statusCache = status;
    m_maskedCache = m_settings.masked();
}
