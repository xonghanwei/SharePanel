#pragma once

#include <QAtomicInteger>
#include <QMutex>
#include <QObject>
#include <QString>
#include <QStringList>
#include <QThreadPool>
#include <QVector>

#include <functional>

#include "ratelimiter.h"
#include "serverconfig.h"

class FileLockRegistry;
class FileIndex;
class OutboundTask;
struct CliOptions;

/** 单个出站任务 */
struct OutboundJob {
    enum class Op { Send, Pull, SendDir, PullDir, FtpUpload, FtpDownload, FtpUploadDir, FtpDownloadDir };
    Op op = Op::Send;
    QString localPath;  // send/sendDir: 本地源路径；pull/pullDir: 本地目标路径
    QString remotePath; // send/sendDir: 对端保存路径；pull/pullDir: 对端路径
    // pull-dir 增量判定后确认需要更新的文件：允许覆盖已存在的本地文件，并绕过索引跳过。
    bool overwrite = false;
    // pull-dir 清单携带的对端修改时间（毫秒）；提交后回写到本地文件以保持增量判据稳定。
    qint64 remoteMtimeMs = -1;
    // 目录内排序用的键（--order-by）：发送侧取本地实际大小/时间，拉取侧取对端清单值。
    qint64 sortSize = -1;
    qint64 sortMtimeMs = -1;
    // 相对同步根的路径（目录子任务专用，P21 目录限速规则匹配用）。
    QString relPath;
    // FTP 目录上传子任务：上传前自动创建远端父目录（P23）。
    bool makeRemoteDir = false;

    bool isDirectory() const
    {
        return op == Op::SendDir || op == Op::PullDir || op == Op::FtpUploadDir
               || op == Op::FtpDownloadDir;
    }
    bool isFtp() const
    {
        return op == Op::FtpUpload || op == Op::FtpDownload || op == Op::FtpUploadDir
               || op == Op::FtpDownloadDir;
    }
    bool isFtpDirectory() const
    {
        return op == Op::FtpUploadDir || op == Op::FtpDownloadDir;
    }
};

/** 目录任务内文件子任务的执行顺序（P20） */
enum class OutboundOrder { Name, Size, Mtime };


/** 出站配置（只读） */
struct OutboundConfig {
    QString host;
    quint16 port = 9600;
    int timeoutSecs = 30;
    int chunkSize = 65536;
    int protoVersion = 3;
    int parallelBlocks = 1; // 块级多段并行段数（1=串行）
    QString authKey; // 非空表示握手时使用 HMAC-SHA256 鉴权
    int retries = 3;
    bool resume = true;
    bool overwrite = false;
    bool failFast = false;
    QStringList includePatterns; // 目录同步包含规则（空表示全部）
    QStringList excludePatterns; // 目录同步排除规则
    bool followLinks = false;    // 目录扫描是否跟随符号链接
    bool syncHash = false;       // pull-dir 是否用 SHA-256 判定增量
    bool remoteCheck = false;    // send-dir 推送前先比对远端清单，跳过已是最新的文件
    bool deleteExtras = false;   // 镜像删除：send-dir 删远端多余文件（需 --remote-check），pull-dir 删本地多余文件
    bool dryRun = false;         // 预览镜像删除：只输出待删清单，不实际删除
    FileIndex *index = nullptr;     // 进程内文件索引（拉取去重，可为空）
    RateLimiter *limiter = nullptr; // 全局限速器（与入站共享，可为空）
    int perTaskRate = 0;            // 单任务/单连接限速（字节/秒），0 表示不限制
    int dirParallel = 1;            // 单个目录任务内并发传输的文件数（1=顺序，保持旧行为）
    OutboundOrder orderBy = OutboundOrder::Name; // 目录内文件执行顺序（P20）
    bool orderDesc = false;                      // 目录内文件顺序是否降序（P20）
    QVector<DirRateRule> dirRates;               // 目录级限速规则（--limit-rate-dir，P21）

