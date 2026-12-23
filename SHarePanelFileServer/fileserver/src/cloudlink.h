#pragma once

#include <QJsonObject>
#include <QMutex>
#include <QObject>
#include <QString>
#include <QStringList>

#include "cloudoptions.h"

class CloudClient;
class CloudMqttClient;
class CloudSpool;

/**
 * 云服务器连接管理器：同一节点内并行维护 TCP 隧道与 MQTT 状态通道。
 *
 * 关键约束（与需求一一对应）：
 *   1. 每个节点都同时具备两套协议能力，两套配置完全独立，任一协议单独开关都不影响另一套；
 *   2. 配置保存后立即重建连接（即时生效），并优先复用同一个本地桥接端口，
 *      保证启动时已固定下来的出站任务目标端口仍然有效；
 *   3. 对外只暴露脱敏状态：地址、令牌、账号密码一律不出现在 statusJson()/maskedSettings()；
 *   4. Web 工作线程通过 applyThreadSafe() 把配置变更投递回主线程执行。
 */
class CloudLink : public QObject
{
    Q_OBJECT

public:
    explicit CloudLink(QObject *parent = nullptr);
    ~CloudLink() override;

    /** 节点身份：MQTT 状态主题与 TCP 握手都会用到 */
    void setIdentity(const QString &sn, const QString &name);
    /** 运行期参数：暂存落地目录、本机入站端口、通道负载声明的 op 等 */
    void setRuntime(const QString &storeDir, quint16 localPort, int chunkSize, const QString &op,
                    const QStringList &allowSns, const QString &targetSn);

    /** 按配置启动（重复调用前会先停止旧连接） */
    bool start(const CloudSettings &settings, QString *error);
    void stop();

    /** 配置变更后立即重建连接（必须在 CloudLink 所在线程调用） */
    bool apply(const CloudSettings &settings, QString *error);
    /** 线程安全的 apply：HTTP 工作线程用这个入口，内部投递到主线程执行 */
    bool applyThreadSafe(const CloudSettings &settings, QString *error);

    CloudSettings settings() const;
    /** 脱敏配置：不含任何地址字符、令牌与密码 */
    QJsonObject maskedSettings() const;
    /** 脱敏状态：两协议连接状态 + 本地桥接端口，不含云端地址 */
    QJsonObject statusJson() const;

    quint16 bridgePort() const;
    bool tcpReady() const;
    bool mqttReady() const;

    /**
     * MQTT 客户端访问（文件分发等业务扩展订阅用）。
     * 可能为空；配置重建后指针会变化，调用方需监听 changed() 信号重新绑定。
     */
    CloudMqttClient *mqttClient() const;
    /** 云端暂存客户端访问（大文件分流上传用）；可为空或未配置（valid()==false） */
    CloudSpool *spool() const;

    /** 启动阶段阻塞等待 TCP 握手完成（仅主线程、仅启动时使用） */
    bool waitTcpReady(int timeoutMs);

signals:
    void changed();

private:
    void teardown();
    bool startTcp(const CloudTcpOptions &options, QString *error);
    bool startMqtt(const CloudMqttOptions &options, QString *error);
    void refreshSnapshot();
    QString tcpUrl(const CloudTcpOptions &options) const;
    QString spoolUrl(const CloudTcpOptions &options) const;

    mutable QMutex m_mutex;
    CloudSettings m_settings;  ///< 受 m_mutex 保护（Web 线程读）
    QJsonObject m_statusCache; ///< 受 m_mutex 保护
    QJsonObject m_maskedCache; ///< 受 m_mutex 保护

    CloudClient *m_cloudClient = nullptr;
    CloudMqttClient *m_mqtt = nullptr;
    CloudSpool *m_spool = nullptr;

    QString m_sn;
    QString m_name;
    QString m_storeDir;
    QString m_op = QStringLiteral("mixed");
    QString m_targetSn;
    QStringList m_allowSns;
    quint16 m_localPort = 9600;
    quint16 m_bridgePort = 0;
    int m_chunkSize = 65536;

    bool m_tcpReady = false;
    bool m_mqttReady = false;
    QString m_tcpState = QStringLiteral("idle");
    QString m_mqttState = QStringLiteral("idle");
    QString m_tcpError;
    QString m_mqttError;
    int m_tcpReconnects = 0;
    int m_mqttReconnects = 0;
    bool m_started = false;
};
