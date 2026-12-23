#pragma once

#include <QAtomicInteger>
#include <QByteArray>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QJsonObject>
#include <QObject>
#include <QRunnable>
#include <QString>
#include <QVector>

#include "filelockregistry.h"
#include "fileservice.h"
#include "ratelimiter.h"
#include "sdk_transport.h"
#include "taskplanner.h"

class QTcpSocket;
class FtpClient;

/**
 * 出站任务：一次构造，内部完成「连接 → 握手 → 传输 → 校验/提交」以及重试。
 * 每个任务在工作线程内创建自己的 QTcpSocket，全程阻塞 I/O。
 *
 * 目录任务（--send-dir/--pull-dir）在同一工作线程内先展开清单，
 * 再对每个文件复用单文件流程（每个文件独立连接）；--dir-parallel > 1 时
 * 目录内的多个文件任务并发执行，父任务只负责展开、聚合与收尾。P20 起目录内
 * 并发子任务复用 TaskPlanner 出站池，不额外开线程。
 */
class OutboundTask : public QObject, public QRunnable
{
    Q_OBJECT
public:
    OutboundTask(int index, const OutboundJob &job, const OutboundConfig &config,
                 FileLockRegistry *locks, TransferStats *stats, TaskPlanner *planner,
                 QAtomicInteger<int> *abortFlag = nullptr, RateLimiter *dirLimiter = nullptr,
                 QObject *parent = nullptr);

    void run() override;

    /**
     * 目录内并发子任务：只执行单文件流程（含重试），不通知 planner、不结束进度行。
     * abortFlag 非空且已被置位（--fail-fast 已触发或进程正在退出）时直接返回，
     * 此时 started() 仍为 false，不参与目录统计。结束时 emit workerDone(this)。
     */
    void runIsolated();
    bool started() const { return m_started; }

    int index() const { return m_index; }
    bool success() const { return m_success; }
    bool skipped() const { return m_skipped; }
    int exitCode() const { return m_exitCode; }
    QString errorCode() const { return m_errorCode; }
    QString message() const { return m_message; }

signals:
    /** 目录内并发子任务结束时发射，父任务（QueuedConnection）用来推进窗口 */
    void workerDone(OutboundTask *worker);

private:
    enum class AttemptResult { Success, Failure, Restart };

    struct RemoteEntry {
        QString path;
        qint64 size = 0;
        qint64 mtimeMs = -1; // 对端未提供时为 -1（旧服务端）
        QString sha256;      // 仅在 --sync-hash 时由对端计算
    };

    void runSingle();
    void runDirectory();
    /** 按 --order-by/--order-desc 对目录内实际待传文件排序（P20） */
    void sortChildren(const OutboundJob &dirJob, QVector<OutboundJob> *children) const;
    void resetFileState();
    bool buildSendDirChildren(const OutboundJob &dirJob, QVector<OutboundJob> *children,
                              QString *code, int *exitCode, QString *message);
    bool filterUpToDateSendChildren(const OutboundJob &dirJob, QVector<OutboundJob> *children,
                                    QString *code, int *exitCode, QString *message);
    /** 删除远端多余文件（--send-dir --remote-check --delete）；返回删除成功的数量 */
    bool deleteRemoteExtras(const OutboundJob &dirJob, int *deletedCount,
                            QVector<QString> *deletedRel, QString *code, int *exitCode,
                            QString *message);
    /** 单个远端文件删除（op=delete，幂等）；didDelete 为 false 表示目标本就不存在 */
    bool deleteRemoteFile(const QString &remotePath, bool *didDelete, QString *code, int *exitCode,
                          QString *message);
    /** 清理远端因删除文件而变空的目录（op=rmdir，深到浅，非空目录由服务端保留） */
    void pruneRemoteEmptyDirs(const QString &remoteRoot, const QVector<QString> &deletedRel,
                              int *removedDirs);
    /** 单个远端目录删除（op=rmdir，幂等）；didRemove 为 false 表示不存在或非空 */
    bool rmdirRemote(const QString &remotePath, bool *didRemove, QString *code, int *exitCode,
                     QString *message);
    /** 清理本地因删除文件而变空的目录（深到浅，非空目录保留） */
    void pruneLocalEmptyDirs(const QString &root, const QVector<QString> &removedRel,
                             int *removedDirs);
    /** --dry-run：输出一条待删除计划（[DELETE_PLAN]） */
    void logDeletePlan(const OutboundJob &dirJob, const QString &type,
                       const QString &path) const;
    bool fetchListingWithRetry(const OutboundJob &dirJob, QVector<RemoteEntry> *entries,
                               QString *code, int *exitCode, QString *message);
    bool fetchListing(const QString &remoteDir, QVector<RemoteEntry> *entries, QString *code,
                      int *exitCode, QString *message, bool *retryable);
    bool buildPullDirChildren(const OutboundJob &dirJob, const QVector<RemoteEntry> &entries,
                              QVector<OutboundJob> *children, QString *code, int *exitCode,
                              QString *message);
    /** FTP 目录上传展开（P23）：建远端目录 + 递归扫描本地文件；--ftp-delete 时收集远端多余文件 */
    bool buildFtpUploadDirChildren(const OutboundJob &dirJob, QVector<OutboundJob> *children,
                                   QString *code, int *exitCode, QString *message);
    /** FTP 目录下载展开（P23）：MLSD/LIST 递归列目录 + 建本地目录；--ftp-delete 时收集本地多余文件 */
    bool buildFtpDownloadDirChildren(const OutboundJob &dirJob, QVector<OutboundJob> *children,
                                     QString *code, int *exitCode, QString *message);
    /** 递归列远端目录树；files/dirs 的 path 均为相对 root 的路径 */
    bool listFtpTree(FtpClient &client, const QString &remoteRoot, const QString &rel, int depth,
                     QVector<RemoteEntry> *files, QVector<QString> *dirs, QString *code,
                     QString *message);
    /** 删除远端多余文件并清理空目录（FTP 目录上传 --ftp-delete） */
    bool deleteFtpRemoteExtras(const OutboundJob &dirJob, int *deletedCount, int *deletedDirs,
                               QString *code, int *exitCode, QString *message);
    /** 删除本地多余文件并清理空目录（FTP 目录下载 --ftp-delete） */
    bool deleteFtpLocalExtras(const OutboundJob &dirJob, int *deletedCount, int *deletedDirs);

