#pragma once

#include <QHash>
#include <QJsonArray>
#include <QMutex>
#include <QString>
#include <QStringList>
#include <QThread>
#include <QVector>

#include "serverconfig.h"

class FileLockRegistry;
class TaskPlanner;
struct TransferStats;

/** 一次 Web 端发起的节点间传输 */
struct TransferRequest {
    QString action;     // push / pushDir / pull / pullDir / sync
    QString peerId;
    QString peerName;
    QString host;
    quint16 port = 9600;
    QString localPath;  // 本地绝对路径（push 源 / pull、sync 目标）
    QString remotePath; // 相对对端存储根目录的路径
    bool deleteExtras = false; // sync 时镜像删除对端多余文件
    bool overwrite = false;
};

/**
 * Web 传输管理器：把推送 / 拉取 / 目录同步包装成可观测的后台任务。
 *
 *   - 独立线程 + 事件循环，内部复用 TaskPlanner / OutboundTask（含握手、续传、CRC/SHA 与自动重试）；
 *   - 通过 OutboundConfig 的进度回调把实时字节数、当前文件、成功/失败计数写回任务表；
 *   - 同时最多 3 个传输在跑，其余排队；Web 端轮询 snapshot() 展示进度。
 */
class TransferManager : public QThread
{
    Q_OBJECT
public:
    explicit TransferManager(const ServerConfig &config, QObject *parent = nullptr);
    ~TransferManager() override;

    void stop();

    /** 提交任务，返回任务 ID；参数不合法时返回空串并给出 error */
    QString submit(const TransferRequest &request, QString *error);
    bool cancel(const QString &id);
    QJsonArray snapshot() const;

protected:
    void run() override;

private:
    struct Job {
        QString id;
        QString action;
        QString peerId;
        QString peerName;
        QString host;
        quint16 port = 9600;
        QString localPath;
        QString remotePath;
        bool deleteExtras = false;
        bool overwrite = false;
        QString state; // queued / running / done / failed / cancelled
        qint64 done = 0;
        qint64 total = 0;
        QString currentFile;
        int filesOk = 0;
        int filesSkipped = 0;
        int filesFailed = 0;
        QString message;
        qint64 createdMs = 0;
        qint64 startedMs = 0;
        qint64 endedMs = 0;
    };

    void startJob(const QString &id);
    void finishJob(const QString &id, TaskPlanner *planner);
    void startNext();

    ServerConfig m_config;
    FileLockRegistry *m_locks = nullptr;
    TransferStats *m_stats = nullptr;

    mutable QMutex m_mutex;
    QHash<QString, Job> m_jobs;
    QStringList m_queue;
    QHash<QString, TaskPlanner *> m_running;
    int m_active = 0;
};
