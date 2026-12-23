#include "outbound_task.h"

#include "fileindex.h"
#include "fileservice.h"
#include "ftpclient.h"
#include "log.h"
#include "protocol.h"
#include "ratelimiter.h"

#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QFileInfo>
#include <QHash>
#include <QHostAddress>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSet>
#include <QTcpSocket>
#include <QThread>
#include <QThreadPool>

#include <algorithm>

namespace {

constexpr int kWaitSliceMs = 250;
constexpr int kBeatIntervalMs = 3000;
constexpr int kProgressIntervalMs = 2000;
constexpr int kMetaFlushMs = 2000;
constexpr qint64 kMetaFlushBytes = 16LL * 1024 * 1024;
constexpr int kMaxDirParallel = 16; // 目录内并发上限（与 --dir-parallel 校验一致）

QString formatBytes(qint64 bytes)
{
    if (bytes < 1024)
        return QStringLiteral("%1 B").arg(bytes);
    if (bytes < 1024LL * 1024)
        return QStringLiteral("%1 KB").arg(QString::number(bytes / 1024.0, 'f', 1));
    if (bytes < 1024LL * 1024 * 1024)
        return QStringLiteral("%1 MB").arg(QString::number(bytes / 1048576.0, 'f', 1));
    return QStringLiteral("%1 GB").arg(QString::number(bytes / 1073741824.0, 'f', 1));
}

int exitCodeForError(const QString &code)
{
    if (code == QLatin1String("timeout"))
        return 6;
    if (code == QLatin1String("busy") || code == QLatin1String("busy_file"))
        return 8;
    if (code == QLatin1String("hash_mismatch") || code == QLatin1String("frame_corrupt"))
        return 5;
    if (code == QLatin1String("no_space"))
        return 4;
    if (code == QLatin1String("aborted"))
        return 7;
    if (code == QLatin1String("quota_exceeded"))
        return 9;
    return 3;
}

int backoffMs(const QString &code, int retryIndex)
{
    int base = 1000;
    if (code == QLatin1String("busy") || code == QLatin1String("busy_file"))
        base = 2000;
    else if (code == QLatin1String("hash_mismatch"))
        base = 500;
    const int delay = base << qMin(retryIndex, 3);
    return qMin(delay, 8000);
}

/** FTP 错误码 → 退出码（与自有协议保持同一套：2 网络、6 超时、3 协议/鉴权、4 本地/已存在） */
int ftpExitCode(const QString &code)
{
    if (code == QLatin1String("network"))
        return 2;
    if (code == QLatin1String("timeout"))
        return 6;
    if (code == QLatin1String("aborted"))
        return 7;
    if (code == QLatin1String("exists") || code == QLatin1String("local_error")
        || code == QLatin1String("no_space"))
        return 4;
    return 3;
}

bool ftpRetryable(const QString &code)
{
    return code == QLatin1String("network") || code == QLatin1String("timeout");
}

/**
 * 符号链接的 QFileInfo::size() 在 Windows 上可能返回 0；
 * 按需解析到最终目标，保证大小/时间与真实内容一致。
 */
QFileInfo contentInfo(const QString &path)
{
    const QFileInfo info(path);
    if (info.isSymLink()) {
        const QString target = info.canonicalFilePath();
        if (!target.isEmpty()) {
            const QFileInfo resolved(target);
            if (resolved.exists())
                return resolved;
        }
    }
    return info;
}

/** 拼接对端相对路径：base 为空时直接用 rel，否则 base + "/" + rel */
QString joinRemote(const QString &base, const QString &rel)
{
    QString trimmed = base;
    while (trimmed.endsWith(QLatin1Char('/')))
        trimmed.chop(1);
    if (trimmed.isEmpty())
        return rel;
    return trimmed + QLatin1Char('/') + rel;
}

/** FTP 目录递归的层数上限（防御服务器端目录环） */
constexpr int kMaxFtpDepth = 64;

/** 由出站配置生成 FTP 客户端配置（P22/P23） */
FtpConfig makeFtpConfig(const OutboundConfig &config)
{
    FtpConfig ftp;
    ftp.host = config.ftpHost;
    ftp.port = config.ftpPort;
    ftp.user = config.ftpUser;
    ftp.password = config.ftpPassword;
    ftp.timeoutSecs = config.ftpTimeoutSecs;
    ftp.tls = config.ftpTls == 2 ? FtpConfig::Tls::Implicit
                                 : (config.ftpTls == 1 ? FtpConfig::Tls::Explicit
                                                       : FtpConfig::Tls::None);
    ftp.tlsInsecure = config.ftpTlsInsecure;
    ftp.tlsCaFile = config.ftpCaFile;
    ftp.active = config.ftpActive;
    return ftp;
}

/** 远端路径的父目录（无 '/' 时返回空） */
QString remoteParent(const QString &path)
{
    const int slash = path.lastIndexOf(QLatin1Char('/'));
    if (slash <= 0)
        return slash == 0 ? QStringLiteral("/") : QString();
    return path.left(slash);
}

/** 规则路径的段数（"." 表示同步根，深度 0） */
int dirRuleDepth(const QString &relPath)
{
    if (relPath.isEmpty() || relPath == QLatin1String("."))
        return 0;
    return relPath.count(QLatin1Char('/')) + 1;
}

/** 规则是否命中该相对路径：按完整路径段做前缀匹配 */
bool dirRuleMatches(const QString &rulePath, const QString &relPath)
{
    if (rulePath.isEmpty() || rulePath == QLatin1String("."))
        return true;
    return relPath == rulePath || relPath.startsWith(rulePath + QLatin1Char('/'));
}

} // namespace

OutboundTask::OutboundTask(int index, const OutboundJob &job, const OutboundConfig &config,
                           FileLockRegistry *locks, TransferStats *stats, TaskPlanner *planner,
                           QAtomicInteger<int> *abortFlag, RateLimiter *dirLimiter,
                           QObject *parent)
    : QObject(parent),
      m_index(index),
      m_job(job),
      m_config(config),
      m_taskLimiter(config.perTaskRate),
      m_dirLimiter(dirLimiter),
      m_locks(locks),
      m_stats(stats),
      m_planner(planner),
      m_abortFlag(abortFlag)
{
    m_id = Protocol::newId();
    setAutoDelete(false);
}

void OutboundTask::run()
{
    // 目录内并发子任务：只跑单文件流程，由父任务聚合结果。
    if (m_abortFlag) {
        runIsolated();
        return;
    }

    m_progressTimer.start();
    m_speedTimer.start();

    if (m_job.isDirectory())
        runDirectory();
    else
        runSingle();

    Log::progressEnd();
    if (m_file.isOpen())
        m_file.close();
    m_planner->notifyFinished(this);
}

void OutboundTask::runIsolated()
{
    // --fail-fast 已触发或进程正在退出：保持未启动状态，不计入目录统计。
    if ((m_abortFlag && m_abortFlag->loadAcquire() != 0) || m_planner->isCancelled()) {
        emit workerDone(this);
        return;
    }

    m_started = true;
    m_progressTimer.start();
    m_speedTimer.start();
    runSingle();
    if (m_file.isOpen())
        m_file.close();

    if (!m_success && m_config.failFast && m_abortFlag)
        m_abortFlag->storeRelease(1);

    emit workerDone(this);
}

void OutboundTask::runSingle()
{
    const QString scope = Log::taskScope(m_index + 1);
    const bool download = m_job.op == OutboundJob::Op::Pull
                          || m_job.op == OutboundJob::Op::FtpDownload;

    if (m_planner->isCancelled()) {
        m_exitCode = 7;
        m_errorCode = QStringLiteral("aborted");
        m_message = QStringLiteral("进程正在退出");
    } else if (download && !m_config.overwrite && !m_job.overwrite && m_config.index
               && m_config.index->containsFile(m_job.localPath)) {
        // 启动扫描已收录或之前拉取过：直接跳过，不再建立连接。
        m_skipped = true;
        m_success = true;
        m_stats->skipped.fetchAndAddOrdered(1);
        Log::info(scope, QStringLiteral("文件索引命中，跳过拉取：%1")
                             .arg(QDir::toNativeSeparators(m_job.localPath)));
    } else if (m_job.isFtp()) {
        executeFtp();
    } else {
        execute();
    }

    // 回写对端 mtime：下次增量判定才不会把刚拉取的文件误判为过期。
    if (m_success && !m_skipped && download && m_job.remoteMtimeMs >= 0) {
        QFile target(m_job.localPath);
        if (target.open(QIODevice::ReadWrite))
            target.setFileTime(QDateTime::fromMSecsSinceEpoch(m_job.remoteMtimeMs),
                               QFileDevice::FileModificationTime);
    }

    if (m_success && download && m_config.index)
        m_config.index->add(m_job.localPath);

    if (m_success) {
        Log::info(scope, QStringLiteral("%1 完成：%2")
                             .arg(m_skipped ? QStringLiteral("跳过") : QStringLiteral("成功"),
                                  displayTarget()));
        logFileDone(m_skipped ? QStringLiteral("skipped") : QStringLiteral("ok"));
    } else {
        if (m_errorCode.isEmpty())
            m_errorCode = QStringLiteral("internal");
        if (m_message.isEmpty())
            m_message = QStringLiteral("任务失败");
        if (m_exitCode == 0)
            m_exitCode = 3;
        m_stats->failed.fetchAndAddOrdered(1);
        Log::warn(scope, QStringLiteral("失败 [%1] %2：%3")
                             .arg(m_errorCode, displayTarget(), m_message));
        logFileDone(QStringLiteral("failed"), m_errorCode);
    }
}

