#pragma once

#include <QHash>
#include <QList>
#include <QObject>
#include <QString>

#include "clioptions.h"

class TransferClient;

/** 单个批量任务的状态 */
enum class BatchTaskStatus { Waiting, Running, Paused, Completed, Failed, Cancelled };

/** 批量队列中的一个任务：send 推送本地文件，pull 拉取远端文件到本地 */
struct BatchTask {
    QString id;                // QUuid
    QString op;                // "send" / "pull"
    QString localPath;         // send：源文件绝对路径；pull：本地保存路径
    QString remotePath;        // send：远端相对路径（默认 basename）；pull：远端相对路径
    qint64 size = 0;           // send 用本地大小；pull 待 ready 后更新
    qint64 transferred = 0;
    double speedBps = 0.0;
    BatchTaskStatus status = BatchTaskStatus::Waiting;
    QString message;           // 失败原因/完成摘要
    int exitCode = 0;
};

/** 批量传输的连接与调度配置 */
struct BatchConfig {
    QString host = QStringLiteral("127.0.0.1");
    quint16 port = 9600;
    bool overwrite = false;
    bool resume = true;
    int timeoutSecs = 30;
    int chunkSize = 65536;
    int maxConcurrent = 2;     // 1~4，默认 2
};

/**
 * 多文件批量传输管理器：
 * - 按入队顺序调度，并发数受 BatchConfig::maxConcurrent 限制（1~4）；
 * - 每个任务新建一个 TransferClient，文件内容全程流式分块，不缓存；
 * - 支持暂停/继续（依赖服务端与本地 .part 续传）、取消与清空已完成。
 */
class BatchTransferManager : public QObject
{
    Q_OBJECT
public:
    explicit BatchTransferManager(QObject *parent = nullptr);

    void setConfig(const BatchConfig &cfg);
    BatchConfig config() const;

    /** 入队一个推送任务；remotePath 为空时取本地文件名作为远端相对路径 */
    QString enqueueSend(const QString &localPath, const QString &remotePath = QString());
    /** 入队一个拉取任务；本地保存为 localDir/<远端文件名> */
    QString enqueuePull(const QString &remotePath, const QString &localDir);

    QList<BatchTask> tasks() const;
    BatchTask task(const QString &id) const;

    void start();
    void pauseAll();
    void resumeAll();
    void cancelTask(const QString &id);
    void cancelAll();
    void clearFinished();

    bool isRunning() const;
    bool isPaused() const;

signals:
    void taskAdded(const QString &id);
    void taskUpdated(const QString &id);                       // 状态/进度/信息变化
    void taskProgress(const QString &id, qint64 transferred, qint64 total, double bps);
    void taskFinished(const QString &id, int status, const QString &message);
    void batchFinished(int completed, int failed, int cancelled);
    void logLine(const QString &line);                          // 带 [HH:mm:ss] 前缀

private:
    int indexOf(const QString &id) const;
    void schedule();
    void startTask(int index);
    void onClientFinished(const QString &id, TransferClient *client, int exitCode,
                          const QString &summary);
    void maybeFinishBatch();
    CliOptions buildOptions(const BatchTask &t) const;
    void emitLog(const QString &text);
    static QString formatSize(qint64 bytes);
    static QString displayName(const BatchTask &t);

private:
    QList<BatchTask> m_tasks;
    QHash<QString, TransferClient *> m_active;
    BatchConfig m_config;

    bool m_running = false;
    bool m_paused = false;
    bool m_batchNotified = false;
    bool m_scheduling = false;
};
