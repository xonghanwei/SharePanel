#pragma once

#include <QByteArray>
#include <QHash>
#include <QJsonObject>
#include <QObject>
#include <QQueue>
#include <QString>

class QTcpSocket;
class QTimer;

/**
 * 节点侧的 MQTT 3.1.1 客户端（仅使用 QTcpSocket / QSslSocket，不依赖 QtMqtt 模块）。
 *
 * 定位：MQTT 只承载轻量状态与探测通道（在线状态、心跳、probe 探针），
 * 文件转发仍走 TCP 隧道；两条协议并存，同一节点可同时在线。
 *
 * 实现范围：CONNECT/CONNACK、SUBSCRIBE/SUBACK、PUBLISH（QoS0/1）+PUBACK、
 * PINGREQ/PINGRESP、DISCONNECT，断线指数退避重连、TLS（可钉扎/跳过校验）。
 */
class CloudMqttClient : public QObject
{
    Q_OBJECT

public:
    struct Options {
        QString host;
        quint16 port = 1883;
        bool useTls = false;
        QString caFile;
        QString pin;
        bool insecure = false;
        QString username;
        QString password;
        QString clientId; ///< 空表示由 SN 派生
        QString topicPrefix = QStringLiteral("fsrelay/nodes");
        QString sn;
        QString name;
        QString version;
        int qos = 1;
        int keepAliveSecs = 30;     ///< 心跳间隔：既是 CONNECT keepalive，也是 PINGREQ 周期
        int connectTimeoutMs = 10000;
        int publishTimeoutMs = 5000;
        int reconnectMaxMs = 30000;
        int statusIntervalSecs = 30;
        bool cleanSession = true;
        // 发送限流与负荷限制
        int minPublishIntervalMs = 200; ///< 两次发送之间的最小间隔（限流阈值）
        int maxPayloadBytes = 65536;    ///< 单条消息 payload 上限
        int maxQueuedMessages = 64;     ///< 限流缓存队列上限，超出即丢弃
    };

    explicit CloudMqttClient(const Options &options, QObject *parent = nullptr);
    ~CloudMqttClient() override;

    /** 启动连接（异步）；地址非法/参数缺失时返回 false */
    bool start(QString *error);
    void stop();

    /** TCP 隧道状态，用于在 MQTT 状态里一并上报（双协议同时在线的可见性） */
    void setTcpConnected(bool connected);

    bool connected() const { return m_connected; }
    QString state() const { return m_state; }
    QString lastError() const { return m_lastError; }
    int reconnects() const { return m_reconnects; }
    QJsonObject statusJson() const;

    /**
     * 发布一条消息（统一走限流与负荷校验）。
     * - payload 超过 maxPayloadBytes：拒绝发送并给出错误；
     * - 距上次发送不足 minPublishIntervalMs：进入发送队列，队列满则丢弃并报错；
     * - 未连接：拒绝发送并给出错误。
     */
    bool publish(const QString &topic, const QByteArray &payload, bool retain, QString *error);
    /** 同上，但显式指定本条消息的 QoS（0/1），不改变全局配置 */
    bool publish(const QString &topic, const QByteArray &payload, bool retain, int qos,
                 QString *error);

    /**
     * 订阅一个主题过滤器（业务扩展订阅，如文件分发 fsdist/v1/#）。
     * 未连接时先登记，CONNACK 后随内置订阅一起发送；重复订阅同一过滤器被忽略。
     */
    bool subscribeFilter(const QString &filter);

    int queuedCount() const { return m_queue.size(); }
    int droppedCount() const { return m_dropped; }
    int throttledCount() const { return m_throttled; }

signals:
    /** 连接状态变化（由主线程发出，供上层刷新 Web 状态） */
    void changed();
    /** 收到匹配扩展订阅过滤器的 PUBLISH（topic 完整主题，payload 原始负载） */
    void messageReceived(const QString &topic, const QByteArray &payload);

private:
    void connectBroker();
    void onSocketConnected();
    void onReadyRead();
    void onSocketClosed();
    void scheduleReconnect(const QString &reason);
    void sendPacket(quint8 header, const QByteArray &body);
    void sendConnect();
    void subscribe();
    void sendSubscribe(const QString &filter);
    bool topicMatchesAnyFilter(const QString &topic) const;
    void publishJson(const QString &topic, const QJsonObject &payload, bool retain);
    void publishStatus();
    void handlePacket(quint8 header, const QByteArray &body);
    void handlePublish(quint8 header, const QByteArray &body);
    void setIdleTimers(bool running);
    quint16 nextPacketId();
    void sendPublishNow(const QString &topic, const QByteArray &payload, bool retain, int qos);
    void scheduleFlush();
    void flushQueue();
    void clearQueue(const QString &reason);

    /** 限流队列中的待发消息 */
    struct PendingPublish {
        QString topic;
        QByteArray payload;
        bool retain = false;
        int qos = 1;
    };

    Options m_options;
    QTcpSocket *m_socket = nullptr;
    QTimer *m_keepAlive = nullptr;
    QTimer *m_reconnect = nullptr;
    QTimer *m_status = nullptr;
    QTimer *m_flushTimer = nullptr;
    QByteArray m_rx;

    bool m_connected = false;
    bool m_stopping = false;
    bool m_tcpConnected = false;
    QString m_state = QStringLiteral("idle");
    QString m_lastError;
    int m_reconnects = 0;
    int m_backoffMs = 0;
    qint64 m_lastRxMs = 0;
    quint16 m_nextPacketId = 1;
    QHash<quint16, qint64> m_pendingAcks; ///< QoS1 待确认报文（packetId -> 发送时刻毫秒）

    QQueue<PendingPublish> m_queue; ///< 限流缓存队列
    qint64 m_lastPublishMs = 0;     ///< 上次实际发送时刻（毫秒）
    int m_throttled = 0;            ///< 因限流进入队列的消息数
    int m_dropped = 0;              ///< 因负荷超限/队列满被丢弃的消息数

    QStringList m_extraFilters;     ///< 业务扩展订阅过滤器（去重后）

    QByteArray m_clientId;
    QString m_statusTopic;
    QString m_probeTopic;
    QString m_replyTopic;
};