void OutboundTask::runDirectory()
{
    const OutboundJob dirJob = m_job;
    const QString scope = Log::taskScope(m_index + 1);

    QVector<OutboundJob> children;
    QString code;
    QString message;
    int exitCode = 0;

    m_planSkipped = 0;
    m_planDeleted = 0;
    m_planPlanned = 0;
    m_planDeletedDirs = 0;
    m_remoteExtras.clear();
    m_localExtras.clear();
    bool prepared = false;
    if (dirJob.op == OutboundJob::Op::SendDir) {
        prepared = buildSendDirChildren(dirJob, &children, &code, &exitCode, &message);
        // --remote-check：先取远端清单，已是最新的文件不再建立传输连接。
        // --overwrite 表示强制覆盖，跳过比对。
        if (prepared && m_config.remoteCheck && !m_config.overwrite)
            prepared = filterUpToDateSendChildren(dirJob, &children, &code, &exitCode, &message);
    } else if (dirJob.op == OutboundJob::Op::FtpUploadDir) {
        prepared = buildFtpUploadDirChildren(dirJob, &children, &code, &exitCode, &message);
    } else if (dirJob.op == OutboundJob::Op::FtpDownloadDir) {
        prepared = buildFtpDownloadDirChildren(dirJob, &children, &code, &exitCode, &message);
    } else {
        QVector<RemoteEntry> entries;
        prepared = fetchListingWithRetry(dirJob, &entries, &code, &exitCode, &message)
                   && buildPullDirChildren(dirJob, entries, &children, &code, &exitCode, &message);
    }

    // P20：排序发生在展开/过滤/增量判定/远端比对之后，只改变实际待传文件的执行顺序。
    sortChildren(dirJob, &children);

    int files = 0;
    int okCount = 0;
    int skippedCount = 0;
    int failedCount = 0;
    int firstExit = 0;
    QString firstCode;
    QString firstMessage;

    if (!prepared) {
        m_success = false;
        m_exitCode = exitCode != 0 ? exitCode : 3;
        m_errorCode = code.isEmpty() ? QStringLiteral("failed") : code;
        m_message = message.isEmpty() ? QStringLiteral("目录展开失败") : message;
        Log::warn(scope, QStringLiteral("目录展开失败 [%1] %2：%3")
                             .arg(m_errorCode, dirJob.localPath, m_message));
        logDirDone(dirJob, 0, 0, 0, 0);
        m_job = dirJob;
        return;
    }

    const int parallel = qBound(1, m_config.dirParallel, kMaxDirParallel);
    const int plannerSlots = m_planner->maxOutbound();
    // 父任务自己占用 planner 的 1 个槽（release 让出来、reserve 拿回），
    // 因此子任务最多可用 maxOutbound - 1 个槽；至少留 1 个（退化为顺序）。
    const int workerSlots = qMax(1, plannerSlots - 1);
    int actualParallel = qMin(parallel, workerSlots);

    // P21：目录级限速——每条规则一个令牌桶，生命周期覆盖本次目录任务的全部子任务；
    // 子任务按相对同步根的路径做最长前缀匹配，命中的桶由该目录下所有并发连接共享。
    QVector<RateLimiter *> dirLimiters;
    if (!m_config.dirRates.isEmpty()) {
        dirLimiters.reserve(m_config.dirRates.size());
        for (const DirRateRule &rule : m_config.dirRates)
            dirLimiters.append(new RateLimiter(rule.rate));
    }
    const auto limiterFor = [&](const QString &relPath) -> RateLimiter * {
        int bestDepth = -1;
        qint64 bestRate = 0;
        int bestIndex = -1;
        for (int i = 0; i < m_config.dirRates.size(); ++i) {
            const DirRateRule &rule = m_config.dirRates.at(i);
            if (!dirRuleMatches(rule.relPath, relPath))
                continue;
            const int depth = dirRuleDepth(rule.relPath);
            if (depth > bestDepth || (depth == bestDepth && rule.rate < bestRate)) {
                bestDepth = depth;
                bestRate = rule.rate;
                bestIndex = i;
            }
        }
        return bestIndex >= 0 ? dirLimiters.at(bestIndex) : nullptr;
    };

    if (actualParallel <= 1 || children.size() <= 1) {
        // 顺序路径：与 P18 完全一致，不创建额外线程。
        for (const OutboundJob &child : children) {
            if (m_planner->isCancelled())
                break;
            if (m_config.failFast && failedCount > 0)
                break;

            m_job = child;
            m_dirLimiter = limiterFor(child.relPath);
            resetFileState();
            runSingle();
            ++files;
            if (m_success) {
                if (m_skipped)
                    ++skippedCount;
                else
                    ++okCount;
            } else {
                ++failedCount;
                if (firstExit == 0) {
                    firstExit = m_exitCode;
                    firstCode = m_errorCode;
                    firstMessage = m_message;
                }
            }
        }
        m_dirLimiter = nullptr;
    } else {
        // P20：目录内并发子任务复用 planner 出站池，不额外开线程。
        // 父任务 release 自己的槽位让子任务能进池，事件循环在父任务线程内
        // 接收 workerDone（QueuedConnection）信号推进窗口。
        QAtomicInteger<int> abortFlag(0);
        m_planner->releaseThreadForChildren();

        QVector<OutboundTask *> workers;
        workers.reserve(children.size());
        for (const OutboundJob &child : children) {
            workers.append(new OutboundTask(m_index, child, m_config, m_locks,
                                            m_stats, m_planner, &abortFlag,
                                            limiterFor(child.relPath)));
        }

        QAtomicInteger<int> pendingChildren(0);
        QEventLoop eventLoop;
        int nextIndex = 0;

        // 每个子任务完成后都推进窗口：提交下一个待启动的 worker。
        // fail-fast 只阻止新 worker 提交，不主动退出事件循环——
        // 让在飞的子任务自然跑完，pendingChildren 归零且（全部已提交 或 fail-fast 触发）后 eventLoop 正常退出。
        const auto shouldStopSubmit = [&]() {
            return m_planner->isCancelled()
                   || abortFlag.loadAcquire() != 0
                   || m_planner->isSchedulingStopped();
        };
        for (OutboundTask *worker : workers) {
            connect(worker, &OutboundTask::workerDone, this,
                    [&](OutboundTask *) {
                        pendingChildren.fetchAndSubRelaxed(1);
                        while (nextIndex < workers.size()
                               && pendingChildren.loadAcquire() < actualParallel
                               && !shouldStopSubmit()) {
                            if (!m_planner->scheduleWorker(workers[nextIndex]))
                                break;
                            ++nextIndex;
                            pendingChildren.fetchAndAddRelaxed(1);
                        }
                        const bool allDone = pendingChildren.loadAcquire() == 0;
                        const bool allSubmitted = nextIndex >= workers.size();
                        if (allDone && (allSubmitted || shouldStopSubmit())) {
                            eventLoop.quit();
                        }
                    }, Qt::QueuedConnection);
        }

        // 填满第一个窗口。
        for (; nextIndex < qMin(actualParallel, workers.size()) && !shouldStopSubmit();
             ++nextIndex) {
            if (!m_planner->scheduleWorker(workers[nextIndex]))
                break;
            pendingChildren.fetchAndAddRelaxed(1);
        }

        if (pendingChildren.loadAcquire() > 0)
            eventLoop.exec();

        // 清理可能积压的 workerDone lambda。
        for (int i = 0; i < 8; ++i)
            eventLoop.processEvents();

        m_planner->reserveThreadForParent();

        for (OutboundTask *worker : workers) {
            if (worker->started()) {
                ++files;
                if (worker->success()) {
                    if (worker->skipped())
                        ++skippedCount;
                    else
                        ++okCount;
                } else {
                    ++failedCount;
                    if (firstExit == 0) {
                        firstExit = worker->exitCode() != 0 ? worker->exitCode() : 3;
                        firstCode = worker->errorCode();
                        firstMessage = worker->message();
                    }
                }
            }
            delete worker;
        }
    }

    m_job = dirJob;
    m_skipped = false;
    // 展开阶段被过滤或已是最新的条目同样计入 skipped 统计。
    skippedCount += m_planSkipped;
    if (m_planSkipped > 0)
        m_stats->skipped.fetchAndAddOrdered(m_planSkipped);

    // --delete：推送完成后删除远端多余文件（仅 send-dir --remote-check）。
    // pull-dir 的本地多余文件在展开阶段已处理，计入 m_planDeleted / m_planPlanned。
    int deletedCount = m_planDeleted;
    int plannedCount = m_planPlanned;
    int deletedDirs = m_planDeletedDirs;
    if (dirJob.op == OutboundJob::Op::SendDir && !m_remoteExtras.isEmpty()) {
        if (m_config.dryRun) {
            // --dry-run：只列出待删文件，不建立删除连接、不改动远端。
            for (const RemoteEntry &entry : m_remoteExtras) {
                logDeletePlan(dirJob, QStringLiteral("file"),
                              joinRemote(dirJob.remotePath,
                                         QDir::fromNativeSeparators(entry.path)));
                ++plannedCount;
            }
        } else {
            QVector<QString> deletedRel;
            QString delCode;
            QString delMessage;
            int delExit = 0;
            if (deleteRemoteExtras(dirJob, &deletedCount, &deletedRel, &delCode, &delExit,
                                   &delMessage)) {
                int pruned = 0;
                pruneRemoteEmptyDirs(dirJob.remotePath, deletedRel, &pruned);
                deletedDirs += pruned;
                if (deletedCount > 0)
                    Log::info(scope,
                              QStringLiteral("目录镜像删除完成：%1（删除 %2 个文件，清理 %3 个空目录）")
                                  .arg(dirJob.localPath)
                                  .arg(deletedCount)
                                  .arg(deletedDirs));
            } else {
                ++failedCount;
                if (firstExit == 0) {
                    firstExit = delExit;
                    firstCode = delCode;
                    firstMessage = delMessage;
                }
            }
        }
    }

    if (dirJob.op == OutboundJob::Op::FtpUploadDir && m_config.ftpDelete) {
        if (m_config.dryRun) {
            for (const RemoteEntry &entry : m_remoteExtras) {
                logDeletePlan(dirJob, QStringLiteral("file"),
                              joinRemote(dirJob.remotePath, entry.path));
                ++plannedCount;
            }
        } else {
            QString delCode;
            QString delMessage;
            int delExit = 0;
            int prunedDirs = 0;
            if (deleteFtpRemoteExtras(dirJob, &deletedCount, &prunedDirs, &delCode, &delExit,
                                      &delMessage)) {
                deletedDirs += prunedDirs;
                if (deletedCount > 0)
                    Log::info(scope,
                              QStringLiteral("FTP 目录镜像删除完成：%1（删除 %2 个文件，清理 %3 个空目录）")
                                  .arg(dirJob.remotePath)
                                  .arg(deletedCount)
                                  .arg(deletedDirs));
            } else {
                ++failedCount;
                if (firstExit == 0) {
                    firstExit = delExit;
                    firstCode = delCode;
                    firstMessage = delMessage;
                }
            }
        }
    }

    if (dirJob.op == OutboundJob::Op::FtpDownloadDir && m_config.ftpDelete) {
        if (m_config.dryRun) {
            const QDir localRoot(dirJob.localPath);
            for (const QString &rel : m_localExtras) {
                logDeletePlan(dirJob, QStringLiteral("file"), localRoot.absoluteFilePath(rel));
                ++plannedCount;
            }
        } else {
            int prunedDirs = 0;
            if (deleteFtpLocalExtras(dirJob, &deletedCount, &prunedDirs)) {
                deletedDirs += prunedDirs;
                if (deletedCount > 0)
                    Log::info(scope,
                              QStringLiteral("FTP 本地镜像删除完成：%1（删除 %2 个文件，清理 %3 个空目录）")
                                  .arg(dirJob.localPath)
                                  .arg(deletedCount)
                                  .arg(deletedDirs));
            } else {
                ++failedCount;
                if (firstExit == 0) {
                    firstExit = 4;
                    firstCode = QStringLiteral("local_error");
                    firstMessage = QStringLiteral("无法完成本地镜像删除：%1").arg(dirJob.localPath);
                }
            }
        }
    }

    if (failedCount == 0) {
        m_success = true;
        m_exitCode = 0;
        m_errorCode.clear();
        m_message.clear();
        QString doneText = QStringLiteral("目录完成：%1（文件 %2，传输 %3，跳过 %4）")
                               .arg(dirJob.localPath)
                               .arg(files)
                               .arg(okCount)
                               .arg(skippedCount);
        if (deletedCount > 0)
            doneText += QStringLiteral("，删除 %1").arg(deletedCount);
        if (deletedDirs > 0)
            doneText += QStringLiteral("，清理空目录 %1").arg(deletedDirs);
        if (plannedCount > 0)
            doneText += QStringLiteral("，待删除 %1（--dry-run）").arg(plannedCount);
        Log::info(scope, doneText);
    } else {
        m_success = false;
        m_exitCode = firstExit != 0 ? firstExit : 3;
        m_errorCode = firstCode.isEmpty() ? QStringLiteral("failed") : firstCode;
        m_message = firstMessage.isEmpty()
                        ? QStringLiteral("目录内 %1 个文件失败").arg(failedCount)
                        : firstMessage;
        Log::warn(scope, QStringLiteral("目录失败：%1（文件 %2，失败 %3，首个错误 [%4] %5）")
                             .arg(dirJob.localPath)
                             .arg(files)
                             .arg(failedCount)
                             .arg(m_errorCode, m_message));
    }

    logDirDone(dirJob, files, okCount, skippedCount, failedCount, deletedCount, plannedCount,
               deletedDirs);

    m_dirLimiter = nullptr;
    for (RateLimiter *limiter : dirLimiters)
        delete limiter;
}

void OutboundTask::resetFileState()
{
    m_lock = FileLockRegistry::Guard();
    if (m_file.isOpen())
        m_file.close();
    m_socket = nullptr;
    m_transport.reset();
    m_finalPath.clear();
    m_partPath.clear();
    m_expectedSha.clear();
    m_expectedSize = 0;
    m_written = 0;
    m_expectOffset = 0;
    m_blockMode = false;
    m_blocks = FileService::BlockMap();
    m_parallel = 1;
    m_blockPos.clear();
    m_lastMetaOffset = 0;
    m_frames = 0;
    m_speedBytes = 0;
    m_protoV1 = false;
    m_handshakeDone = false;
    m_metaWritten = false;
    m_success = false;
    m_skipped = false;
    m_forceRestart = false;
    m_exitCode = 0;
    m_errorCode.clear();
    m_message.clear();
    m_retryable = false;
}

void OutboundTask::sortChildren(const OutboundJob &dirJob, QVector<OutboundJob> *children) const
{
    if (children->size() < 2)
        return;

    const QDir root(dirJob.localPath);
    const OutboundOrder order = m_config.orderBy;
    const bool desc = m_config.orderDesc;
    const auto less = [&](const OutboundJob &a, const OutboundJob &b) {
        int cmp = 0;
        if (order == OutboundOrder::Size) {
            if (a.sortSize != b.sortSize)
                cmp = a.sortSize < b.sortSize ? -1 : 1;
        } else if (order == OutboundOrder::Mtime) {
            if (a.sortMtimeMs != b.sortMtimeMs)
                cmp = a.sortMtimeMs < b.sortMtimeMs ? -1 : 1;
        }
        // 主键相同（或按 name 排序）时按相对路径升序，保证结果确定。
        if (cmp == 0) {
            cmp = QString::compare(QDir::fromNativeSeparators(root.relativeFilePath(a.localPath)),
                                   QDir::fromNativeSeparators(root.relativeFilePath(b.localPath)),
                                   Qt::CaseSensitive);
        }
        return desc ? cmp > 0 : cmp < 0;
    };
    std::sort(children->begin(), children->end(), less);
}

bool OutboundTask::buildSendDirChildren(const OutboundJob &dirJob, QVector<OutboundJob> *children,
                                        QString *code, int *exitCode, QString *message)
{
    const QFileInfo info(dirJob.localPath);
    if (!info.exists() || !info.isDir()) {
        *code = QStringLiteral("local_error");
        *exitCode = 4;
        *message = QStringLiteral("本地目录不存在或不是目录：%1")
                       .arg(QDir::toNativeSeparators(dirJob.localPath));
        return false;
    }

    const QDir root(dirJob.localPath);
    QStringList files;
    const QDirIterator::IteratorFlags flags =
        QDirIterator::Subdirectories
        | (m_config.followLinks ? QDirIterator::FollowSymlinks : QDirIterator::NoIteratorFlags);
    QDirIterator it(dirJob.localPath, QDir::Files | QDir::Hidden | QDir::System, flags);
    while (it.hasNext()) {
        const QString path = it.next();
        if (path.endsWith(QLatin1String(".part")) || path.endsWith(QLatin1String(".part.meta")))
            continue;
        // 默认跳过符号链接（含指向文件的链接），--follow-links 时才按其目标推送。
        if (!m_config.followLinks && QFileInfo(path).isSymLink()) {
            ++m_planSkipped;
            continue;
        }
        const QString relative = QDir::fromNativeSeparators(root.relativeFilePath(path));
        if (!PathFilter::accepts(m_config.includePatterns, m_config.excludePatterns, relative)) {
            ++m_planSkipped;
            continue;
        }
        files.append(path);
    }
    std::sort(files.begin(), files.end());

    for (const QString &path : files) {
        const QString relative = QDir::fromNativeSeparators(root.relativeFilePath(path));
        const QFileInfo content = contentInfo(path);
        OutboundJob child;
        child.op = OutboundJob::Op::Send;
        child.localPath = path;
        child.remotePath = joinRemote(dirJob.remotePath, relative);
        child.relPath = relative;
        child.sortSize = content.size();
        child.sortMtimeMs = content.lastModified().toMSecsSinceEpoch();
        children->append(child);
    }
    return true;
}

bool OutboundTask::filterUpToDateSendChildren(const OutboundJob &dirJob,
                                              QVector<OutboundJob> *children, QString *code,
                                              int *exitCode, QString *message)
{
    m_remoteExtras.clear();
    if (children->isEmpty() && !m_config.deleteExtras)
        return true;

    QVector<RemoteEntry> entries;
    QString listCode;
    QString listMessage;
    int listExit = 0;
    if (!fetchListingWithRetry(dirJob, &entries, &listCode, &listExit, &listMessage)) {
        // 远端目录尚不存在：等价于空清单，按全量推送处理。
        if (listCode == QLatin1String("not_found"))
            return true;
        // 旧对端不支持 list：无法比对，退化为全量推送，保持对端可用。
        if (listCode == QLatin1String("unsupported")) {
            Log::warn(Log::taskScope(m_index + 1),
                      QStringLiteral("对端不支持目录清单，--remote-check 退化为全量推送"));
            return true;
        }
        *code = listCode;
        *exitCode = listExit;
        *message = listMessage;
        return false;
    }

    QHash<QString, RemoteEntry> remoteMap;
    remoteMap.reserve(entries.size());
    for (const RemoteEntry &entry : entries)
        remoteMap.insert(QDir::fromNativeSeparators(entry.path), entry);

    const QDir root(dirJob.localPath);
    // 本地受管集合（过滤后的 children）：镜像删除只对「远端有、本地无且未被规则排除」的条目生效。
    QSet<QString> localSet;
    if (m_config.deleteExtras) {
        for (const OutboundJob &child : *children)
            localSet.insert(QDir::fromNativeSeparators(root.relativeFilePath(child.localPath)));
    }
    QVector<OutboundJob> kept;
    kept.reserve(children->size());
    for (const OutboundJob &child : *children) {
        const QString relative = QDir::fromNativeSeparators(root.relativeFilePath(child.localPath));
        const auto it = remoteMap.constFind(relative);
        if (it == remoteMap.constEnd()) {
            kept.append(child);
            continue;
        }

        const QFileInfo localInfo = contentInfo(child.localPath);
        const RemoteEntry &entry = it.value();
        bool upToDate = false;
        bool hashed = false;
        if (m_config.syncHash && !entry.sha256.isEmpty() && localInfo.size() == entry.size) {
            QString localSha;
            QString hashError;
            if (FileService::computeSha256(child.localPath, &localSha, &hashError)
                && !localSha.isEmpty()) {
                upToDate = localSha.compare(entry.sha256, Qt::CaseInsensitive) == 0;
                hashed = true;
            }
        }
        if (!hashed && localInfo.size() == entry.size) {
            if (entry.mtimeMs < 0) {
                upToDate = true; // 旧对端不提供 mtime：退化为仅按大小判定
            } else {
                const qint64 localMs = localInfo.lastModified().toMSecsSinceEpoch();
                upToDate = qAbs(localMs - entry.mtimeMs) <= 2000;
            }
        }
        if (upToDate) {
            ++m_planSkipped;
            Log::debug(Log::taskScope(m_index + 1),
                       QStringLiteral("远端已是最新，跳过推送：%1").arg(relative));
            continue;
        }
        // 远端已存在但内容/时间不同：按文件允许覆盖，否则对端会以 exists 拒绝。
        OutboundJob updated = child;
        updated.overwrite = true;
        kept.append(updated);
    }

    *children = kept;

    if (m_config.deleteExtras) {
        for (const RemoteEntry &entry : entries) {
            const QString relative = QDir::fromNativeSeparators(entry.path);
            if (localSet.contains(relative))
                continue;
            // 被 --exclude/--include 规则排除的远端文件不受本次同步管理，保持原样。
            if (!PathFilter::accepts(m_config.includePatterns, m_config.excludePatterns, relative))
                continue;
            m_remoteExtras.append(entry);
        }
    }
    return true;
}

