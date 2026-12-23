#pragma once

#include <QAtomicInteger>
#include <QByteArray>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonObject>
#include <QRunnable>
#include <QString>
#include <QVector>

#include "filelockregistry.h"
#include "fileservice.h"
#include "protocol.h"
#include "ratelimiter.h"
#include "sdk_transport.h"
#include "serverconfig.h"

class QTcpSocket;

/**
 * 入站会话（服务工作线程）：
 *   op=send —— 接收对端推送
 *   op=pull —— 向对端下发文件
 *   op=list —— 输出目录清单（v2，供 --pull-dir 使用）
 *
 * 全程阻塞 I/O，每个会话独占一个工作线程；socket 在 run() 内创建。
 */
class InboundSession : public QRunnable
{
public:
    InboundSession(qintptr descriptor, const ServerConfig &config, FileLockRegistry *locks,
                   TransferStats *stats, QAtomicInteger<int> *active,
                   QAtomicInteger<int> *shutdown);
    ~InboundSession() override = default;

    void run() override;

private:
    enum class PrepareResult { Failed, Ready, Completed };

    QString peerText() const;
    QString displayPath() const;

    bool handshake(QJsonObject *frame, bool *isRequest, QString *code, QString *message);
    bool readRequest(QJsonObject *request, QString *code, QString *message);
    bool parseRequest(const QJsonObject &obj, QString *code, QString *message);
    PrepareResult preparePush(const QJsonObject &request, QString *code, QString *message);
    PrepareResult preparePull(const QJsonObject &request, QString *code, QString *message);
    bool receiveLoop(QString *code, QString *message);
    bool serveLoop(QString *code, QString *message);
    bool serveList(QString *code, QString *message);
    bool finishReceive(const QJsonObject &done, QString *code, QString *message);

    /** 提交成功后按「最终新增字节」更新配额占用 */
    void accountCommittedBytes();
    /** 推送请求携带了 mt 时，把最终文件 mtime 回写为源文件时间 */
    void applyRequestMtime();
    /** 处理 op=delete：删除 store-dir 内的普通文件（幂等），返回是否成功 */
    bool serveDelete(QString *code, QString *message);
    /** 处理 op=rmdir：删除 store-dir 内的空目录（幂等；非空/不存在按 skipped 返回） */
    bool serveRmdir(QString *code, QString *message);

    /** 先过全局令牌桶、再过本会话令牌桶 */
    void throttle(qint64 bytes);

    bool hashWithBeats(const QString &path, const QString &stage, QString *hash,
                       QString *error);
    bool sendBeatIfDue(const QString &stage, qint64 done, qint64 total);
    bool updateMeta(bool force, QString *error);

    bool waitForData(QString *code, QString *message);
    bool readControlLine(QByteArray *line, QString *code, QString *message);
    bool readPayload(qint64 length, QByteArray *payload, QString *code, QString *message);
    bool writeBytes(const QByteArray &bytes, QString *error);
    bool sendJson(const QJsonObject &object, QString *error);
    bool sendDataFrame(const QByteArray &payload, qint64 offset, qint64 seq, QString *error);
    bool flushSocket(QString *error);
    bool sendErrorAndClose(const QString &code, const QString &message, bool retryable);
    bool sendOk(bool skipped, bool verified);
    void logFileDone(const QString &status, const QString &code = QString()) const;
    void logListDone(const QString &status, const QString &code = QString()) const;

    qintptr m_descriptor;
    ServerConfig m_config;
    RateLimiter m_taskLimiter; // 本会话（单连接）限速
    FileLockRegistry *m_locks;
    TransferStats *m_stats;
    QAtomicInteger<int> *m_active;
    QAtomicInteger<int> *m_shutdown;

    QTcpSocket *m_socket = nullptr;
    SdkFileTransport m_transport;
    QByteArray m_pendingPayload;
    bool m_hasPendingPayload = false;

    QFile m_file;
    FileLockRegistry::Guard m_lock;

    QString m_id;
    QString m_requestPath;
    QString m_finalPath;
    QString m_finalRelPath; // 相对 store-dir 的路径（目录配额匹配）
    QString m_partPath;
    QString m_expectedSha;
    qint64 m_expectedSize = 0;
    qint64 m_replacedBytes = 0; // 目标已存在时被覆盖的字节数（配额回算）
    qint64 m_startOffset = 0;
    qint64 m_written = 0;
    qint64 m_expectOffset = 0;
    FileService::BlockMap m_blocks;
    QVector<qint64> m_blockPos; // 多段并行：每块已接收字节数
    int m_parallel = 1;         // 协商后的并行段数（1=串行）
    bool m_blockMode = false;
    qint64 m_lastMetaOffset = 0;
    QElapsedTimer m_metaTimer;
    QElapsedTimer m_beatTimer;
    QElapsedTimer m_idleTimer;
    int m_protocolVersion = 1;
    bool m_pushMode = false;
    bool m_listMode = false;
    bool m_deleteMode = false; // op=delete（镜像同步删除多余文件）
    bool m_rmdirMode = false;  // op=rmdir（镜像同步清理空目录）
    bool m_listHash = false; // 清单请求要求附带文件 SHA-256
    bool m_overwrite = false;
    bool m_metaWritten = false;
    qint64 m_requestMtimeMs = -1; // 推送请求可选携带的源文件 mtime（提交后回写）
    qint64 m_frames = 0;
    int m_listCount = 0;
};