    // FTP 客户端（P22）
    QString ftpHost;
    quint16 ftpPort = 21;
    QString ftpUser = QStringLiteral("anonymous");
    QString ftpPassword = QStringLiteral("anonymous");
    int ftpTimeoutSecs = 30;

    // FTP 客户端增强（P23）
    bool ftpUploadResume = false; // 允许从远端已有长度续传
    bool ftpDelete = false;       // 目录镜像删除
    bool ftpActive = false;       // 主动模式（PORT/EPRT）
    int ftpTls = 0;               // 0=明文 1=显式 2=隐式
    bool ftpTlsInsecure = false;  // 跳过证书校验
    QString ftpCaFile;            // 追加 CA（PEM）

    // Web 传输进度回调（TransferManager 注入；目录子任务继承同一份配置）
    std::function<void(qint64 done, qint64 total, const QString &file)> progressCallback;
    std::function<void(const QString &status, const QString &file, const QString &code)> fileCallback;
};

/** 把 CLI 的 --send/--pull/--op 转成任务清单；失败返回 false（参数错误，退出码 1） */
bool buildOutboundJobs(const CliOptions &options, QVector<OutboundJob> *jobs, QString *error);

/**
 * 目录同步的 glob 过滤（P15）。
 * 规则作用于相对同步根目录的路径（'/' 分隔）：
 *   '*'  匹配单个路径段内的任意字符；'**' 跨目录；'?' 匹配单个非 '/' 字符。
 * 不含 '/' 的规则同时匹配任意层级的文件名；命中的目录规则也作用于其后代。
 */
namespace PathFilter {
bool matches(const QString &pattern, const QString &relative);
/** includes 为空表示全部通过；excludes 优先于 includes */
bool accepts(const QStringList &includes, const QStringList &excludes, const QString &relative);
} // namespace PathFilter

/**
 * 出站任务调度：最多 maxOutbound 个任务并行；
 * 通过 allFinished 通知主线程全部完成。
 */
class TaskPlanner : public QObject
{
    Q_OBJECT
public:
    TaskPlanner(const OutboundConfig &config, int maxOutbound, FileLockRegistry *locks,
                TransferStats *stats, QObject *parent = nullptr);
    ~TaskPlanner() override;

    bool setJobs(const QVector<OutboundJob> &jobs, QString *error);
    void start();
    void cancel(int waitMs);

    bool isCancelled() const { return m_shutdown.loadAcquire() != 0; }
    bool isDone() const;
    int taskCount() const { return m_tasks.size(); }
    int aggregateExitCode() const;
    /** 最近一个任务的消息（失败原因），供 Web 传输面板展示 */
    QString lastMessage() const;
    int maxOutbound() const { return m_pool ? m_pool->maxThreadCount() : 1; }
    bool isSchedulingStopped() const { return m_stopScheduling; }

    /** 目录内子任务的并发：安全提交到本出站池；shutdown/fail-fast 时返回 false */
    bool scheduleWorker(OutboundTask *worker);
    /** 父任务释放自己占的线程，让子任务能进池 */
    void releaseThreadForChildren();
    /** 父任务拿回线程（子任务全部完成后调用） */
    void reserveThreadForParent();

    /** 由 OutboundTask 在工作线程调用 */
    void notifyFinished(OutboundTask *task);

signals:
    void allFinished();

private:
    OutboundConfig m_config;
    FileLockRegistry *m_locks = nullptr;
    TransferStats *m_stats = nullptr;
    QThreadPool *m_pool = nullptr;
    QVector<OutboundTask *> m_tasks;
    mutable QMutex m_mutex;
    QAtomicInteger<int> m_pending;
    QAtomicInteger<int> m_shutdown;
    int m_scheduled = 0;
    bool m_started = false;
    bool m_stopScheduling = false;
    bool m_done = false;
};