bool OutboundTask::deleteRemoteFile(const QString &remotePath, bool *didDelete, QString *code,
                                    int *exitCode, QString *message)
{
    *didDelete = false;
    QTcpSocket socket;
    m_socket = &socket;
    struct Guard {
        QTcpSocket **slot;
        ~Guard() { *slot = nullptr; }
    } guard{&m_socket};

    m_transport.reset();
    m_idleTimer.start();
    m_id = Protocol::newId();

    QString error;
    if (!connectTarget(&socket, &error)) {
        *code = QStringLiteral("network");
        *exitCode = 3;
        *message = error;
        return false;
    }
    if (!sendJson(Protocol::deleteRequestMessage(2, m_id, remotePath), &error)) {
        *code = QStringLiteral("network");
        *exitCode = 3;
        *message = error;
        return false;
    }

    while (true) {
        if (m_planner->isCancelled()) {
            *code = QStringLiteral("aborted");
            *exitCode = 7;
            *message = QStringLiteral("进程正在退出");
            return false;
        }
        QByteArray line;
        if (!readLine(&line, &error)) {
            *code = m_idleTimer.elapsed() >= qint64(m_config.timeoutSecs) * 1000
                        ? QStringLiteral("timeout")
                        : QStringLiteral("network");
            *exitCode = *code == QLatin1String("timeout") ? 6 : 3;
            *message = error;
            return false;
        }
        const QJsonObject obj = QJsonDocument::fromJson(line).object();
        const QString type = obj.value(QStringLiteral("t")).toString();
        if (type == QLatin1String("beat"))
            continue;
        if (type == QLatin1String("ok")) {
            // skipped=true 表示目标本就不存在（幂等），不算实际删除。
            *didDelete = !obj.value(QStringLiteral("skipped")).toBool(false);
            return true;
        }
        if (type == QLatin1String("error")) {
            *code = obj.value(QStringLiteral("code")).toString(QStringLiteral("internal"));
            *exitCode = exitCodeForError(*code);
            *message = obj.value(QStringLiteral("msg")).toString();
            return false;
        }
    }
}

bool OutboundTask::deleteRemoteExtras(const OutboundJob &dirJob, int *deletedCount,
                                      QVector<QString> *deletedRel, QString *code, int *exitCode,
                                      QString *message)
{
    *deletedCount = 0;
    deletedRel->clear();
    const QString scope = Log::taskScope(m_index + 1);
    for (const RemoteEntry &entry : m_remoteExtras) {
        if (m_planner->isCancelled())
            break;
        const QString relative = QDir::fromNativeSeparators(entry.path);
        const QString remotePath = joinRemote(dirJob.remotePath, relative);
        QString delCode;
        QString delMessage;
        int delExit = 0;
        bool didDelete = false;
        if (!deleteRemoteFile(remotePath, &didDelete, &delCode, &delExit, &delMessage)) {
            *code = delCode;
            *exitCode = delExit;
            *message = QStringLiteral("删除远端多余文件失败 %1：%2")
                           .arg(remotePath, delMessage);
            return false;
        }
        if (didDelete) {
            ++*deletedCount;
            deletedRel->append(relative);
            Log::info(scope, QStringLiteral("镜像删除远端多余文件：%1").arg(remotePath));
        }
    }
    return true;
}

bool OutboundTask::rmdirRemote(const QString &remotePath, bool *didRemove, QString *code,
                               int *exitCode, QString *message)
{
    *didRemove = false;
    QTcpSocket socket;
    m_socket = &socket;
    struct Guard {
        QTcpSocket **slot;
        ~Guard() { *slot = nullptr; }
    } guard{&m_socket};

    m_transport.reset();
    m_idleTimer.start();
    m_id = Protocol::newId();

    QString error;
    if (!connectTarget(&socket, &error)) {
        *code = QStringLiteral("network");
        *exitCode = 3;
        *message = error;
        return false;
    }
    if (!sendJson(Protocol::rmdirRequestMessage(2, m_id, remotePath), &error)) {
        *code = QStringLiteral("network");
        *exitCode = 3;
        *message = error;
        return false;
    }

    while (true) {
        if (m_planner->isCancelled()) {
            *code = QStringLiteral("aborted");
            *exitCode = 7;
            *message = QStringLiteral("进程正在退出");
            return false;
        }
        QByteArray line;
        if (!readLine(&line, &error)) {
            *code = m_idleTimer.elapsed() >= qint64(m_config.timeoutSecs) * 1000
                        ? QStringLiteral("timeout")
                        : QStringLiteral("network");
            *exitCode = *code == QLatin1String("timeout") ? 6 : 3;
            *message = error;
            return false;
        }
        const QJsonObject obj = QJsonDocument::fromJson(line).object();
        const QString type = obj.value(QStringLiteral("t")).toString();
        if (type == QLatin1String("beat"))
            continue;
        if (type == QLatin1String("ok")) {
            // skipped=true 表示目录不存在或非空（服务端保留），不算实际删除。
            *didRemove = !obj.value(QStringLiteral("skipped")).toBool(false);
            return true;
        }
        if (type == QLatin1String("error")) {
            *code = obj.value(QStringLiteral("code")).toString(QStringLiteral("internal"));
            *exitCode = exitCodeForError(*code);
            *message = obj.value(QStringLiteral("msg")).toString();
            return false;
        }
    }
}

void OutboundTask::pruneRemoteEmptyDirs(const QString &remoteRoot,
                                        const QVector<QString> &deletedRel, int *removedDirs)
{
    *removedDirs = 0;
    if (deletedRel.isEmpty())
        return;

    // 收集被删文件的各级父目录（相对同步根），由深到浅逐个请求删除空目录。
    QSet<QString> candidates;
    for (const QString &rel : deletedRel) {
        QString dir = rel;
        while (true) {
            const int slash = dir.lastIndexOf(QLatin1Char('/'));
            if (slash <= 0)
                break;
            dir = dir.left(slash);
            candidates.insert(dir);
        }
    }
    if (candidates.isEmpty())
        return;

    QStringList ordered = candidates.values();
    std::sort(ordered.begin(), ordered.end(), [](const QString &a, const QString &b) {
        const int depthA = a.count(QLatin1Char('/'));
        const int depthB = b.count(QLatin1Char('/'));
        if (depthA != depthB)
            return depthA > depthB;
        return a > b;
    });

    const QString scope = Log::taskScope(m_index + 1);
    for (const QString &rel : ordered) {
        if (m_planner->isCancelled())
            break;
        const QString remotePath = joinRemote(remoteRoot, rel);
        QString code;
        QString message;
        int exitCode = 0;
        bool didRemove = false;
        if (!rmdirRemote(remotePath, &didRemove, &code, &exitCode, &message)) {
            // 空目录清理是删除文件的附带行为：失败只告警，不影响目录任务结果。
            Log::warn(scope, QStringLiteral("清理远端空目录失败 %1：%2").arg(remotePath, message));
            continue;
        }
        if (didRemove) {
            ++*removedDirs;
            Log::info(scope, QStringLiteral("镜像清理远端空目录：%1").arg(remotePath));
        }
    }
}

void OutboundTask::pruneLocalEmptyDirs(const QString &root, const QVector<QString> &removedRel,
                                       int *removedDirs)
{
    *removedDirs = 0;
    if (removedRel.isEmpty())
        return;

    QSet<QString> candidates;
    for (const QString &rel : removedRel) {
        QString dir = rel;
        while (true) {
            const int slash = dir.lastIndexOf(QLatin1Char('/'));
            if (slash <= 0)
                break;
            dir = dir.left(slash);
            candidates.insert(dir);
        }
    }
    if (candidates.isEmpty())
        return;

    QStringList ordered = candidates.values();
    std::sort(ordered.begin(), ordered.end(), [](const QString &a, const QString &b) {
        const int depthA = a.count(QLatin1Char('/'));
        const int depthB = b.count(QLatin1Char('/'));
        if (depthA != depthB)
            return depthA > depthB;
        return a > b;
    });

    const QDir rootDir(root);
    const QString scope = Log::taskScope(m_index + 1);
    for (const QString &rel : ordered) {
        const QString path = rootDir.absoluteFilePath(rel);
        const QFileInfo info(path);
        if (!info.exists() || !info.isDir() || info.isSymLink())
            continue;
        const QStringList entries =
            QDir(path).entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden
                                 | QDir::System);
        if (!entries.isEmpty())
            continue; // 仍有未删内容：保留
        if (QDir().rmdir(path)) {
            ++*removedDirs;
            Log::info(scope, QStringLiteral("镜像清理本地空目录：%1").arg(rel));
        } else {
            Log::warn(scope, QStringLiteral("清理本地空目录失败：%1").arg(rel));
        }
    }
}

void OutboundTask::logDeletePlan(const OutboundJob &dirJob, const QString &type,
                                 const QString &path) const
{
    QString opText;
    switch (dirJob.op) {
    case OutboundJob::Op::SendDir:
        opText = QStringLiteral("push-dir");
        break;
    case OutboundJob::Op::FtpUploadDir:
        opText = QStringLiteral("ftp-push-dir");
        break;
    case OutboundJob::Op::FtpDownloadDir:
        opText = QStringLiteral("ftp-pull-dir");
        break;
    default:
        opText = QStringLiteral("pull-dir");
        break;
    }
    // path 放在最后：可能包含空格，脚本按「path=(.*)$」取剩余部分即可。
    const QString line =
        QStringLiteral("[DELETE_PLAN] op=%1 type=%2 path=%3").arg(opText, type, path);

    QJsonObject fields;
    fields.insert(QStringLiteral("op"), opText);
    fields.insert(QStringLiteral("type"), type);
    fields.insert(QStringLiteral("path"), path);

    Log::event(Log::taskScope(m_index + 1), QStringLiteral("delete_plan"), fields, line);
}

bool OutboundTask::fetchListingWithRetry(const OutboundJob &dirJob, QVector<RemoteEntry> *entries,
                                         QString *code, int *exitCode, QString *message)
{
    const int maxAttempts = m_config.retries + 1;
    for (int attemptIndex = 0; attemptIndex < maxAttempts; ++attemptIndex) {
        if (m_planner->isCancelled()) {
            *code = QStringLiteral("aborted");
            *exitCode = 7;
            *message = QStringLiteral("进程正在退出");
            return false;
        }

        QString attemptCode;
        QString attemptMessage;
        int attemptExit = 0;
        bool retryable = false;
        entries->clear();
        if (fetchListing(dirJob.remotePath, entries, &attemptCode, &attemptExit, &attemptMessage,
                         &retryable))
            return true;

        if (!retryable || attemptIndex + 1 >= maxAttempts) {
            *code = attemptCode;
            *exitCode = attemptExit;
            *message = attemptMessage;
            return false;
        }

        const int delay = backoffMs(attemptCode, attemptIndex);
        Log::warn(Log::taskScope(m_index + 1),
                  QStringLiteral("目录清单失败 [%1] %2，%3 ms 后重试")
                      .arg(attemptCode, attemptMessage)
                      .arg(delay));
        if (!sleepInterruptible(delay)) {
            *code = QStringLiteral("aborted");
            *exitCode = 7;
            *message = QStringLiteral("进程正在退出");
            return false;
        }
    }
    return false;
}

bool OutboundTask::fetchListing(const QString &remoteDir, QVector<RemoteEntry> *entries,
                                QString *code, int *exitCode, QString *message, bool *retryable)
{
    QTcpSocket socket;
    m_socket = &socket;
    struct SocketGuard {
        QTcpSocket **slot;
        ~SocketGuard() { *slot = nullptr; }
    } guard{&m_socket};

    m_transport.reset();
    m_idleTimer.start();
    m_id = Protocol::newId();

    QString error;
    if (!connectTarget(&socket, &error)) {
        if (!m_errorCode.isEmpty()) {
            *code = m_errorCode;
            *exitCode = m_exitCode == 0 ? 3 : m_exitCode;
            *message = m_message.isEmpty() ? error : m_message;
            *retryable = m_retryable;
            return false;
        }
        *code = QStringLiteral("network");
        *exitCode = 2;
        *message = error;
        *retryable = true;
        return false;
    }

    if (!sendJson(Protocol::listRequestMessage(2, m_id, remoteDir, m_config.syncHash), &error)) {
        *code = QStringLiteral("network");
        *exitCode = 7;
        *message = error;
        *retryable = true;
        return false;
    }

    for (;;) {
        QByteArray line;
        if (!readLine(&line, &error)) {
            const bool aborted = m_planner->isCancelled();
            *code = aborted ? QStringLiteral("aborted") : QStringLiteral("network");
            *exitCode = aborted ? 7 : 2;
            *message = error;
            *retryable = !aborted;
            return false;
        }

        bool ok = false;
        const QJsonObject obj = Protocol::decode(line, &ok);
        if (!ok) {
            *code = QStringLiteral("bad_request");
            *exitCode = 3;
            *message = QStringLiteral("对端返回非法清单帧");
            *retryable = false;
            return false;
        }

        const QString type = obj.value(QStringLiteral("t")).toString();
        if (type == QLatin1String("beat"))
            continue;
        if (type == QLatin1String("error")) {
            const QString err = obj.value(QStringLiteral("code")).toString(QStringLiteral("error"));
            *code = err;
            *exitCode = exitCodeForError(err);
            *message = obj.value(QStringLiteral("msg")).toString(QStringLiteral("对端拒绝目录清单"));
            *retryable = Protocol::isRetryable(err);
            return false;
        }
        if (type == QLatin1String("entry")) {
            RemoteEntry entry;
            entry.path = obj.value(QStringLiteral("path")).toString();
            entry.size = static_cast<qint64>(obj.value(QStringLiteral("size")).toDouble(0));
            entry.mtimeMs = static_cast<qint64>(obj.value(QStringLiteral("mt")).toDouble(-1));
            entry.sha256 = obj.value(QStringLiteral("sha")).toString();
            if (entry.path.isEmpty() || entry.path.size() > 4096) {
                *code = QStringLiteral("bad_request");
                *exitCode = 3;
                *message = QStringLiteral("清单条目路径非法");
                *retryable = false;
                return false;
            }
            entries->append(entry);
            continue;
        }
        if (type == QLatin1String("list_end"))
            return true;

        *code = QStringLiteral("bad_request");
        *exitCode = 3;
        *message = QStringLiteral("清单帧类型非法：%1").arg(type);
        *retryable = false;
        return false;
    }
}