    void execute();
    /** FTP 单文件上传/下载（P22）：独立的重试循环，不经过自有协议握手 */
    void executeFtp();
    bool initTask(QString *error);
    AttemptResult attempt();
    AttemptResult ftpAttempt();
    AttemptResult failAttempt(const QString &code, int exitCode, bool retryable,
                              const QString &message);

    bool connectTarget(QTcpSocket *socket, QString *error);
    bool authenticate(QString *error);
    bool sendRequest(QTcpSocket *socket, bool sending, qint64 offset, const QString &blocks,
                     qint64 blockSize, qint64 metaSize, const QString &metaSha, QString *error);
    bool waitReady(QJsonObject *ready, QString *error);
    AttemptResult pushLoop(const QJsonObject &ready);
    AttemptResult pullLoop(const QJsonObject &ready);
    bool verifyAndCommitPull(QString *message);
    bool sendOkFrame(QString *error);
    bool sendCancelAndClose(const QString &reason);

    bool waitReadable();
    void ensureTransport();
    bool readLine(QByteArray *line, QString *error);
    bool readPayload(qint64 length, QByteArray *payload, QString *error);
    bool writeBytes(const QByteArray &bytes, QString *error);
    bool sendJson(const QJsonObject &object, QString *error);
    bool flushSocket(QString *error);
    bool hashWithBeats(const QString &path, const QString &stage, QString *hash, QString *error);
    bool sendBeatIfDue(const QString &stage, qint64 done, qint64 total);
    bool updateMeta(bool force, QString *error);
    bool sleepInterruptible(int ms);
    /** 先过全局令牌桶、再过本任务令牌桶 */
    void throttle(qint64 bytes);
    QString displayTarget() const;
    void logProgress(qint64 done, qint64 total, bool force = false);
    void logFileDone(const QString &status, const QString &code = QString()) const;
    void logDirDone(const OutboundJob &dirJob, int files, int ok, int skipped, int failed,
                    int deleted = 0, int planned = 0, int dirs = 0) const;

    int m_index;
    OutboundJob m_job;
    OutboundConfig m_config;
    RateLimiter m_taskLimiter; // 本任务（单连接）限速
    RateLimiter *m_dirLimiter = nullptr; // 目录级共享限速器（P21，生命周期由目录任务持有）
    FileLockRegistry *m_locks;
    TransferStats *m_stats;
    TaskPlanner *m_planner;
    QAtomicInteger<int> *m_abortFlag = nullptr; // 目录内并发：失败即停的标志（可为空）
    bool m_started = false;                      // 并发子任务是否真正开始执行

    QTcpSocket *m_socket = nullptr;
    SdkFileTransport m_transport;
    QByteArray m_pendingPayload;
    bool m_hasPendingPayload = false;
    QFile m_file;
    FileLockRegistry::Guard m_lock;

    QString m_id;
    QString m_finalPath;
    QString m_partPath;
    QString m_expectedSha;
    qint64 m_expectedSize = 0;
    qint64 m_ftpBytes = 0; // FTP 本次实际传输字节数（计入统计）
    qint64 m_written = 0;
    qint64 m_expectOffset = 0;
    FileService::BlockMap m_blocks;
    QVector<qint64> m_blockPos; // 多段并行：每块已处理字节数
    int m_parallel = 1;         // 协商后的并行段数（1=串行）
    bool m_blockMode = false;
    qint64 m_lastMetaOffset = 0;
    qint64 m_frames = 0;
    QElapsedTimer m_idleTimer;
    QElapsedTimer m_beatTimer;
    QElapsedTimer m_metaTimer;
    QElapsedTimer m_progressTimer;
    QElapsedTimer m_speedTimer;
    qint64 m_speedBytes = 0;
    bool m_protoV1 = false;
    bool m_handshakeDone = false;
    bool m_metaWritten = false;
    bool m_success = false;
    bool m_skipped = false;
    bool m_forceRestart = false;
    int m_exitCode = 0;
    QString m_errorCode;
    QString m_message;
    bool m_retryable = false;
    int m_planSkipped = 0; // 目录展开阶段被过滤或已是最新的条目数
    int m_planDeleted = 0; // 展开阶段镜像删除的本地多余文件数（pull-dir --delete）
    int m_planPlanned = 0;      // --dry-run 预览到的待删除条目数
    int m_planDeletedDirs = 0;  // 镜像删除后清理掉的空目录数
    QVector<RemoteEntry> m_remoteExtras; // --delete：远端存在而本地没有（且未被过滤）的文件
    QVector<QString> m_localExtras;      // FTP 目录下载时本地多余文件的相对路径
};
