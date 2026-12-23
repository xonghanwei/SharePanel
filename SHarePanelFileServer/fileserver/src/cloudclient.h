#pragma once

#include <QCryptographicHash>
#include <QByteArray>
#include <QFile>
#include <QJsonObject>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QStringList>
#include <QVector>

#include <memory>

#include "cloudprotocol.h"
#include "cloudspool.h"

class QTcpServer;
class QTcpSocket;
class QTimer;
class QThreadPool;

/**
 * 单节点侧的云端隧道客户端（fsrelay/1）。
 *
 * 职责：
 *   1. 出站隧道：TLS（或明文）连接云端中转端口，完成 hello/auth/ready 鉴权握手，
 *      维持心跳、断线指数退避重连、epoch 抢占；
 *   2. 本地桥接：在 127.0.0.1 上开一个随机的「桥接端口」，把本进程出站任务
 *      连向该端口的 TCP 流与云端通道对接（出站任务只知道连了本地端口）；
 *   3. 入站通道：云端下发 open 时拨号本机监听端口（即自己的入站会话），
 *      实现对端推送/拉取的落地；
 *   4. 离线暂存回退：open 返回 target_offline 时，本地扮演协议 v3 服务端收完数据，
 *      再把文件写进云端暂存区（spool），目标节点上线后自动取回；
 *   5. 暂存箱巡检：定时把投递给本节点的暂存对象拉回 store-dir。
 *
 * 线程模型：所有 socket 与定时器都跑在创建线程（主线程）的事件循环里；
 * 暂存上传/下载是阻塞 I/O，放在内部线程池执行，完成后回调主线程。
 */
class CloudClient : public QObject
{
    Q_OBJECT
public:
    struct Options {
        QString url;
        QString token;
        QString sn;
        QString name;
        QString spoolUrl;
        QString caFile;
        QString pin;
        bool insecure = false;
        QString mode = QStringLiteral("auto"); ///< auto / relay / spool
        QString op = QStringLiteral("mixed");  ///< open 帧声明的 op（push/pull/mixed）
        QStringList allowSns;                  ///< 允许向我发起通道的 SN（空表示不限制）
        QString storeDir;                      ///< 暂存落地根目录
        QString targetSn;                      ///< 经云端中转的目标节点 SN（--to-sn）
        int connectTimeoutMs = 10000;
        int retryLimit = 5;
        int heartbeatMs = 15000;
        int maxChannels = 8;
        int spoolDrainSecs = 60;
        quint16 localPort = 9600; ///< 入站回拨自身的端口
        quint16 bridgePort = 0;   ///< 首选本地桥接端口（0 表示随机；重连时复用旧端口）
        int chunkSize = 65536;
    };

    explicit CloudClient(const Options &options, QObject *parent = nullptr);
    ~CloudClient() override;

    void setSpool(CloudSpool *spool) { m_spool = spool; }

    /** 建立桥接监听并异步连接云端；桥接端口在返回前即可用 */
    bool start(QString *error);
    void stop();

    /** 阻塞等待 ready（仅在启动阶段调用，超时返回 false） */
    bool waitReady(int timeoutMs);

    bool ready() const { return m_ready; }
    quint16 bridgePort() const { return m_bridgePort; }
    QString lastError() const { return m_lastError; }
    QJsonObject state() const;

    /** 暂存上传/巡检任务完成后的主线程回调（内部使用） */
    void onSpoolUploaded(quint32 cid, bool ok, const QString &error);
    void onDrainFinished();

signals:
    /** 云端握手状态变化（true=ready） */
    void readyChanged(bool ready);

private:
    struct Channel {
        quint32 cid = 0;
        QTcpSocket *local = nullptr;
        bool inbound = false;  ///< 云端 open 触发（我是应答方）
        bool opened = false;   ///< open_ok 已到，可双向透传
        bool closing = false;
        qint64 credit = 0;     ///< 还可向对端发送的字节数
        qint64 grantPending = 0; ///< 待回补窗口的字节数
        QString peer;
        QString op;
        QString path;
        // 暂存回退：本地扮演协议 v3 服务端
        bool sink = false;
        QByteArray rx;
        std::unique_ptr<QFile> spoolFile;
        QCryptographicHash hash{QCryptographicHash::Sha256};
        QString spoolTemp;
        qint64 expectSize = -1;
        qint64 written = 0;
        qint64 expectOffset = 0;
        QString expectSha;
        QString targetPath;
        QString sinkId;
        bool uploading = false;
    };

    void connectCloud();
    void onTunnelConnected();
    void onTunnelReadyRead();
    void onTunnelClosed(const QString &reason);
    void scheduleReconnect(const QString &reason);
    void send(const QJsonObject &header, const QByteArray &payload = QByteArray());
    void handleFrame(const QJsonObject &header, const QByteArray &payload);
    void handleReady(const QJsonObject &ready);
    void handleOpen(const QJsonObject &header);
    void handleOpenResult(const QJsonObject &header);
    void handleRemoteData(const QJsonObject &header, const QByteArray &payload);
    void handleWindow(const QJsonObject &header);
    void handleClose(const QJsonObject &header);

    void onLocalConnected(QTcpSocket *socket);
    void pumpLocal(Channel *channel);
    void startSink(Channel *channel, const QString &reason);
    bool handleSinkFrames(Channel *channel);
    void abortSink(Channel *channel, const QString &code, const QString &message);
    void failChannel(Channel *channel, const QString &code, const QString &message);
    void drainSpool();
    void closeChannel(Channel *channel, const QString &reason, bool notifyPeer);
    void releaseChannel(Channel *channel, bool abortSocket);

    Channel *channelOf(quint32 cid) const;
    quint32 takeCid();
    bool peerAllowed(const QString &sn) const;
    void updateReadyState(bool ready);

    Options m_options;
    CloudSpool *m_spool = nullptr;

    bool m_tls = true;
    QString m_host;
    quint16 m_port = 9700;
    QString m_spoolUrl;

    QTcpSocket *m_tunnel = nullptr;
    QTcpServer *m_bridge = nullptr;
    quint16 m_bridgePort = 0;
    CloudProtocol::FrameBuffer m_rx;
    QVector<Channel *> m_channels;
    quint32 m_nextCid = 1;

    QTimer *m_heartbeat = nullptr;
    QTimer *m_reconnect = nullptr;
    QTimer *m_drain = nullptr;

    bool m_ready = false;
    qint64 m_epoch = 0;
    QString m_sid;
    QString m_lastError;
    int m_reconnects = 0;
    qint64 m_lastPong = 0;
    int m_missedPongs = 0;
    bool m_stopping = false;
    bool m_draining = false;
    bool m_reconnectBlocked = false;
    QJsonObject m_lastReady;
    QThreadPool *m_spoolPool = nullptr;
};