bool OutboundTask::buildPullDirChildren(const OutboundJob &dirJob,
                                        const QVector<RemoteEntry> &entries,
                                        QVector<OutboundJob> *children, QString *code,
                                        int *exitCode, QString *message)
{
    QDir root(dirJob.localPath);
    if (!QDir().mkpath(dirJob.localPath)) {
        *code = QStringLiteral("local_error");
        *exitCode = 4;
        *message = QStringLiteral("无法创建本地目录：%1")
                       .arg(QDir::toNativeSeparators(dirJob.localPath));
        return false;
    }

    // 统一成 '/' 再比较前缀，避免 Windows 下绝对路径为 '\' 而清单为 '/' 的误判。
    const QString rootAbs = QDir::fromNativeSeparators(
        QFileInfo(dirJob.localPath).absoluteFilePath());
    const QString prefix = rootAbs.endsWith(QLatin1Char('/')) ? rootAbs
                                                              : rootAbs + QLatin1Char('/');

    for (const RemoteEntry &entry : entries) {
        const QString relative = QDir::fromNativeSeparators(entry.path);
        if (relative.isEmpty() || QDir::isAbsolutePath(relative)
            || relative.split(QLatin1Char('/')).contains(QStringLiteral(".."))) {
            *code = QStringLiteral("bad_request");
            *exitCode = 3;
            *message = QStringLiteral("清单包含非法相对路径：%1").arg(entry.path);
            return false;
        }

        const QString localPath = QDir::fromNativeSeparators(
            QFileInfo(root.filePath(relative)).absoluteFilePath());
        if (!localPath.startsWith(prefix, Qt::CaseInsensitive)) {
            *code = QStringLiteral("bad_request");
            *exitCode = 3;
            *message = QStringLiteral("清单路径越出本地目录：%1").arg(entry.path);
            return false;
        }

        if (!PathFilter::accepts(m_config.includePatterns, m_config.excludePatterns, relative)) {
            ++m_planSkipped;
            continue;
        }

        // 增量判定：本地已存在且与对端一致时跳过；否则允许覆盖本地旧文件。
        bool upToDate = false;
        const QFileInfo localInfo(localPath);
        // --overwrite 表示强制重拉，跳过增量判定。
        if (!m_config.overwrite && localInfo.exists() && localInfo.isFile()) {
            if (m_config.syncHash && !entry.sha256.isEmpty()) {
                QString localSha;
                QString hashError;
                if (FileService::computeSha256(localPath, &localSha, &hashError)
                    && !localSha.isEmpty())
                    upToDate = localSha.compare(entry.sha256, Qt::CaseInsensitive) == 0;
            } else if (localInfo.size() == entry.size) {
                if (entry.mtimeMs < 0) {
                    upToDate = true; // 旧服务端不提供 mtime：退化为仅按大小判定
                } else {
                    const qint64 localMs = localInfo.lastModified().toMSecsSinceEpoch();
                    upToDate = qAbs(localMs - entry.mtimeMs) <= 2000;
                }
            }
        }
        if (upToDate) {
            ++m_planSkipped;
            Log::debug(Log::taskScope(m_index + 1),
                       QStringLiteral("增量同步跳过（已是最新）：%1").arg(relative));
            continue;
        }

        QDir().mkpath(QFileInfo(localPath).absolutePath());

        OutboundJob child;
        child.op = OutboundJob::Op::Pull;
        child.localPath = localPath;
        child.remotePath = joinRemote(dirJob.remotePath, relative);
        child.relPath = relative;
        child.overwrite = true;
        child.remoteMtimeMs = entry.mtimeMs;
        child.sortSize = entry.size;
        child.sortMtimeMs = entry.mtimeMs < 0 ? 0 : entry.mtimeMs;
        children->append(child);
    }

    // --delete：本地存在而远端清单没有（且未被过滤规则排除）的文件删除，形成镜像。
    if (m_config.deleteExtras) {
        QSet<QString> remoteSet;
        remoteSet.reserve(entries.size());
        for (const RemoteEntry &entry : entries)
            remoteSet.insert(QDir::fromNativeSeparators(entry.path));

        QVector<QString> removedRel;
        const QDirIterator::IteratorFlags flags =
            QDirIterator::Subdirectories
            | (m_config.followLinks ? QDirIterator::FollowSymlinks : QDirIterator::NoIteratorFlags);
        QDirIterator it(dirJob.localPath, QDir::Files, flags);
        while (it.hasNext()) {
            const QString path = it.next();
            const QString fileName = it.fileName();
            if (fileName.endsWith(QLatin1String(".part"))
                || fileName.endsWith(QLatin1String(".part.meta")))
                continue;
            const QString relative =
                QDir::fromNativeSeparators(root.relativeFilePath(path));
            if (relative.isEmpty() || relative == QLatin1String("."))
                continue;
            if (!PathFilter::accepts(m_config.includePatterns, m_config.excludePatterns, relative))
                continue;
            if (remoteSet.contains(relative))
                continue;
            const QFileInfo localInfo(path);
            if (localInfo.isSymLink() && !m_config.followLinks)
                continue; // 与扫描策略一致：符号链接不受管理，不删除
            if (m_config.dryRun) {
                // --dry-run：只列出待删文件，不改动本地；空目录清理在实际执行时才做。
                logDeletePlan(dirJob, QStringLiteral("file"),
                              QDir::toNativeSeparators(path));
                ++m_planPlanned;
                continue;
            }
            if (!QFile::remove(path)) {
                *code = QStringLiteral("local_error");
                *exitCode = 4;
                *message = QStringLiteral("镜像删除本地多余文件失败：%1")
                               .arg(QDir::toNativeSeparators(path));
                return false;
            }
            FileService::removeIfExists(FileService::partPathFor(path), nullptr);
            FileService::removeIfExists(FileService::metaPathFor(path), nullptr);
            if (m_config.index)
                m_config.index->remove(path);
            ++m_planDeleted;
            removedRel.append(relative);
            Log::info(Log::taskScope(m_index + 1),
                      QStringLiteral("镜像删除本地多余文件：%1").arg(relative));
        }

        if (!m_config.dryRun && !removedRel.isEmpty()) {
            int pruned = 0;
            pruneLocalEmptyDirs(dirJob.localPath, removedRel, &pruned);
            m_planDeletedDirs += pruned;
        }
    }
    return true;
}

bool OutboundTask::listFtpTree(FtpClient &client, const QString &remoteRoot, const QString &rel,
                               int depth, QVector<RemoteEntry> *files, QVector<QString> *dirs,
                               QString *code, QString *message)
{
    if (depth > kMaxFtpDepth) {
        *code = QStringLiteral("ftp_error");
        *message = QStringLiteral("远端目录层级超过上限（%1）：%2").arg(kMaxFtpDepth).arg(rel);
        return false;
    }

    QVector<FtpEntry> entries;
    if (!client.listDir(rel.isEmpty() ? remoteRoot : joinRemote(remoteRoot, rel), &entries, code,
                        message))
        return false;

    for (const FtpEntry &entry : entries) {
        if (entry.name.isEmpty() || entry.name == QLatin1String(".")
            || entry.name == QLatin1String("..") || entry.name.contains(QLatin1Char('/'))
            || entry.name.contains(QLatin1Char('\\')))
            continue;
        const QString childRel = rel.isEmpty() ? entry.name : rel + QLatin1Char('/') + entry.name;
        if (entry.isDir) {
            if (dirs)
                dirs->append(childRel);
            if (!listFtpTree(client, remoteRoot, childRel, depth + 1, files, dirs, code, message))
                return false;
            continue;
        }
        RemoteEntry item;
        item.path = childRel;
        item.size = entry.size;
        item.mtimeMs = entry.mtimeMs;
        files->append(item);
    }
    return true;
}

bool OutboundTask::buildFtpUploadDirChildren(const OutboundJob &dirJob,
                                             QVector<OutboundJob> *children, QString *code,
                                             int *exitCode, QString *message)
{
    FtpClient client(makeFtpConfig(m_config));
    if (!client.open(code, message)) {
        *exitCode = ftpExitCode(*code);
        return false;
    }

    if (!dirJob.remotePath.isEmpty()
        && !client.ensureDir(dirJob.remotePath, code, message)) {
        *exitCode = ftpExitCode(*code);
        client.close();
        return false;
    }

    // 本地递归扫描：目录在展开阶段直接建到远端，文件交给单文件上传子任务。
    const QDir root(dirJob.localPath);
    const QDirIterator::IteratorFlags flags =
        QDirIterator::Subdirectories
        | (m_config.followLinks ? QDirIterator::FollowSymlinks : QDirIterator::NoIteratorFlags);
    QDirIterator it(dirJob.localPath, QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot, flags);
    while (it.hasNext()) {
        it.next();
        const QFileInfo info = it.fileInfo();
        if (info.isSymLink() && !m_config.followLinks)
            continue;

        const QString relative =
            QDir::fromNativeSeparators(root.relativeFilePath(info.absoluteFilePath()));
        if (relative.isEmpty() || relative == QLatin1String(".")
            || relative.split(QLatin1Char('/')).contains(QStringLiteral("..")))
            continue;

        if (info.isDir()) {
            if (!client.ensureDir(joinRemote(dirJob.remotePath, relative), code, message)) {
                *exitCode = ftpExitCode(*code);
                client.close();
                return false;
            }
            continue;
        }
        if (!info.isFile())
            continue;

        OutboundJob child;
        child.op = OutboundJob::Op::FtpUpload;
        child.localPath = info.absoluteFilePath();
        child.remotePath = joinRemote(dirJob.remotePath, relative);
        child.relPath = relative;
        child.makeRemoteDir = true;
        child.sortSize = info.size();
        child.sortMtimeMs = info.lastModified().toMSecsSinceEpoch();
        children->append(child);
    }

    // --ftp-delete：列出远端树，记录本地不存在的文件，传输完成后删除。
    if (m_config.ftpDelete) {
        QVector<RemoteEntry> remoteFiles;
        QVector<QString> remoteDirs;
        if (!listFtpTree(client, dirJob.remotePath, QString(), 0, &remoteFiles, &remoteDirs, code,
                         message)) {
            *exitCode = ftpExitCode(*code);
            client.close();
            return false;
        }

        QSet<QString> localSet;
        localSet.reserve(children->size());
        for (const OutboundJob &child : *children)
            localSet.insert(child.relPath);
        for (const RemoteEntry &entry : remoteFiles) {
            if (!localSet.contains(entry.path))
                m_remoteExtras.append(entry);
        }
    }

    client.close();
    return true;
}

bool OutboundTask::buildFtpDownloadDirChildren(const OutboundJob &dirJob,
                                               QVector<OutboundJob> *children, QString *code,
                                               int *exitCode, QString *message)
{
    FtpClient client(makeFtpConfig(m_config));
    if (!client.open(code, message)) {
        *exitCode = ftpExitCode(*code);
        return false;
    }

    QVector<RemoteEntry> remoteFiles;
    QVector<QString> remoteDirs;
    if (!listFtpTree(client, dirJob.remotePath, QString(), 0, &remoteFiles, &remoteDirs, code,
                     message)) {
        *exitCode = ftpExitCode(*code);
        client.close();
        return false;
    }
    client.close();

    if (!QDir().mkpath(dirJob.localPath)) {
        *code = QStringLiteral("local_error");
        *exitCode = 4;
        *message = QStringLiteral("无法创建本地目录：%1")
                       .arg(QDir::toNativeSeparators(dirJob.localPath));
        return false;
    }

    const QDir localRoot(dirJob.localPath);
    for (const QString &relative : remoteDirs) {
        const QString path = localRoot.filePath(QDir::fromNativeSeparators(relative));
        if (!QDir().mkpath(path)) {
            *code = QStringLiteral("local_error");
            *exitCode = 4;
            *message = QStringLiteral("无法创建本地目录：%1").arg(QDir::toNativeSeparators(path));
            return false;
        }
    }

    QSet<QString> remoteSet;
    remoteSet.reserve(remoteFiles.size());
    for (const RemoteEntry &entry : remoteFiles) {
        const QString relative = QDir::fromNativeSeparators(entry.path);
        remoteSet.insert(relative);

        const QString localPath = localRoot.filePath(relative);
        const QFileInfo localInfo(localPath);
        if (!m_config.overwrite && localInfo.exists() && localInfo.isFile()
            && localInfo.size() == entry.size) {
            ++m_planSkipped;
            continue;
        }

        QDir().mkpath(QFileInfo(localPath).absolutePath());

        OutboundJob child;
        child.op = OutboundJob::Op::FtpDownload;
        child.remotePath = joinRemote(dirJob.remotePath, relative);
        child.localPath = localPath;
        child.relPath = relative;
        child.overwrite = true;
        child.sortSize = entry.size;
        child.sortMtimeMs = entry.mtimeMs < 0 ? 0 : entry.mtimeMs;
        children->append(child);
    }

    // --ftp-delete：记录本地多余文件，传输完成后删除。
    if (m_config.ftpDelete) {
        const QDirIterator::IteratorFlags flags =
            QDirIterator::Subdirectories
            | (m_config.followLinks ? QDirIterator::FollowSymlinks : QDirIterator::NoIteratorFlags);
        QDirIterator it(dirJob.localPath, QDir::Files, flags);
        while (it.hasNext()) {
            const QString path = it.next();
            const QString fileName = it.fileName();
            if (fileName.endsWith(QLatin1String(".part"))
                || fileName.endsWith(QLatin1String(".part.meta")))
                continue;
            const QString relative =
                QDir::fromNativeSeparators(localRoot.relativeFilePath(path));
            if (relative.isEmpty() || relative == QLatin1String(".")
                || remoteSet.contains(relative))
                continue;
            m_localExtras.append(relative);
        }
    }

    return true;
}

bool OutboundTask::deleteFtpRemoteExtras(const OutboundJob &dirJob, int *deletedCount,
                                         int *deletedDirs, QString *code, int *exitCode,
                                         QString *message)
{
    FtpClient client(makeFtpConfig(m_config));
    if (!client.open(code, message)) {
        *exitCode = ftpExitCode(*code);
        return false;
    }

    QVector<QString> removedRel;
    for (const RemoteEntry &entry : m_remoteExtras) {
        bool removed = false;
        if (!client.removeFile(joinRemote(dirJob.remotePath, entry.path), &removed, code,
                               message)) {
            *exitCode = ftpExitCode(*code);
            client.close();
            return false;
        }
        if (!removed)
            continue;
        ++(*deletedCount);
        removedRel.append(entry.path);
        Log::info(Log::taskScope(m_index + 1),
                  QStringLiteral("镜像删除远端多余文件：%1").arg(entry.path));
    }

    // 由删除的文件反推父目录，由深到浅尝试 RMD（非空目录会被服务器拒绝，忽略即可）。
    QSet<QString> candidates;
    for (const QString &rel : removedRel) {
        QString dir = rel;
        while (true) {
            const int slash = dir.lastIndexOf(QLatin1Char('/'));
            if (slash <= 0)
                break;
            dir = dir.left(slash);
            candidates.insert(dir);
        }
    }
    QVector<QString> ordered = candidates.values().toVector();
    std::sort(ordered.begin(), ordered.end(), [](const QString &a, const QString &b) {
        return a.count(QLatin1Char('/')) > b.count(QLatin1Char('/'));
    });
    for (const QString &rel : ordered) {
        bool removed = false;
        if (!client.removeDir(joinRemote(dirJob.remotePath, rel), &removed, code, message)) {
            *exitCode = ftpExitCode(*code);
            client.close();
            return false;
        }
        if (removed) {
            ++(*deletedDirs);
            Log::info(Log::taskScope(m_index + 1),
                      QStringLiteral("镜像清理远端空目录：%1").arg(rel));
        }
    }

    client.close();
    return true;
}

bool OutboundTask::deleteFtpLocalExtras(const OutboundJob &dirJob, int *deletedCount,
                                        int *deletedDirs)
{
    const QDir root(dirJob.localPath);
    QVector<QString> removedRel;
    bool ok = true;
    for (const QString &rel : m_localExtras) {
        const QString path = root.filePath(QDir::fromNativeSeparators(rel));
        if (!QFile::remove(path)) {
            ok = false;
            Log::warn(Log::taskScope(m_index + 1),
                      QStringLiteral("镜像删除本地多余文件失败：%1").arg(rel));
            continue;
        }
        FileService::removeIfExists(FileService::partPathFor(path), nullptr);
        FileService::removeIfExists(FileService::metaPathFor(path), nullptr);
        ++(*deletedCount);
        removedRel.append(rel);
        Log::info(Log::taskScope(m_index + 1),
                  QStringLiteral("镜像删除本地多余文件：%1").arg(rel));
    }

    if (!removedRel.isEmpty()) {
        int pruned = 0;
        pruneLocalEmptyDirs(dirJob.localPath, removedRel, &pruned);
        *deletedDirs += pruned;
    }
    return ok;
}

void OutboundTask::execute()
{
    QString initError;
    if (!initTask(&initError)) {
        if (m_errorCode.isEmpty())
            m_errorCode = QStringLiteral("local_error");
        if (m_exitCode == 0)
            m_exitCode = 4;
        if (m_message.isEmpty())
            m_message = initError;
        return;
    }

    const QString scope = Log::taskScope(m_index + 1);
    const int maxAttempts = m_config.retries + 1;
    int attemptIndex = 0;
    int restarts = 0;

    while (attemptIndex < maxAttempts) {
        if (m_planner->isCancelled()) {
            m_exitCode = 7;
            m_errorCode = QStringLiteral("aborted");
            m_message = QStringLiteral("进程正在退出");
            return;
        }

        m_errorCode.clear();
        m_message.clear();
        m_retryable = false;
        m_exitCode = 0;

        const AttemptResult result = attempt();
        if (result == AttemptResult::Success) {
            m_success = true;
            return;
        }
        if (result == AttemptResult::Restart) {
            if (++restarts > 3) {
                m_exitCode = 7;
                m_errorCode = QStringLiteral("resume_mismatch");
                m_message = QStringLiteral("本地续传状态反复不一致，已放弃");
                return;
            }
            continue;
        }

        if (!m_retryable || attemptIndex + 1 >= maxAttempts)
            return;

        if (m_errorCode == QLatin1String("hash_mismatch")
            && m_job.op == OutboundJob::Op::Pull) {
            FileService::removePartFiles(m_finalPath, nullptr);
        }

        ++attemptIndex;
        const int delay = backoffMs(m_errorCode, attemptIndex - 1);
        Log::warn(scope, QStringLiteral("第 %1 次失败 [%2]，%3 ms 后重试（剩余 %4 次）")
                             .arg(attemptIndex)
                             .arg(m_errorCode)
                             .arg(delay)
                             .arg(maxAttempts - attemptIndex));
        if (!sleepInterruptible(delay)) {
            m_exitCode = 7;
            m_errorCode = QStringLiteral("aborted");
            m_message = QStringLiteral("进程正在退出");
            return;
        }
    }
}

