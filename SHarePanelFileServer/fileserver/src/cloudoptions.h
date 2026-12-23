#pragma once

#include <QJsonObject>
#include <QString>

/**
 * 云服务器连接配置（TCP 隧道 + MQTT 状态通道，两套配置完全独立）。
 *
 * 设计约定：
 *   - 每个节点都同时具备 TCP 与 MQTT 两种连接能力，tcp/mqtt 各自有独立的
 *     协议参数、连接参数与超时配置，互不影响；集群中的任何节点二进制都内置
 *     这两套配置，只是具体条目由 node.json 或命令行注入。
 *   - host/port 属于敏感连接信息：只在配置文件与命令行中出现，
 *     masked() 返回给 Web 的摘要里绝不包含任何地址字符。
 *   - password/token 同样不回显，Web 只显示「已配置 / 未配置」。
 */
struct CloudTcpOptions {
    bool enabled = false;
    QString host;
    quint16 port = 9700;
    bool useTls = true;
    QString caFile;
    QString pin;
    bool insecure = false;
    QString token;            ///< 节点令牌（敏感，不回显）
    QString spoolHost;        ///< 暂存 REST 主机；空表示与 host 相同
    quint16 spoolPort = 9701; ///< 暂存 REST 端口；0 表示取 port + 1
    bool spoolUseTls = true;
    QString mode = QStringLiteral("auto"); ///< auto / relay / spool
    int connectTimeoutSecs = 10;
    int heartbeatSecs = 15;
    int retryLimit = 5;
    int maxChannels = 8;
    int spoolDrainSecs = 60;

    /** 有主机地址即认为「已配置」，enabled 决定是否真正建立连接 */
    bool configured() const { return !host.isEmpty(); }

    QJsonObject toJson() const;
    void fromJson(const QJsonObject &object);
    /** 只暴露非敏感字段（无地址、无令牌） */
    QJsonObject masked() const;
};

struct CloudMqttOptions {
    bool enabled = false;
    QString host;
    quint16 port = 1883;
    bool useTls = false;
    QString caFile;
    QString pin;
    bool insecure = false;
    QString username;
    QString password; ///< 敏感，不回显
    QString clientId; ///< 空表示由 SN 派生
    QString topicPrefix = QStringLiteral("fsrelay/nodes");
    int qos = 1; ///< 0 或 1（不自研 QoS2）
    int keepAliveSecs = 30; ///< 心跳间隔（PINGREQ），默认 30 秒
    int connectTimeoutSecs = 10;
    int publishTimeoutMs = 5000;
    int reconnectMaxMs = 30000;
    int statusIntervalSecs = 30;
    bool cleanSession = true;
    // 发送限流与负荷限制
    int minPublishIntervalMs = 200; ///< 两次发送的最小间隔
    int maxPayloadBytes = 65536;    ///< 单条消息 payload 上限
    int maxQueuedMessages = 64;     ///< 限流缓存队列上限（超出丢弃）

    bool configured() const { return !host.isEmpty(); }

    QJsonObject toJson() const;
    void fromJson(const QJsonObject &object);
    /** 只暴露非敏感字段（无地址、无账号密码） */
    QJsonObject masked() const;
};

struct CloudSettings {
    bool enabled = false;
    CloudTcpOptions tcp;
    CloudMqttOptions mqtt;

    bool anyProtocolEnabled() const { return enabled && (tcp.enabled || mqtt.enabled); }

    QJsonObject toJson() const;
    static CloudSettings fromJson(const QJsonObject &object);
    /** Web 展示用：仅包含协议开关、超时等非敏感项与「已配置」标记 */
    QJsonObject masked() const;
};
