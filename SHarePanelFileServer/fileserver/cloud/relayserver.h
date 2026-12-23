#pragma once

#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QSslConfiguration>
#include <QString>
#include <QVector>

#include "cloudconfig.h"
#include "cloudprotocol.h"
#include "metadb.h"

class QAbstractSocket;
class QTcpServer;
class QTimer;
class SpoolStore;

/**
 * 节点隧道服务（fsrelay/1）：
 *   - 监听 --tunnel-port（TLS，无证书时需 --allow-plaintext 才允许明文）
 *   - 收到 hello → 下发 HMAC 挑战 → 校验 auth → 回 ready
 *   - 同一 SN 再次上线时用 epoch 抢占旧连接（旧连接收到 superseded）
 *   - open/open_ok/open_err 完成通道配对，data/window/close 只做 cid 改写与透传
 *   - 心跳（ping/pong）+ 判死；下行积压时暂停源端读取形成背压
 *
 * 云端不解析内层协议 v3 帧，也不做路径校验：完整性由两端 CRC/SHA-256 保证。
 */
class RelayServer : public QObject
{
    Q_OBJECT

public:
    RelayServer(const CloudConfig &config, MetaDb *db, SpoolStore *spool,
                QObject *parent = nullptr);
    ~RelayServer() override;

    bool start(QString *error);
    void stop();
    bool running() const { return m_running; }

    /** 网页/管理接口用：在线节点与通道明细 */
    QJsonObject stateJson() const;
    /** Prometheus 文本格式指标 */
    QString metricsText() const;
    QJsonObject metricsJson() const;

private:
    struct PeerSession;
    struct Channel;

    void acceptDescriptor(qintptr descriptor);
    void onSocketReady(PeerSession *peer);
    void onSocketGone(PeerSession *peer);
    void handleFrame(PeerSession *peer, const CloudProtocol::Frame &frame);
    void handleHello(PeerSession *peer, const QJsonObject &header);
    void handleAuth(PeerSession *peer, const QJsonObject &header);
    void handleOpen(PeerSession *peer, const QJsonObject &header);
    void handleOpenResult(PeerSession *peer, const QJsonObject &header);
    void handleData(PeerSession *peer, const QJsonObject &header, const QByteArray &payload);
    void handleClose(PeerSession *peer, const QJsonObject &header);
    void handleWindow(PeerSession *peer, const QJsonObject &header);
    void handlePing(PeerSession *peer, const QJsonObject &header);

    void sendFrame(PeerSession *peer, const QJsonObject &header,
                   const QByteArray &payload = QByteArray());
    void sendError(PeerSession *peer, const QString &code, const QString &message,
                   bool retryable, quint32 cid = 0);
    void failSession(PeerSession *peer, const QString &code, const QString &message);
    void closeSession(PeerSession *peer, const QString &reason);
    void unregister(PeerSession *peer);
    void broadcastPresence(const QString &sn, bool online, qint64 epoch);

    PeerSession *session(const QString &sn) const;
    Channel *channelOf(PeerSession *peer, quint32 cid) const;
    void destroyChannel(Channel *channel, const QString &reason, PeerSession *initiator);
    void tick();
    void replayNonceCleanup(qint64 nowMs);
    QJsonObject spoolInfo(const QString &sn) const;
    QJsonObject limitsJson() const;

    CloudConfig m_config;
    MetaDb *m_db = nullptr;
    SpoolStore *m_spool = nullptr;
    QTcpServer *m_server = nullptr;
    QTimer *m_tick = nullptr;
    QSslConfiguration m_sslConfig;
    QVector<PeerSession *> m_peers;
    QHash<QString, PeerSession *> m_sessions; // 已鉴权连接：sn → 会话
    QHash<QString, qint64> m_usedNonces;      // nonce → 过期时间
    QHash<QString, int> m_authFailures;
    bool m_running = false;
    quint32 m_nextCid = 0;

    qint64 m_framesIn = 0;
    qint64 m_framesOut = 0;
    qint64 m_bytesIn = 0;
    qint64 m_bytesOut = 0;
    qint64 m_channelsTotal = 0;
    qint64 m_authFailuresTotal = 0;
    qint64 m_connTotal = 0;
};