void OutboundTask::executeFtp()
{
    QString initError;
    if (!initTask(&initError)) {
        if (m_errorCode.isEmpty())
            m_errorCode = QStringLiteral("local_error");
        if (m_exitCode == 0)
            m_exitCode = 4;
        if (m_message.isEmpty())
            m_message = initError;
        return;
    }

    const QString scope = Log::taskScope(m_index + 1);
    const int maxAttempts = m_config.retries + 1;
    int attemptIndex = 0;

    while (attemptIndex < maxAttempts) {
        if (m_planner->isCancelled()) {
            m_exitCode = 7;
            m_errorCode = QStringLiteral("aborted");
            m_message = QStringLiteral("进程正在退出");
            return;
        }

        m_errorCode.clear();
        m_message.clear();
        m_retryable = false;
        m_exitCode = 0;
        m_ftpBytes = 0;

        if (ftpAttempt() == AttemptResult::Success) {
            m_success = true;
            if (m_skipped) {
                m_stats->skipped.fetchAndAddOrdered(1);
            } else {
                m_stats->ok.fetchAndAddOrdered(1);
                m_stats->bytes.fetchAndAddOrdered(m_ftpBytes);
            }
            return;
        }

        if (!m_retryable || attemptIndex + 1 >= maxAttempts)
            return;

        ++attemptIndex;
        const int delay = backoffMs(m_errorCode, attemptIndex - 1);
        Log::warn(scope, QStringLiteral("第 %1 次失败 [%2]，%3 ms 后重试（剩余 %4 次）")
                             .arg(attemptIndex)
                             .arg(m_errorCode)
                             .arg(delay)
                             .arg(maxAttempts - attemptIndex));
        if (!sleepInterruptible(delay)) {
            m_exitCode = 7;
            m_errorCode = QStringLiteral("aborted");
            m_message = QStringLiteral("进程正在退出");
            return;
        }
    }
}

OutboundTask::AttemptResult OutboundTask::ftpAttempt()
{
    const bool upload = m_job.op == OutboundJob::Op::FtpUpload;

    FtpClient client(
        makeFtpConfig(m_config), [this](qint64 bytes) { throttle(bytes); },
        [this](qint64 done, qint64 total) {
            logProgress(done, total);
            return !m_planner->isCancelled();
        },
        [this]() { return m_planner->isCancelled(); });

    QString code;
    QString message;
    if (!client.open(&code, &message)) {
        if (code.isEmpty())
            code = QStringLiteral("network");
        return failAttempt(code, ftpExitCode(code), ftpRetryable(code), message);
    }

    if (upload) {
        const qint64 localSize = m_expectedSize;
        bool exists = false;
        qint64 remoteSize = -1;
        if (!client.remoteSize(m_job.remotePath, &remoteSize, &exists, &code, &message))
            return failAttempt(code, ftpExitCode(code), ftpRetryable(code), message);

        // FTP 无内容哈希：远端同大小视为已是最新，避免重复上传。
        if (exists && remoteSize == localSize) {
            m_skipped = true;
            Log::info(Log::taskScope(m_index + 1),
                      QStringLiteral("远端已存在且大小一致，跳过上传：%1（%2）")
                          .arg(m_job.remotePath, formatBytes(localSize)));
            return AttemptResult::Success;
        }

        const bool forceOverwrite = m_config.overwrite || m_job.overwrite;
        if (exists && !forceOverwrite) {
            // 续传只接受「远端残片比本地小」这一种情况；更大说明不是同源残片。
            if (remoteSize > localSize) {
                return failAttempt(QStringLiteral("exists"), 4, false,
                                   QStringLiteral("远端文件更大，拒绝续传：%1（远端 %2，本地 %3；"
                                                  "如需覆盖请加 --overwrite）")
                                       .arg(m_job.remotePath, formatBytes(remoteSize),
                                            formatBytes(localSize)));
            }
            if (!m_config.ftpUploadResume) {
                return failAttempt(QStringLiteral("exists"), 4, false,
                                   QStringLiteral("远端文件已存在：%1（如需覆盖请加 --overwrite，"
                                                  "如需续传请加 --ftp-upload-resume）")
                                       .arg(m_job.remotePath));
            }
        }

        // --ftp-upload-resume：从远端已接收长度继续（FTP 无哈希，残片视为同源前缀）。
        qint64 offset = 0;
        if (m_config.ftpUploadResume && !forceOverwrite && exists && remoteSize > 0
            && remoteSize < localSize) {
            offset = remoteSize;
            Log::info(Log::taskScope(m_index + 1),
                      QStringLiteral("检测到远端残片，从断点续传：%1（已有 %2 / 共 %3）")
                          .arg(m_job.remotePath, formatBytes(remoteSize), formatBytes(localSize)));
        }

        // 目录上传子任务：远端父目录不存在时按需创建（MKD 已存在时忽略）。
        if (!exists && m_job.makeRemoteDir) {
            const QString parent = remoteParent(m_job.remotePath);
            if (!parent.isEmpty() && !client.ensureDir(parent, &code, &message))
                return failAttempt(code, ftpExitCode(code), ftpRetryable(code), message);
        }

        qint64 sent = 0;
        if (!client.upload(m_job.localPath, m_job.remotePath, offset, &code, &message, &sent))
            return failAttempt(code, ftpExitCode(code), ftpRetryable(code), message);

        m_ftpBytes = sent;
        Log::info(Log::taskScope(m_index + 1),
                  QStringLiteral("FTP 上传完成：%1（本次 %2，模式 %3）")
                      .arg(m_job.remotePath, formatBytes(sent),
                           client.lastPassiveMode().isEmpty() ? QStringLiteral("PASV")
                                                              : client.lastPassiveMode()));
        return AttemptResult::Success;
    }

    bool exists = false;
    qint64 remoteSize = -1;
    if (!client.remoteSize(m_job.remotePath, &remoteSize, &exists, &code, &message))
        return failAttempt(code, ftpExitCode(code), ftpRetryable(code), message);
    if (!exists) {
        return failAttempt(QStringLiteral("not_found"), 3, false,
                           QStringLiteral("远端文件不存在：%1").arg(m_job.remotePath));
    }

    const qint64 partSize = FileService::fileSize(m_partPath);
    qint64 offset = 0;
    if (m_config.resume && !m_forceRestart && partSize > 0) {
        if (partSize < remoteSize)
            offset = partSize;
        else if (partSize > remoteSize)
            FileService::removeIfExists(m_partPath, nullptr);
    }
    m_forceRestart = false;

    if (!FileService::ensureParentDir(m_finalPath, &message)) {
        return failAttempt(QStringLiteral("local_error"), 4, false, message);
    }

    QFile part(m_partPath);
    if (!part.open(QIODevice::ReadWrite)) {
        return failAttempt(QStringLiteral("local_error"), 4, false,
                           QStringLiteral("无法写入本地文件：%1（%2）")
                               .arg(m_partPath, part.errorString()));
    }
    if (!part.resize(offset) || !part.seek(offset)) {
        const QString detail = part.errorString();
        part.close();
        return failAttempt(QStringLiteral("local_error"), 4, false,
                           QStringLiteral("无法定位本地文件：%1（%2）").arg(m_partPath, detail));
    }

    if (offset < remoteSize) {
        if (!client.download(m_job.remotePath, &part, offset, remoteSize, &code, &message)) {
            part.close();
            return failAttempt(code, ftpExitCode(code), ftpRetryable(code), message);
        }
    }
    part.flush();
    FileService::syncFile(part, nullptr);
    part.close();

    const qint64 partNow = FileService::fileSize(m_partPath);
    if (partNow != remoteSize) {
        return failAttempt(QStringLiteral("network"), 2, true,
                           QStringLiteral("下载长度不一致：期望 %1，实际 %2")
                               .arg(remoteSize)
                               .arg(partNow));
    }

    QString commitError;
    const FileService::CommitStatus commit = FileService::commitPart(
        m_partPath, m_finalPath, m_config.overwrite || m_job.overwrite, &commitError);
    if (commit == FileService::CommitStatus::Exists) {
        return failAttempt(QStringLiteral("exists"), 4, false,
                           QStringLiteral("本地目标已存在：%1").arg(m_finalPath));
    }
    if (commit != FileService::CommitStatus::Ok) {
        return failAttempt(QStringLiteral("local_error"), 4, false, commitError);
    }

    m_expectedSize = remoteSize;
    m_ftpBytes = remoteSize - offset;

    // 拉取远端修改时间，供后续增量判定与本地 mtime 回写（失败不影响任务结果）。
    qint64 mtimeMs = -1;
    QString mtimeMessage;
    if (client.remoteMtime(m_job.remotePath, &mtimeMs, &mtimeMessage))
        m_job.remoteMtimeMs = mtimeMs;

    Log::info(Log::taskScope(m_index + 1),
              QStringLiteral("FTP 下载完成：%1（本次 %2，模式 %3）")
                  .arg(m_job.remotePath, formatBytes(remoteSize - offset),
                       client.lastPassiveMode().isEmpty() ? QStringLiteral("PASV")
                                                          : client.lastPassiveMode()));
    return AttemptResult::Success;
}

bool OutboundTask::initTask(QString *error)
{
    if (m_job.op == OutboundJob::Op::Send || m_job.op == OutboundJob::Op::FtpUpload) {
        const QFileInfo info = contentInfo(m_job.localPath);
        if (!info.exists() || !info.isFile()) {
            if (error)
                *error = QStringLiteral("源文件不存在：%1").arg(m_job.localPath);
            m_errorCode = QStringLiteral("local_error");
            m_exitCode = 4;
            return false;
        }
        m_expectedSize = info.size();
        m_progressTimer.restart();
        if (m_job.op == OutboundJob::Op::FtpUpload) {
            // FTP 无哈希契约：只校验文件存在，内容一致性由服务端/调用方负责。
            Log::info(Log::taskScope(m_index + 1),
                      QStringLiteral("源文件就绪：%1（%2）")
                          .arg(m_job.localPath, formatBytes(m_expectedSize)));
            return true;
        }
        const FileService::ProgressFn progress = [this](qint64 done, qint64 total) {
            if (m_planner->isCancelled())
                return false;
            logProgress(done, total);
            return true;
        };
        if (!FileService::computeSha256(m_job.localPath, &m_expectedSha, error, progress)) {
            m_errorCode = QStringLiteral("local_error");
            m_exitCode = 4;
            return false;
        }
        Log::info(Log::taskScope(m_index + 1),
                  QStringLiteral("源文件就绪：%1（%2）")
                      .arg(m_job.localPath, formatBytes(m_expectedSize)));
        return true;
    }

    m_finalPath = m_job.localPath;
    m_partPath = FileService::partPathFor(m_finalPath);
    if (QFileInfo::exists(m_finalPath) && !m_config.overwrite && !m_job.overwrite) {
        if (error)
            *error = QStringLiteral("本地目标已存在：%1（如需覆盖请加 --overwrite）")
                         .arg(m_finalPath);
        m_errorCode = QStringLiteral("exists");
        m_exitCode = 4;
        return false;
    }

    m_lock = m_locks->tryLock(m_finalPath);
    if (!m_lock.isLocked()) {
        if (error)
            *error = QStringLiteral("本地目标正被其它任务写入：%1").arg(m_finalPath);
        m_errorCode = QStringLiteral("busy_file");
        m_exitCode = 8;
        return false;
    }
    return true;
}

OutboundTask::AttemptResult OutboundTask::attempt()
{
    QTcpSocket socket;
    m_socket = &socket;
    struct SocketGuard {
        QTcpSocket **slot;
        ~SocketGuard() { *slot = nullptr; }
    } socketGuard{&m_socket};
    struct FileGuard {
        QFile *file;
        ~FileGuard()
        {
            if (file->isOpen())
                file->close();
        }
    } fileGuard{&m_file};

    m_pendingPayload.clear();
    m_hasPendingPayload = false;
    m_written = 0;
    m_expectOffset = 0;
    m_frames = 0;
    m_handshakeDone = false;
    m_blockMode = false;
    m_blocks = FileService::BlockMap();
    m_parallel = 1;
    m_blockPos.clear();

    QString error;
    m_idleTimer.start();
    if (!connectTarget(&socket, &error)) {
        // 鉴权失败已由 authenticate() 归类（unauthorized/exit 3/不可重试），不要覆盖。
        if (!m_errorCode.isEmpty())
            return AttemptResult::Failure;
        return failAttempt(QStringLiteral("network"), 2, true, error);
    }

    m_beatTimer.start();

    const bool sending = m_job.op == OutboundJob::Op::Send;
    qint64 requestedOffset = 0;
    QString hintBlocks;
    qint64 hintBlock = 0;
    qint64 hintSize = 0;
    QString hintSha;
    if (!sending && m_config.resume && !m_forceRestart) {
        const qint64 partSize = FileService::fileSize(m_partPath);
        if (partSize > 0)
            requestedOffset = partSize;

        // v3：把本地位图作为提示发给对端；对端会核对 size/sha，不匹配则忽略。
        if (m_config.protoVersion >= 3 && partSize > 0) {
            FileService::PartMeta meta;
            if (FileService::readMeta(m_finalPath, &meta, nullptr) && meta.size > 0
                && !meta.sha256.isEmpty() && meta.verified > 0) {
                FileService::BlockMap hint = FileService::makeBlockMap(meta.size);
                if (!meta.blocks.isEmpty() && meta.blockSize > 0) {
                    // v3 元数据：使用已持久化的位图。
                    hint = FileService::makeBlockMap(meta.size, meta.blockSize);
                    if (!FileService::decodeBlocks(meta.blocks, &hint))
                        hint = FileService::makeBlockMap(meta.size);
                } else {
                    // v1/v2 元数据：按连续前缀推导位图，并对齐到 .part 实际长度。
                    FileService::markBlocksUpTo(hint, qMin(meta.verified, partSize));
                }
                hintBlocks = FileService::encodeBlocks(hint);
                hintBlock = hint.blockSize;
                hintSize = meta.size;
                hintSha = meta.sha256;
            }
        }
    }
    m_forceRestart = false;

    m_id = Protocol::newId();
    if (!sendRequest(&socket, sending, requestedOffset, hintBlocks, hintBlock, hintSize, hintSha,
                     &error))
        return failAttempt(QStringLiteral("network"), 7, true, error);

    QJsonObject ready;
    if (!waitReady(&ready, &error))
        return AttemptResult::Failure;

    m_protoV1 = !ready.contains(QStringLiteral("v"))
                || ready.value(QStringLiteral("v")).toInt() < 2;

    // 对端在握手阶段直接回 ok：同名且哈希一致，已完成（跳过），无需再传数据。
    if (m_handshakeDone) {
        if (m_skipped)
            m_stats->skipped.fetchAndAddOrdered(1);
        else {
            m_stats->ok.fetchAndAddOrdered(1);
            m_stats->bytes.fetchAndAddOrdered(m_expectedSize);
        }
        return AttemptResult::Success;
    }

    return sending ? pushLoop(ready) : pullLoop(ready);
}

OutboundTask::AttemptResult OutboundTask::failAttempt(const QString &code, int exitCode,
                                                      bool retryable, const QString &message)
{
    m_errorCode = code;
    m_exitCode = exitCode;
    m_retryable = retryable;
    m_message = message;
    return AttemptResult::Failure;
}

