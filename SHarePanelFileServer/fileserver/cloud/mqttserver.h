#pragma once

#include <QByteArray>
#include <QJsonObject>
#include <QList>
#include <QObject>
#include <QString>
#include <QStringList>

class QTcpServer;
class QTcpSocket;
class QTimer;

/**
 * 云端 MQTT 接入服务（最小 MQTT 3.1.1 broker 子集，仅服务节点状态通道）。
 *
 * 职责：
 *   - 报文：CONNECT/CONNACK、SUBSCRIBE/SUBACK、PUBLISH（QoS0/1 + PUBACK）、
 *           PINGREQ/PINGRESP、DISCONNECT；
 *   - 心跳校验：每个会话记录最后活动时间，超过 heartbeatTimeoutSecs（默认 30 秒）
 *     没有收到心跳或任何有效消息，就主动断开并清理会话资源；
 *   - 负荷保护：单条 PUBLISH payload 超过 maxPayloadBytes 直接断开该客户端；
 *   - 所有阈值均可配置，接入/断开/超时/超限均有日志埋点。
 *
 * 云端仍然只做转发与接入，不参与节点共识、存储与选举。
 */
class MqttServer : public QObject
{
    Q_OBJECT

public:
    struct Options {
        quint16 port = 0; ///< 0 表示不启动（默认关闭，保持纯中继形态）
        QString listenAddress = QStringLiteral("0.0.0.0");
        int heartbeatTimeoutSecs = 30; ///< 心跳超时阈值（秒）
        int sweepIntervalMs = 2000;    ///< 心跳巡检间隔（毫秒）
        int maxPayloadBytes = 65536;   ///< 单条消息负荷上限
        int maxClients = 256;          ///< 并发客户端上限
        QString username;              ///< 非空则要求用户名
        QString password;              ///< 非空则要求密码

        bool allowAnonymous() const { return username.isEmpty() && password.isEmpty(); }
    };

    explicit MqttServer(const Options &options, QObject *parent = nullptr);
    ~MqttServer() override;

    bool start(QString *error);
    void stop();

    bool listening() const;
    quint16 port() const;
    /** 运行状态（不含监听地址，便于日志与运维监控） */
    QJsonObject statsJson() const;

private:
    struct Session {
        QTcpSocket *socket = nullptr;
        QString clientId;
        QString peer;
        QStringList subscriptions;
        QByteArray rx;
        qint64 connectedAtMs = 0;
        qint64 lastActivityMs = 0;
        qint64 publishCount = 0;
        bool connected = false; ///< 是否已完成 CONNECT 握手
    };

    void onNewConnection();
    void onReadyRead(QTcpSocket *socket);
    void onDisconnected(QTcpSocket *socket);
    void handlePacket(Session *session, quint8 header, const QByteArray &body);
    void handleConnect(Session *session, const QByteArray &body);
    void handleSubscribe(Session *session, const QByteArray &body);
    void handlePublish(Session *session, quint8 header, const QByteArray &body);
    void sendPacket(Session *session, quint8 header, const QByteArray &body);
    void closeSession(Session *session, const QString &reason, bool timeout);
    void sweepSessions();
    int deliver(const QString &topic, const QByteArray &payload);
    Session *sessionFor(QTcpSocket *socket) const;

    Options m_options;
    QTcpServer *m_server = nullptr;
    QTimer *m_sweep = nullptr;
    QList<Session *> m_sessions;

    qint64 m_connectedTotal = 0;
    qint64 m_timeoutTotal = 0;
    qint64 m_payloadRejectedTotal = 0;
    qint64 m_rejectedTotal = 0;
    qint64 m_deliveredTotal = 0;
};