bool OutboundTask::connectTarget(QTcpSocket *socket, QString *error)
{
    socket->connectToHost(m_config.host, m_config.port);

    // 连接阶段同样以 250ms 切片等待，保证 Ctrl+C 能及时收敛。
    QElapsedTimer timer;
    timer.start();
    const qint64 limitMs = qint64(m_config.timeoutSecs) * 1000;
    while (socket->state() != QAbstractSocket::ConnectedState) {
        if (m_planner && m_planner->isCancelled()) {
            if (error)
                *error = QStringLiteral("任务已取消");
            return false;
        }
        if (timer.elapsed() >= limitMs) {
            if (error)
                *error = QStringLiteral("连接 %1:%2 超时（%3 秒）")
                             .arg(m_config.host)
                             .arg(m_config.port)
                             .arg(m_config.timeoutSecs);
            return false;
        }
        if (socket->state() == QAbstractSocket::UnconnectedState)
            break; // 已失败，下面统一取错误信息
        socket->waitForConnected(250);
        if (socket->state() == QAbstractSocket::UnconnectedState)
            break;
    }

    if (socket->state() != QAbstractSocket::ConnectedState) {
        if (error)
            *error = QStringLiteral("连接 %1:%2 失败：%3")
                         .arg(m_config.host)
                         .arg(m_config.port)
                         .arg(socket->errorString());
        return false;
    }

    socket->setSocketOption(QAbstractSocket::KeepAliveOption, 1);
    if (!authenticate(error))
        return false;
    Log::info(Log::taskScope(m_index + 1),
              QStringLiteral("已连接 %1:%2").arg(m_config.host).arg(m_config.port));
    return true;
}

bool OutboundTask::authenticate(QString *error)
{
    // 未配置 --auth-key 时不发任何额外帧，保持与旧版服务端完全一致。
    if (m_config.authKey.isEmpty())
        return true;

    if (!sendJson(Protocol::helloMessage(m_id, true), error))
        return false;

    for (;;) {
        QByteArray line;
        if (!readLine(&line, error))
            return false;

        bool ok = false;
        const QJsonObject obj = Protocol::decode(line, &ok);
        if (!ok) {
            if (error)
                *error = QStringLiteral("对端返回非法鉴权帧");
            return false;
        }

        const QString type = obj.value(QStringLiteral("t")).toString();
        if (type == QLatin1String("beat"))
            continue;

        if (type == QLatin1String("auth")) {
            const QString alg = obj.value(QStringLiteral("alg")).toString();
            const QString nonce = obj.value(QStringLiteral("nonce")).toString();
            if (alg != QLatin1String("hmac-sha256") || nonce.size() < 16) {
                if (error)
                    *error = QStringLiteral("对端鉴权挑战非法（alg=%1）").arg(alg);
                return false;
            }
            const QString mac = Protocol::hmacSha256Hex(m_config.authKey.toUtf8(),
                                                        Protocol::authMacInput(nonce));
            if (!sendJson(Protocol::authReplyMessage(m_id, mac), error))
                return false;
            continue;
        }

        if (type == QLatin1String("hello_ok")) {
            if (obj.value(QStringLiteral("auth")).toBool(false)) {
                Log::info(Log::taskScope(m_index + 1),
                          QStringLiteral("鉴权通过：HMAC-SHA256"));
            } else {
                Log::warn(Log::taskScope(m_index + 1),
                          QStringLiteral("对端未启用鉴权，本次连接未做校验"));
            }
            return true;
        }

        if (type == QLatin1String("error")) {
            const QString code = obj.value(QStringLiteral("code")).toString(QStringLiteral("error"));
            failAttempt(code, exitCodeForError(code), Protocol::isRetryable(code),
                        obj.value(QStringLiteral("msg")).toString(QStringLiteral("对端拒绝鉴权")));
            if (error)
                *error = m_message;
            return false;
        }

        if (error)
            *error = QStringLiteral("鉴权阶段收到意外帧：%1").arg(type);
        return false;
    }
}

bool OutboundTask::sendRequest(QTcpSocket *socket, bool sending, qint64 offset,
                               const QString &blocks, qint64 blockSize, qint64 metaSize,
                               const QString &metaSha, QString *error)
{
    Q_UNUSED(socket);
    QJsonObject request;
    if (sending) {
        // --remote-check 时附带源文件 mtime，对端提交后回写，下次比对才能稳定命中。
        qint64 sourceMtimeMs = -1;
        if (m_config.remoteCheck) {
            const QFileInfo sourceInfo = contentInfo(m_job.localPath);
            if (sourceInfo.exists())
                sourceMtimeMs = sourceInfo.lastModified().toMSecsSinceEpoch();
        }
        request = Protocol::requestMessage(m_config.protoVersion, m_id, QStringLiteral("send"),
                                           m_job.remotePath, m_expectedSize, m_expectedSha, 0,
                                           m_config.resume,
                                           m_config.overwrite || m_job.overwrite,
                                           m_config.chunkSize, QString(), 0, 0, QString(),
                                           m_config.parallelBlocks, sourceMtimeMs);
    } else {
        request = Protocol::requestMessage(m_config.protoVersion, m_id, QStringLiteral("pull"),
                                           m_job.remotePath, 0, QString(), offset,
                                           m_config.resume,
                                           m_config.overwrite || m_job.overwrite,
                                           m_config.chunkSize, blocks, blockSize, metaSize,
                                           metaSha, m_config.parallelBlocks);
    }
    return sendJson(request, error);
}

bool OutboundTask::waitReady(QJsonObject *ready, QString *error)
{
    for (;;) {
        QByteArray line;
        if (!readLine(&line, error))
            return false;

        bool ok = false;
        const QJsonObject obj = Protocol::decode(line, &ok);
        if (!ok)
            return failAttempt(QStringLiteral("bad_request"), 3, false,
                               QStringLiteral("对端返回非法 JSON"))
                == AttemptResult::Success;

        const QString type = obj.value(QStringLiteral("t")).toString();
        if (type == QLatin1String("beat"))
            continue;
        if (type == QLatin1String("error")) {
            const QString code = obj.value(QStringLiteral("code")).toString(
                QStringLiteral("error"));
            failAttempt(code, exitCodeForError(code), Protocol::isRetryable(code),
                        obj.value(QStringLiteral("msg")).toString(QStringLiteral("对端拒绝")));
            return false;
        }
        if (type == QLatin1String("ok")) {
            // 服务端在 prepare 阶段判定为「同名且内容一致」，直接完成。
            m_skipped = obj.value(QStringLiteral("skipped")).toBool(true);
            m_protoV1 = !obj.contains(QStringLiteral("v"));
            m_handshakeDone = true;
            *ready = obj;
            return true;
        }
        if (type != QLatin1String("ready")) {
            failAttempt(QStringLiteral("bad_request"), 3, false,
                        QStringLiteral("握手期望 ready，收到 %1").arg(type));
            return false;
        }
        *ready = obj;
        return true;
    }
}

OutboundTask::AttemptResult OutboundTask::pushLoop(const QJsonObject &ready)
{
    const qint64 offset =
        static_cast<qint64>(ready.value(QStringLiteral("offset")).toDouble(0));
    if (offset < 0 || offset > m_expectedSize)
        return failAttempt(QStringLiteral("bad_request"), 3, false,
                           QStringLiteral("ready.offset 非法：%1").arg(offset));

    m_blockMode = m_config.protoVersion >= 3
                  && ready.contains(QStringLiteral("block"))
                  && ready.contains(QStringLiteral("blocks"));
    qint64 baseDone = 0;
    qint64 nextIndex = 0;

    if (m_blockMode) {
        const qint64 blockSize =
            static_cast<qint64>(ready.value(QStringLiteral("block")).toDouble(0));
        m_blocks = FileService::makeBlockMap(m_expectedSize, blockSize);
        if (blockSize != m_blocks.blockSize)
            return failAttempt(QStringLiteral("bad_request"), 3, false,
                               QStringLiteral("ready.block 非法：%1").arg(blockSize));
        if (!FileService::decodeBlocks(ready.value(QStringLiteral("blocks")).toString(),
                                       &m_blocks))
            return failAttempt(QStringLiteral("bad_request"), 3, false,
                               QStringLiteral("ready.blocks 非法"));
        // 只有对端在 ready 中回显 par 才启用多段并行；否则保持串行。
        m_parallel = 1;
        if (ready.contains(QStringLiteral("par"))) {
            const int echoed = ready.value(QStringLiteral("par")).toInt(1);
            m_parallel = qBound(1, qMin(echoed, m_config.parallelBlocks),
                                Protocol::kMaxParallelBlocks);
        }
        if (m_parallel > 1) {
            m_blockPos.fill(0, static_cast<int>(m_blocks.blockCount));
            for (qint64 i = 0; i < m_blocks.blockCount; ++i) {
                if (FileService::blockComplete(m_blocks, i))
                    m_blockPos[static_cast<int>(i)] = FileService::blockLength(m_blocks, i);
            }
            Log::info(Log::taskScope(m_index + 1),
                      QStringLiteral("块级多段并行：%1 段（发送）").arg(m_parallel));
        }
        baseDone = FileService::completeBytes(m_blocks);
        nextIndex = FileService::firstIncompleteBlock(m_blocks);
        m_written = 0;
        if (baseDone > 0)
            Log::info(Log::taskScope(m_index + 1),
                      QStringLiteral("块级续传：对端已完成 %1/%2 块（%3），本次发送 %4")
                          .arg(FileService::completeBlockCount(m_blocks))
                          .arg(m_blocks.blockCount)
                          .arg(formatBytes(baseDone),
                               formatBytes(m_expectedSize - baseDone)));
        if (offset > 0)
            Log::info(Log::taskScope(m_index + 1),
                      QStringLiteral("续传决策：offset=%1（%2）")
                          .arg(offset)
                          .arg(formatBytes(offset)));
    } else {
        m_written = offset;
        if (offset > 0)
            Log::info(Log::taskScope(m_index + 1),
                      QStringLiteral("续传决策：offset=%1（%2）")
                          .arg(offset)
                          .arg(formatBytes(offset)));
    }

    m_file.setFileName(m_job.localPath);
    if (!m_file.open(QIODevice::ReadOnly)
        || (!m_blockMode && !m_file.seek(offset)))
        return failAttempt(QStringLiteral("local_error"), 4, false,
                           QStringLiteral("无法读取源文件：%1").arg(m_file.errorString()));

    const int chunk = qBound<int>(Protocol::kMinChunk, m_config.chunkSize, Protocol::kMaxPayload);
    m_progressTimer.restart();

    QString error;
    auto nextIncomplete = [this](qint64 from) {
        for (qint64 i = from; i < m_blocks.blockCount; ++i) {
            if (!FileService::blockComplete(m_blocks, i))
                return i;
        }
        return m_blocks.blockCount;
    };

    if (m_blockMode && m_parallel > 1) {
        // 多段并行：同时推进最多 m_parallel 个缺失块，每轮给每段发一个 chunk。
        struct Segment {
            qint64 index = 0;
            qint64 pos = 0;
            qint64 end = 0;
        };
        QVector<Segment> segments;
        auto appendSegment = [this, &segments](qint64 index) {
            const qint64 start = FileService::blockOffset(m_blocks, index);
            Segment seg;
            seg.index = index;
            seg.pos = start;
            seg.end = start + FileService::blockLength(m_blocks, index);
            segments.append(seg);
        };
        for (qint64 i = 0; i < m_blocks.blockCount && segments.size() < m_parallel; ++i) {
            if (!FileService::blockComplete(m_blocks, i))
                appendSegment(i);
        }

        while (!segments.isEmpty()) {
            if (m_planner->isCancelled()) {
                sendCancelAndClose(QStringLiteral("进程正在退出"));
                return failAttempt(QStringLiteral("aborted"), 7, false,
                                   QStringLiteral("进程正在退出"));
            }

            for (int s = 0; s < segments.size();) {
                Segment &seg = segments[s];
                if (seg.pos >= seg.end) {
                    FileService::setBlockComplete(m_blocks, seg.index);
                    segments.remove(s);
                    continue;
                }

                const qint64 length = qMin<qint64>(chunk, seg.end - seg.pos);
                if (!m_file.seek(seg.pos))
                    return failAttempt(QStringLiteral("local_error"), 4, false,
                                       QStringLiteral("无法定位源文件：%1")
                                           .arg(m_file.errorString()));

                QByteArray payload;
                payload.reserve(static_cast<int>(length));
                while (payload.size() < length) {
                    const QByteArray part = m_file.read(length - payload.size());
                    if (part.isEmpty())
                        break;
                    payload.append(part);
                }
                if (payload.size() != length)
                    return failAttempt(QStringLiteral("local_error"), 4, false,
                                       QStringLiteral("读取源文件失败：%1")
                                           .arg(m_file.errorString()));

                throttle(payload.size());

                const QJsonObject header = Protocol::dataMessage(
                    ++m_frames, seg.pos, payload.size(), Protocol::crc32(payload));
                ensureTransport();
                if (!m_transport.writeFrame(header, payload, &error))
                    return failAttempt(QStringLiteral("network"), 7, true, error);

                seg.pos += length;
                m_written += length;
                logProgress(baseDone + m_written, m_expectedSize);
                ++s;
            }

            // 补充段：跳过已完成和已在段列表中的块。
            while (segments.size() < m_parallel) {
                qint64 next = -1;
                for (qint64 i = 0; i < m_blocks.blockCount; ++i) {
                    if (FileService::blockComplete(m_blocks, i))
                        continue;
                    bool active = false;
                    for (const Segment &seg : segments) {
                        if (seg.index == i) {
                            active = true;
                            break;
                        }
                    }
                    if (!active) {
                        next = i;
                        break;
                    }
                }
                if (next < 0)
                    break;
                appendSegment(next);
            }
        }
    } else {
        while (m_blockMode ? nextIndex < m_blocks.blockCount : m_written < m_expectedSize) {
            if (m_planner->isCancelled()) {
                sendCancelAndClose(QStringLiteral("进程正在退出"));
                return failAttempt(QStringLiteral("aborted"), 7, false,
                                   QStringLiteral("进程正在退出"));
            }

            qint64 pos = 0;
            qint64 limit = 0;
            if (m_blockMode) {
                pos = FileService::blockOffset(m_blocks, nextIndex);
                limit = pos + FileService::blockLength(m_blocks, nextIndex);
                if (!m_file.seek(pos))
                    return failAttempt(QStringLiteral("local_error"), 4, false,
                                       QStringLiteral("无法定位源文件：%1")
                                           .arg(m_file.errorString()));
            } else {
                pos = m_written;
                limit = m_expectedSize;
            }

            while (pos < limit) {
                const qint64 length = qMin<qint64>(chunk, limit - pos);
                QByteArray payload;
                payload.reserve(static_cast<int>(length));
                while (payload.size() < length) {
                    const QByteArray part = m_file.read(length - payload.size());
                    if (part.isEmpty())
                        break;
                    payload.append(part);
                }
                if (payload.size() != length)
                    return failAttempt(QStringLiteral("local_error"), 4, false,
                                       QStringLiteral("读取源文件失败：%1")
                                           .arg(m_file.errorString()));

                throttle(payload.size());

                const QJsonObject header = Protocol::dataMessage(
                    ++m_frames, pos, payload.size(), Protocol::crc32(payload));
                ensureTransport();
                if (!m_transport.writeFrame(header, payload, &error))
                    return failAttempt(QStringLiteral("network"), 7, true, error);

                pos += length;
                m_written += length;
                logProgress(m_blockMode ? baseDone + m_written : m_written, m_expectedSize);
            }

            if (m_blockMode)
                nextIndex = nextIncomplete(nextIndex + 1);
        }
    }
    m_file.close();

    if (!sendJson(Protocol::doneMessage(m_id, m_expectedSize, m_expectedSha, m_frames), &error))
        return failAttempt(QStringLiteral("network"), 7, true, error);
    if (!flushSocket(&error))
        return failAttempt(QStringLiteral("network"), 7, true, error);

    for (;;) {
        QByteArray line;
        if (!readLine(&line, &error))
            return AttemptResult::Failure;

        bool ok = false;
        const QJsonObject obj = Protocol::decode(line, &ok);
        if (!ok)
            return failAttempt(QStringLiteral("bad_request"), 3, false,
                               QStringLiteral("对端返回非法 JSON"));

        const QString type = obj.value(QStringLiteral("t")).toString();
        if (type == QLatin1String("beat"))
            continue;
        if (type == QLatin1String("ok")) {
            m_skipped = obj.value(QStringLiteral("skipped")).toBool(false);
            if (m_skipped)
                m_stats->skipped.fetchAndAddOrdered(1);
            else {
                m_stats->ok.fetchAndAddOrdered(1);
                m_stats->bytes.fetchAndAddOrdered(m_expectedSize);
            }
            return AttemptResult::Success;
        }
        if (type == QLatin1String("error")) {
            const QString code =
                obj.value(QStringLiteral("code")).toString(QStringLiteral("error"));
            return failAttempt(code, exitCodeForError(code), Protocol::isRetryable(code),
                               obj.value(QStringLiteral("msg"))
                                   .toString(QStringLiteral("对端拒绝")));
        }
        if (type == QLatin1String("cancel")) {
            return failAttempt(QStringLiteral("aborted"), 7, false,
                               obj.value(QStringLiteral("reason"))
                                   .toString(QStringLiteral("对端取消")));
        }
        return failAttempt(QStringLiteral("bad_request"), 3, false,
                           QStringLiteral("等待 ok 时收到 %1").arg(type));
    }
}

OutboundTask::AttemptResult OutboundTask::pullLoop(const QJsonObject &ready)
{
    const qint64 size = static_cast<qint64>(ready.value(QStringLiteral("size")).toDouble(-1));
    const QString sha = ready.value(QStringLiteral("sha256")).toString().trimmed().toLower();
    const qint64 offset =
        static_cast<qint64>(ready.value(QStringLiteral("offset")).toDouble(0));
    if (size < 0 || sha.isEmpty())
        return failAttempt(QStringLiteral("bad_request"), 3, false,
                           QStringLiteral("ready 缺少 size 或 sha256"));
    if (offset < 0 || offset > size)
        return failAttempt(QStringLiteral("bad_request"), 3, false,
                           QStringLiteral("ready.offset 非法：%1").arg(offset));

    m_expectedSize = size;
    m_expectedSha = sha;

    // 块模式下 planResume 会立即创建并补齐 .part，必须先保证父目录存在。
    QString dirError;
    if (!FileService::ensureParentDir(m_finalPath, &dirError))
        return failAttempt(QStringLiteral("local_error"), 4, false, dirError);

    QString error;
    qint64 baseDone = 0;
    m_blockMode = m_config.protoVersion >= 3 && ready.contains(QStringLiteral("block"))
                  && ready.contains(QStringLiteral("blocks"));

    if (m_blockMode) {
        const qint64 blockSize =
            static_cast<qint64>(ready.value(QStringLiteral("block")).toDouble(0));
        FileService::BlockMap remote = FileService::makeBlockMap(size, blockSize);
        if (blockSize != remote.blockSize)
            return failAttempt(QStringLiteral("bad_request"), 3, false,
                               QStringLiteral("ready.block 非法：%1").arg(blockSize));
        if (!FileService::decodeBlocks(ready.value(QStringLiteral("blocks")).toString(),
                                       &remote))
            return failAttempt(QStringLiteral("bad_request"), 3, false,
                               QStringLiteral("ready.blocks 非法"));

        FileService::ResumePlan plan;
        if (!FileService::planResume(m_finalPath, size, sha, m_config.resume, true, &plan,
                                     &error))
            return failAttempt(QStringLiteral("local_error"), 4, false, error);

        if (plan.action == FileService::ResumePlan::Action::AlreadyComplete) {
            m_written = size;
            if (!verifyAndCommitPull(&error))
                return AttemptResult::Failure;
            if (!m_protoV1 && !sendOkFrame(&error))
                return failAttempt(QStringLiteral("network"), 7, true, error);
            m_skipped = true;
            return AttemptResult::Success;
        }

        // 对端是按「我们请求时给出的位图」发送的；若本地重新判定的位图不同（元数据过期），
        // 必须断开重来，避免把本次数据写进错误的空洞。
        if (plan.map.bits != remote.bits) {
            FileService::removePartFiles(m_finalPath, nullptr);
            m_forceRestart = true;
            return AttemptResult::Restart;
        }

        m_blocks = plan.map;
        baseDone = FileService::completeBytes(m_blocks);
        const qint64 first = FileService::firstIncompleteBlock(m_blocks);
        m_expectOffset = first < m_blocks.blockCount
                             ? FileService::blockOffset(m_blocks, first)
                             : size;
        m_written = 0;

        // 只有对端在 ready 中回显 par 才接受跨块乱序数据。
        m_parallel = 1;
        if (ready.contains(QStringLiteral("par"))) {
            const int echoed = ready.value(QStringLiteral("par")).toInt(1);
            m_parallel = qBound(1, qMin(echoed, m_config.parallelBlocks),
                                Protocol::kMaxParallelBlocks);
        }
        if (m_parallel > 1) {
            m_blockPos.fill(0, static_cast<int>(m_blocks.blockCount));
            for (qint64 i = 0; i < m_blocks.blockCount; ++i) {
                if (FileService::blockComplete(m_blocks, i))
                    m_blockPos[static_cast<int>(i)] = FileService::blockLength(m_blocks, i);
            }
            Log::info(Log::taskScope(m_index + 1),
                      QStringLiteral("块级多段并行：%1 段（接收）").arg(m_parallel));
        }

        if (FileService::completeBlockCount(m_blocks) > 0)
            Log::info(Log::taskScope(m_index + 1),
                      QStringLiteral("块级续传：本地已完成 %1/%2 块（%3），本次接收 %4")
                          .arg(FileService::completeBlockCount(m_blocks))
                          .arg(m_blocks.blockCount)
                          .arg(formatBytes(FileService::completeBytes(m_blocks)),
                               formatBytes(size - FileService::completeBytes(m_blocks))));
        if (m_expectOffset > 0)
            Log::info(Log::taskScope(m_index + 1),
                      QStringLiteral("续传决策：offset=%1（%2）")
                          .arg(m_expectOffset)
                          .arg(formatBytes(m_expectOffset)));
    } else if (offset > 0) {
        FileService::ResumePlan plan;
        if (!FileService::planResume(m_finalPath, size, sha, m_config.resume, false, &plan,
                                     &error))
            return failAttempt(QStringLiteral("local_error"), 4, false, error);

        if (plan.action == FileService::ResumePlan::Action::AlreadyComplete) {
            m_written = size;
            if (!verifyAndCommitPull(&error))
                return AttemptResult::Failure;
            if (!m_protoV1 && !sendOkFrame(&error))
                return failAttempt(QStringLiteral("network"), 7, true, error);
            m_skipped = true;
            return AttemptResult::Success;
        }

        const qint64 partSize = FileService::fileSize(m_partPath);
        if (partSize < offset) {
            FileService::removePartFiles(m_finalPath, nullptr);
            m_forceRestart = true;
            return AttemptResult::Restart;
        }
        if (partSize > offset)
            FileService::truncateFile(m_partPath, offset, nullptr);

        m_written = offset;
        m_expectOffset = offset;
    } else {
        FileService::removePartFiles(m_finalPath, nullptr);
        m_written = 0;
        m_expectOffset = 0;
    }

    m_file.setFileName(m_partPath);
    QIODevice::OpenMode mode = QIODevice::WriteOnly;
    if (m_blockMode) {
        mode = QIODevice::ReadWrite;
    } else {
        mode |= offset > 0 ? QIODevice::Append : QIODevice::Truncate;
    }
    if (!m_file.open(mode))
        return failAttempt(QStringLiteral("local_error"), 4, false,
                           QStringLiteral("无法写入临时文件：%1（%2）")
                               .arg(m_partPath, m_file.errorString()));

    m_metaWritten = true;
    m_lastMetaOffset = -1;
    m_metaTimer.restart();
    if (!updateMeta(true, &error))
        return failAttempt(QStringLiteral("local_error"), 4, false, error);

    if (!m_blockMode && offset > 0)
        Log::info(Log::taskScope(m_index + 1),
                  QStringLiteral("续传决策：offset=%1（%2）")
                      .arg(offset)
                      .arg(formatBytes(offset)));
    m_progressTimer.restart();

    const qint64 maxPayload = Protocol::kMaxPayload;
    for (;;) {
        QByteArray line;
        if (!readLine(&line, &error))
            return AttemptResult::Failure;

        bool ok = false;
        const QJsonObject obj = Protocol::decode(line, &ok);
        if (!ok)
            return failAttempt(QStringLiteral("bad_request"), 3, false,
                               QStringLiteral("对端返回非法 JSON"));

        const QString type = obj.value(QStringLiteral("t")).toString();
        if (type == QLatin1String("beat"))
            continue;
        if (type == QLatin1String("cancel"))
            return failAttempt(QStringLiteral("aborted"), 7, false,
                               obj.value(QStringLiteral("reason"))
                                   .toString(QStringLiteral("对端取消")));
        if (type == QLatin1String("error")) {
            const QString code =
                obj.value(QStringLiteral("code")).toString(QStringLiteral("error"));
            return failAttempt(code, exitCodeForError(code), Protocol::isRetryable(code),
                               obj.value(QStringLiteral("msg"))
                                   .toString(QStringLiteral("对端拒绝")));
        }
        if (type == QLatin1String("done"))
            break;
        if (type == QLatin1String("ok"))
            break; // v1：服务端发完 data 后直接回 ok
        if (type != QLatin1String("data"))
            return failAttempt(QStringLiteral("bad_request"), 3, false,
                               QStringLiteral("接收数据时收到 %1").arg(type));

        const qint64 frameOffset =
            static_cast<qint64>(obj.value(QStringLiteral("offset")).toDouble(-1));
        const qint64 length =
            static_cast<qint64>(obj.value(QStringLiteral("len")).toDouble(-1));
        if (length <= 0 || length > maxPayload)
            return failAttempt(QStringLiteral("bad_request"), 3, false,
                               QStringLiteral("数据帧长度非法：%1").arg(length));
        // 多段并行：允许跨块乱序，但仍要求块内顺序且不重复写已完成块。
        const bool parallel = m_blockMode && m_parallel > 1;
        qint64 blockIndex = -1;
        if (parallel) {
            if (frameOffset < 0 || frameOffset >= m_expectedSize)
                return failAttempt(QStringLiteral("bad_request"), 3, false,
                                   QStringLiteral("数据偏移越界：%1").arg(frameOffset));
            blockIndex = frameOffset / m_blocks.blockSize;
            const qint64 blockStart = FileService::blockOffset(m_blocks, blockIndex);
            const qint64 blockEnd = blockStart + FileService::blockLength(m_blocks, blockIndex);
            if (FileService::blockComplete(m_blocks, blockIndex))
                return failAttempt(QStringLiteral("frame_corrupt"), 5, true,
                                   QStringLiteral("重复写入已完成块：index=%1").arg(blockIndex));
            const qint64 expect = blockStart + m_blockPos.at(static_cast<int>(blockIndex));
            if (frameOffset != expect)
                return failAttempt(QStringLiteral("frame_corrupt"), 5, true,
                                   QStringLiteral("数据偏移不连续：期望 %1，收到 %2")
                                       .arg(expect)
                                       .arg(frameOffset));
            if (frameOffset + length > blockEnd)
                return failAttempt(QStringLiteral("bad_request"), 3, false,
                                   QStringLiteral("数据帧跨越块边界"));
        } else {
            const qint64 expect = m_blockMode ? m_expectOffset : m_written;
            if (frameOffset != expect)
                return failAttempt(QStringLiteral("bad_request"), 3, false,
                                   QStringLiteral("数据偏移不连续：期望 %1，收到 %2")
                                       .arg(expect)
                                       .arg(frameOffset));
            if (m_blockMode) {
                const qint64 index = m_expectOffset / m_blocks.blockSize;
                const qint64 end = FileService::blockOffset(m_blocks, index)
                                   + FileService::blockLength(m_blocks, index);
                if (m_expectOffset + length > end)
                    return failAttempt(QStringLiteral("bad_request"), 3, false,
                                       QStringLiteral("数据帧跨越块边界"));
            }
        }
        if (frameOffset + length > m_expectedSize)
            return failAttempt(QStringLiteral("bad_request"), 3, false,
                               QStringLiteral("数据超出声明大小"));

        throttle(length);

        QByteArray payload;
        if (!readPayload(length, &payload, &error))
            return AttemptResult::Failure;

        if (!m_protoV1) {
            const QString expectedCrc = obj.value(QStringLiteral("crc32")).toString();
            if (expectedCrc.isEmpty())
                return failAttempt(QStringLiteral("bad_request"), 3, false,
                                   QStringLiteral("v2 数据帧缺少 crc32"));
            if (Protocol::crc32Hex(payload).compare(expectedCrc, Qt::CaseInsensitive) != 0)
                return failAttempt(QStringLiteral("frame_corrupt"), 5, true,
                                   QStringLiteral("数据帧 CRC 校验失败"));
        }

        if (m_blockMode && !m_file.seek(frameOffset))
            return failAttempt(QStringLiteral("local_error"), 4, false,
                               QStringLiteral("无法定位临时文件写入位置：%1")
                                   .arg(frameOffset));

        qint64 written = 0;
        while (written < payload.size()) {
            const qint64 n =
                m_file.write(payload.constData() + written, payload.size() - written);
            if (n <= 0)
                return failAttempt(QStringLiteral("local_error"), 4, false,
                                   QStringLiteral("写入临时文件失败：%1").arg(m_file.errorString()));
            written += n;
        }

        m_written += payload.size();
        if (m_blockMode) {
            if (parallel) {
                qint64 &pos = m_blockPos[static_cast<int>(blockIndex)];
                pos += payload.size();
                if (pos == FileService::blockLength(m_blocks, blockIndex))
                    FileService::setBlockComplete(m_blocks, blockIndex);
            } else {
                m_expectOffset = frameOffset + payload.size();
                const qint64 index = frameOffset / m_blocks.blockSize;
                const qint64 end = FileService::blockOffset(m_blocks, index)
                                   + FileService::blockLength(m_blocks, index);
                if (m_expectOffset == end) {
                    FileService::setBlockComplete(m_blocks, index);
                    const qint64 next = FileService::firstIncompleteBlock(m_blocks);
                    m_expectOffset = next < m_blocks.blockCount
                                         ? FileService::blockOffset(m_blocks, next)
                                         : m_expectedSize;
                }
            }
        }
        ++m_frames;

        if (!updateMeta(false, &error))
            return failAttempt(QStringLiteral("local_error"), 4, false, error);
        logProgress(m_blockMode ? baseDone + m_written : m_written, m_expectedSize);
    }

    if (m_blockMode ? !FileService::allBlocksComplete(m_blocks)
                    : m_written != m_expectedSize)
        return failAttempt(QStringLiteral("bad_request"), 3, false,
                           m_blockMode
                               ? QStringLiteral("数据不完整：已完成 %1/%2 块")
                                     .arg(FileService::completeBlockCount(m_blocks))
                                     .arg(m_blocks.blockCount)
                               : QStringLiteral("数据不完整：已接收 %1，期望 %2")
                                     .arg(m_written)
                                     .arg(m_expectedSize));

    if (!verifyAndCommitPull(&error))
        return AttemptResult::Failure;
    if (!m_protoV1 && !sendOkFrame(&error))
        return failAttempt(QStringLiteral("network"), 7, true, error);
    return AttemptResult::Success;
}

bool OutboundTask::verifyAndCommitPull(QString *message)
{
    if (m_file.isOpen()) {
        if (!FileService::syncFile(m_file, message)) {
            failAttempt(QStringLiteral("local_error"), 4, false, *message);
            return false;
        }
        m_file.close();
    }
    if (m_metaWritten && !updateMeta(true, message)) {
        failAttempt(QStringLiteral("local_error"), 4, false, *message);
        return false;
    }

    QString hash;
    if (!hashWithBeats(m_partPath, QStringLiteral("verify"), &hash, message)) {
        if (m_planner->isCancelled())
            failAttempt(QStringLiteral("aborted"), 7, false,
                        QStringLiteral("进程正在退出"));
        else
            failAttempt(QStringLiteral("local_error"), 4, false, *message);
        return false;
    }

    if (hash.compare(m_expectedSha, Qt::CaseInsensitive) != 0) {
        FileService::removePartFiles(m_finalPath, nullptr);
        failAttempt(QStringLiteral("hash_mismatch"), 5, true,
                    QStringLiteral("SHA-256 校验失败（期望=%1，实际=%2）")
                        .arg(m_expectedSha, hash));
        return false;
    }

    const FileService::CommitStatus status =
        FileService::commitPart(m_partPath, m_finalPath, m_config.overwrite || m_job.overwrite,
                                message);
    if (status == FileService::CommitStatus::Exists) {
        failAttempt(QStringLiteral("exists"), 4, false, *message);
        return false;
    }
    if (status != FileService::CommitStatus::Ok) {
        failAttempt(QStringLiteral("local_error"), 4, false, *message);
        return false;
    }

    FileService::removeIfExists(FileService::metaPathFor(m_finalPath), nullptr);
    m_stats->ok.fetchAndAddOrdered(1);
    m_stats->bytes.fetchAndAddOrdered(m_expectedSize);
    return true;
}

bool OutboundTask::sendOkFrame(QString *error)
{
    if (!sendJson(Protocol::okMessage(m_id, m_expectedSize, m_expectedSha, false, true), error))
        return false;
    return flushSocket(error);
}

bool OutboundTask::sendCancelAndClose(const QString &reason)
{
    if (!m_socket || m_socket->state() != QAbstractSocket::ConnectedState)
        return false;
    QString ignored;
    sendJson(Protocol::cancelMessage(m_id, reason), &ignored);
    flushSocket(&ignored);
    m_socket->disconnectFromHost();
    return true;
}

bool OutboundTask::waitReadable()
{
    while (m_socket->bytesAvailable() == 0) {
        if (m_planner->isCancelled()) {
            failAttempt(QStringLiteral("aborted"), 7, false, QStringLiteral("进程正在退出"));
            return false;
        }
        if (m_socket->state() == QAbstractSocket::UnconnectedState) {
            failAttempt(QStringLiteral("network"), 7, true,
                        QStringLiteral("连接被对端关闭"));
            return false;
        }
        if (m_idleTimer.elapsed() > static_cast<qint64>(m_config.timeoutSecs) * 1000) {
            failAttempt(QStringLiteral("timeout"), 6, true,
                        QStringLiteral("等待数据超时（%1 秒）").arg(m_config.timeoutSecs));
            return false;
        }
        if (!m_socket->waitForReadyRead(kWaitSliceMs)) {
            const QAbstractSocket::SocketError socketError = m_socket->error();
            if (socketError == QAbstractSocket::SocketTimeoutError)
                continue;
            if (socketError != QAbstractSocket::UnknownSocketError
                || m_socket->state() != QAbstractSocket::ConnectedState) {
                failAttempt(QStringLiteral("network"), 7, true,
                            QStringLiteral("网络异常：%1").arg(m_socket->errorString()));
                return false;
            }
        }
    }
    m_idleTimer.restart();
    return true;
}

void OutboundTask::ensureTransport()
{
    if (m_transport.socket() == m_socket && m_socket != nullptr)
        return;
    m_transport = SdkFileTransport(
        m_socket,
        SdkFileTransport::defaultLocalGuid(),
        [this](QString *, QString *) { return waitReadable(); },
        [this](QString *errorText) { return flushSocket(errorText); },
        [this](const QByteArray &bytes, QString *errorText) { return writeBytes(bytes, errorText); },
        [this](qint64 bytes) { throttle(bytes); });
}

bool OutboundTask::readLine(QByteArray *line, QString *error)
{
    ensureTransport();
    QJsonObject obj;
    m_hasPendingPayload = false;
    QString code;
    QString message;
    if (!m_transport.readFrame(&obj, &m_pendingPayload, &code, &message)) {
        if (error)
            *error = QStringLiteral("SDK 文件传输帧解码失败：%1").arg(message);
        return false;
    }
    m_hasPendingPayload = !m_pendingPayload.isEmpty();
    *line = QJsonDocument(obj).toJson(QJsonDocument::Compact);
    return true;
}

bool OutboundTask::readPayload(qint64 length, QByteArray *payload, QString *error)
{
    if (!m_hasPendingPayload || m_pendingPayload.size() != length) {
        if (error)
            *error = QStringLiteral("SDK 帧负载长度不匹配：期望 %1，实际 %2")
                         .arg(length)
                         .arg(m_hasPendingPayload ? m_pendingPayload.size() : 0);
        return false;
    }
    *payload = std::move(m_pendingPayload);
    m_pendingPayload.clear();
    m_hasPendingPayload = false;
    return true;
}

bool OutboundTask::writeBytes(const QByteArray &bytes, QString *error)
{
    qint64 offset = 0;
    while (offset < bytes.size()) {
        const qint64 n = m_socket->write(bytes.constData() + offset, bytes.size() - offset);
        if (n <= 0) {
            if (error)
                *error = QStringLiteral("发送数据失败：%1").arg(m_socket->errorString());
            return false;
        }
        offset += n;
        if (m_socket->bytesToWrite() >= Protocol::kThrottleBytes && !flushSocket(error))
            return false;
    }
    return true;
}

bool OutboundTask::sendJson(const QJsonObject &object, QString *error)
{
    Log::debug(Log::taskScope(m_index + 1),
               QStringLiteral("发送报文：%1").arg(object.value(QStringLiteral("t")).toString()));
    ensureTransport();
    return m_transport.writeFrame(object, {}, error);
}

bool OutboundTask::flushSocket(QString *error)
{
    while (m_socket->bytesToWrite() > 0) {
        if (m_planner->isCancelled()) {
            if (error)
                *error = QStringLiteral("进程正在退出");
            return false;
        }
        if (!m_socket->waitForBytesWritten(kWaitSliceMs)) {
            const QAbstractSocket::SocketError socketError = m_socket->error();
            if (socketError == QAbstractSocket::SocketTimeoutError)
                continue;
            if (socketError != QAbstractSocket::UnknownSocketError
                || m_socket->state() != QAbstractSocket::ConnectedState) {
                if (error)
                    *error = QStringLiteral("网络异常：%1").arg(m_socket->errorString());
                return false;
            }
        }
    }
    return true;
}

bool OutboundTask::hashWithBeats(const QString &path, const QString &stage, QString *hash,
                                 QString *error)
{
    m_beatTimer.restart();
    const FileService::ProgressFn progress = [this, stage](qint64 done, qint64 total) {
        if (m_planner->isCancelled())
            return false;
        logProgress(done, total);
        return sendBeatIfDue(stage, done, total);
    };
    if (!FileService::computeSha256(path, hash, error, progress)) {
        if (m_planner->isCancelled() && error)
            *error = QStringLiteral("进程正在退出");
        return false;
    }
    return true;
}

bool OutboundTask::sendBeatIfDue(const QString &stage, qint64 done, qint64 total)
{
    if (!m_socket || m_protoV1)
        return true;
    if (m_beatTimer.elapsed() < kBeatIntervalMs)
        return true;

    m_beatTimer.restart();
    QString error;
    if (!sendJson(Protocol::beatMessage(m_id, stage, done, total), &error)) {
        Log::debug(Log::taskScope(m_index + 1),
                   QStringLiteral("发送 beat 失败：%1").arg(error));
        return false;
    }
    return true;
}

bool OutboundTask::updateMeta(bool force, QString *error)
{
    if (!m_metaWritten || m_expectedSize <= 0)
        return true;

    const qint64 delta = m_written - m_lastMetaOffset;
    if (!force && delta < kMetaFlushBytes && m_metaTimer.elapsed() < kMetaFlushMs)
        return true;

    if (m_file.isOpen() && !m_file.flush()) {
        if (error)
            *error = QStringLiteral("刷新临时文件失败：%1").arg(m_file.errorString());
        return false;
    }

    FileService::PartMeta meta;
    meta.v = 3;
    meta.size = m_expectedSize;
    meta.sha256 = m_expectedSha;
    meta.chunk = m_config.chunkSize;
    if (m_blockMode) {
        meta.blockSize = m_blocks.blockSize;
        meta.blocks = FileService::encodeBlocks(m_blocks);
        meta.verified = FileService::contiguousBytes(m_blocks);
    } else {
        FileService::BlockMap map = FileService::makeBlockMap(m_expectedSize);
        FileService::markBlocksUpTo(map, m_written);
        meta.blockSize = map.blockSize;
        meta.blocks = FileService::encodeBlocks(map);
        meta.verified = m_written;
    }
    meta.updated = QDateTime::currentDateTimeUtc();
    if (!FileService::writeMeta(m_finalPath, meta, error))
        return false;

    m_lastMetaOffset = m_written;
    m_metaTimer.restart();
    return true;
}

bool OutboundTask::sleepInterruptible(int ms)
{
    int slept = 0;
    while (slept < ms) {
        if (m_planner->isCancelled())
            return false;
        const int slice = qMin(kWaitSliceMs, ms - slept);
        QThread::msleep(static_cast<unsigned long>(slice));
        slept += slice;
    }
    return !m_planner->isCancelled();
}

void OutboundTask::throttle(qint64 bytes)
{
    if (m_config.limiter)
        m_config.limiter->acquire(bytes);
    if (m_dirLimiter)
        m_dirLimiter->acquire(bytes);
    m_taskLimiter.acquire(bytes);
}

QString OutboundTask::displayTarget() const
{
    if (m_job.isFtp()) {
        const QString remote = QStringLiteral("ftp://%1:%2%3")
                                   .arg(m_config.ftpHost)
                                   .arg(m_config.ftpPort)
                                   .arg(m_job.remotePath);
        return m_job.op == OutboundJob::Op::FtpUpload
                       || m_job.op == OutboundJob::Op::FtpUploadDir
                   ? QStringLiteral("%1 -> %2").arg(m_job.localPath, remote)
                   : QStringLiteral("%1 -> %2").arg(remote, m_job.localPath);
    }
    if (m_job.op == OutboundJob::Op::Send)
        return QStringLiteral("%1 -> %2").arg(m_job.localPath, m_job.remotePath);
    return QStringLiteral("%1 -> %2").arg(m_job.remotePath, m_job.localPath);
}

void OutboundTask::logProgress(qint64 done, qint64 total, bool force)
{
    if (m_config.progressCallback)
        m_config.progressCallback(done, total, m_job.remotePath);
    if (!force && m_progressTimer.elapsed() < kProgressIntervalMs)
        return;
    m_progressTimer.restart();
    const double percent = total > 0 ? done * 100.0 / total : 100.0;
    Log::info(Log::taskScope(m_index + 1),
              QStringLiteral("[progress] %1/%2 (%3%)")
                  .arg(formatBytes(done), formatBytes(total))
                  .arg(QString::number(percent, 'f', 1)));
}

void OutboundTask::logFileDone(const QString &status, const QString &code) const
{
    if (m_config.fileCallback)
        m_config.fileCallback(status, m_job.remotePath, code);
    QString sid = m_id;
    const int dash = sid.lastIndexOf(QLatin1Char('-'));
    if (dash >= 0)
        sid = sid.mid(dash + 1);
    if (sid.isEmpty())
        sid = QStringLiteral("unknown");

    QString opText;
    switch (m_job.op) {
    case OutboundJob::Op::Send:
        opText = QStringLiteral("push");
        break;
    case OutboundJob::Op::Pull:
        opText = QStringLiteral("pull");
        break;
    case OutboundJob::Op::SendDir:
        opText = QStringLiteral("push-dir");
        break;
    case OutboundJob::Op::PullDir:
        opText = QStringLiteral("pull-dir");
        break;
    case OutboundJob::Op::FtpUpload:
        opText = QStringLiteral("ftp-push");
        break;
    case OutboundJob::Op::FtpDownload:
        opText = QStringLiteral("ftp-pull");
        break;
    case OutboundJob::Op::FtpUploadDir:
        opText = QStringLiteral("ftp-push-dir");
        break;
    case OutboundJob::Op::FtpDownloadDir:
        opText = QStringLiteral("ftp-pull-dir");
        break;
    }

    QString line = QStringLiteral("[FILE_DONE] sid=%1 op=%2 file=%3 size=%4 status=%5")
                       .arg(sid, opText, m_job.remotePath)
                       .arg(m_expectedSize)
                       .arg(status);
    if (!m_expectedSha.isEmpty())
        line += QStringLiteral(" sha256=%1").arg(m_expectedSha);
    if (!code.isEmpty())
        line += QStringLiteral(" code=%1").arg(code);

    QJsonObject fields;
    fields.insert(QStringLiteral("sid"), sid);
    fields.insert(QStringLiteral("op"), opText);
    fields.insert(QStringLiteral("file"), m_job.remotePath);
    fields.insert(QStringLiteral("size"), m_expectedSize);
    fields.insert(QStringLiteral("status"), status);
    if (!m_expectedSha.isEmpty())
        fields.insert(QStringLiteral("sha256"), m_expectedSha);
    if (!code.isEmpty())
        fields.insert(QStringLiteral("code"), code);

    Log::event(Log::taskScope(m_index + 1), QStringLiteral("file_done"), fields, line);
}

void OutboundTask::logDirDone(const OutboundJob &dirJob, int files, int ok, int skipped,
                              int failed, int deleted, int planned, int dirs) const
{
    QString opText;
    switch (dirJob.op) {
    case OutboundJob::Op::SendDir:
        opText = QStringLiteral("push-dir");
        break;
    case OutboundJob::Op::FtpUploadDir:
        opText = QStringLiteral("ftp-push-dir");
        break;
    case OutboundJob::Op::FtpDownloadDir:
        opText = QStringLiteral("ftp-pull-dir");
        break;
    default:
        opText = QStringLiteral("pull-dir");
        break;
    }
    // dir 放在最后：目录名可能含空格，脚本按「dir=(.*)$」取剩余部分即可。
    // 注意：文本行格式自 P6 起冻结，新字段只能进 JSON 字段或另起新事件（见下方 DIR_DELETED）。
    QString line = QStringLiteral("[DIR_DONE] op=%1 files=%2 ok=%3 skipped=%4 failed=%5")
                       .arg(opText)
                       .arg(files)
                       .arg(ok)
                       .arg(skipped)
                       .arg(failed);
    if (failed > 0 && !m_errorCode.isEmpty())
        line += QStringLiteral(" code=%1").arg(m_errorCode);
    line += QStringLiteral(" dir=%1").arg(dirJob.remotePath);

    QJsonObject fields;
    fields.insert(QStringLiteral("op"), opText);
    fields.insert(QStringLiteral("files"), files);
    fields.insert(QStringLiteral("ok"), ok);
    fields.insert(QStringLiteral("skipped"), skipped);
    fields.insert(QStringLiteral("failed"), failed);
    fields.insert(QStringLiteral("deleted"), deleted);
    fields.insert(QStringLiteral("planned"), planned);
    fields.insert(QStringLiteral("dirs"), dirs);
    if (m_config.dryRun)
        fields.insert(QStringLiteral("dry_run"), true);
    if (failed > 0 && !m_errorCode.isEmpty())
        fields.insert(QStringLiteral("code"), m_errorCode);
    fields.insert(QStringLiteral("dir"), dirJob.remotePath);

    Log::event(Log::taskScope(m_index + 1), QStringLiteral("dir_done"), fields, line);

    // 镜像删除单独一行，避免改变 [DIR_DONE] 的既有文本格式。
    if (deleted > 0) {
        const QString delLine = QStringLiteral("[DIR_DELETED] op=%1 deleted=%2 dir=%3")
                                    .arg(opText)
                                    .arg(deleted)
                                    .arg(dirJob.remotePath);
        QJsonObject delFields;
        delFields.insert(QStringLiteral("op"), opText);
        delFields.insert(QStringLiteral("deleted"), deleted);
        delFields.insert(QStringLiteral("dir"), dirJob.remotePath);
        Log::event(Log::taskScope(m_index + 1), QStringLiteral("dir_deleted"), delFields, delLine);
    }
}
