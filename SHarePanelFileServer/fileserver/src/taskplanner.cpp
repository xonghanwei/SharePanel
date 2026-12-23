#include "taskplanner.h"

#include "clioptions.h"
#include "filelockregistry.h"
#include "log.h"
#include "outbound_task.h"

#include <QDir>
#include <QFileInfo>
#include <QMutexLocker>
#include <QRegularExpression>
#include <QSet>
#include <QThreadPool>
#include <QtAlgorithms>

namespace {

void splitSpec(const QString &spec, QString *left, QString *right)
{
    const int eq = spec.indexOf(QLatin1Char('='));
    if (eq < 0) {
        *left = spec.trimmed();
        right->clear();
        return;
    }
    *left = spec.left(eq).trimmed();
    *right = spec.mid(eq + 1).trimmed();
}

QString absoluteLocal(const QString &path)
{
    return QFileInfo(path).absoluteFilePath();
}

QString normalizedKey(const QString &path)
{
    QString key = absoluteLocal(path);
#ifdef Q_OS_WIN
    key = key.toLower();
#endif
    return key;
}

/** glob 转锚定正则：'*' 不跨 '/', '**' 跨目录, '?' 单个非 '/' 字符 */
QString globToRegex(const QString &glob)
{
    QString out;
    out.reserve(glob.size() * 2);
    for (int i = 0; i < glob.size(); ++i) {
        const QChar ch = glob.at(i);
        if (ch == QLatin1Char('*')) {
            if (i + 1 < glob.size() && glob.at(i + 1) == QLatin1Char('*')) {
                out += QStringLiteral(".*");
                ++i;
            } else {
                out += QStringLiteral("[^/]*");
            }
        } else if (ch == QLatin1Char('?')) {
            out += QStringLiteral("[^/]");
        } else if (ch == QLatin1Char('[')) {
            const int close = glob.indexOf(QLatin1Char(']'), i + 1);
            if (close > i + 1) {
                QString cls = glob.mid(i + 1, close - i - 1);
                if (cls.startsWith(QLatin1Char('!')))
                    cls = QLatin1Char('^') + cls.mid(1);
                out += QLatin1Char('[') + cls + QLatin1Char(']');
                i = close;
            } else {
                out += QStringLiteral("\\[");
            }
        } else {
            out += QRegularExpression::escape(QString(ch));
        }
    }
    return QStringLiteral("\\A") + out + QStringLiteral("\\z");
}

/** 文件名（去掉最后一个 '/' 之前的部分） */
QString baseNameOf(const QString &relative)
{
    const int slash = relative.lastIndexOf(QLatin1Char('/'));
    return slash >= 0 ? relative.mid(slash + 1) : relative;
}

bool patternMatches(const QString &pattern, const QString &relative)
{
    QString pat = QDir::fromNativeSeparators(pattern.trimmed());
    while (pat.startsWith(QLatin1String("./")))
        pat.remove(0, 2);
    while (pat.endsWith(QLatin1Char('/')))
        pat.chop(1);
    if (pat.isEmpty())
        return false;

    const QRegularExpression re(globToRegex(pat));
    if (!re.isValid())
        return false;

    const QString rel = QDir::fromNativeSeparators(relative);
    const bool anyLevel = !pat.contains(QLatin1Char('/'));

    if (re.match(rel).hasMatch())
        return true;
    if (anyLevel && re.match(baseNameOf(rel)).hasMatch())
        return true;

    // 命中的目录规则同样作用于其后代：逐级用祖先目录再匹配一次。
    int idx = -1;
    while ((idx = rel.indexOf(QLatin1Char('/'), idx + 1)) >= 0) {
        const QString ancestor = rel.left(idx);
        if (re.match(ancestor).hasMatch())
            return true;
        if (anyLevel && re.match(baseNameOf(ancestor)).hasMatch())
            return true;
    }
    return false;
}

} // namespace

namespace PathFilter {

bool matches(const QString &pattern, const QString &relative)
{
    return patternMatches(pattern, relative);
}

bool accepts(const QStringList &includes, const QStringList &excludes, const QString &relative)
{
    if (!includes.isEmpty()) {
        bool hit = false;
        for (const QString &pattern : includes) {
            if (patternMatches(pattern, relative)) {
                hit = true;
                break;
            }
        }
        if (!hit)
            return false;
    }
    for (const QString &pattern : excludes) {
        if (patternMatches(pattern, relative))
            return false;
    }
    return true;
}

} // namespace PathFilter

bool buildOutboundJobs(const CliOptions &options, QVector<OutboundJob> *jobs, QString *error)
{
    jobs->clear();

    if (!options.op.isEmpty()) {
        OutboundJob job;
        if (options.op == QLatin1String("send")) {
            job.op = OutboundJob::Op::Send;
            job.localPath = absoluteLocal(options.sourcePath);
            job.remotePath = options.destPath.isEmpty()
                                 ? QFileInfo(job.localPath).fileName()
                                 : options.destPath;
        } else {
            job.op = OutboundJob::Op::Pull;
            job.remotePath = options.remotePath;
            job.localPath = absoluteLocal(options.destPath.isEmpty()
                                              ? QFileInfo(job.remotePath).fileName()
                                              : options.destPath);
            if (job.localPath.isEmpty()) {
                if (error)
                    *error = QStringLiteral("无法推导 --op pull 的本地目标路径");
                return false;
            }
        }
        jobs->append(job);
        return true;
    }

    for (const QString &spec : options.sendSpecs) {
        QString local;
        QString remote;
        splitSpec(spec, &local, &remote);
        if (local.isEmpty()) {
            if (error)
                *error = QStringLiteral("--send 缺少本地路径：%1").arg(spec);
            return false;
        }
        OutboundJob job;
        job.op = OutboundJob::Op::Send;
        job.localPath = absoluteLocal(local);
        job.remotePath = remote.isEmpty() ? QFileInfo(job.localPath).fileName() : remote;
        jobs->append(job);
    }

    for (const QString &spec : options.pullSpecs) {
        QString remote;
        QString local;
        splitSpec(spec, &remote, &local);
        if (remote.isEmpty()) {
            if (error)
                *error = QStringLiteral("--pull 缺少远端路径：%1").arg(spec);
            return false;
        }
        OutboundJob job;
        job.op = OutboundJob::Op::Pull;
        job.remotePath = remote;
        job.localPath = absoluteLocal(local.isEmpty() ? QFileInfo(remote).fileName() : local);
        jobs->append(job);
    }

    for (const QString &spec : options.sendDirSpecs) {
        QString local;
        QString remote;
        splitSpec(spec, &local, &remote);
        if (local.isEmpty()) {
            if (error)
                *error = QStringLiteral("--send-dir 缺少本地目录：%1").arg(spec);
            return false;
        }
        OutboundJob job;
        job.op = OutboundJob::Op::SendDir;
        job.localPath = absoluteLocal(local);
        job.remotePath = remote.isEmpty() ? QFileInfo(job.localPath).fileName() : remote;
        jobs->append(job);
    }

    for (const QString &spec : options.pullDirSpecs) {
        QString remote;
        QString local;
        splitSpec(spec, &remote, &local);
        if (remote.isEmpty()) {
            if (error)
                *error = QStringLiteral("--pull-dir 缺少远端目录：%1").arg(spec);
            return false;
        }
        OutboundJob job;
        job.op = OutboundJob::Op::PullDir;
        QDir remoteDir(remote);
        job.remotePath = QDir::fromNativeSeparators(remoteDir.path());
        const QString base = QFileInfo(job.remotePath).fileName();
        job.localPath = absoluteLocal(local.isEmpty() ? base : local);
        jobs->append(job);
    }

    for (const QString &spec : options.ftpUploadSpecs) {
        QString local;
        QString remote;
        splitSpec(spec, &local, &remote);
        if (local.isEmpty()) {
            if (error)
                *error = QStringLiteral("--ftp-upload 缺少本地路径：%1").arg(spec);
            return false;
        }
        OutboundJob job;
        job.op = OutboundJob::Op::FtpUpload;
        job.localPath = absoluteLocal(local);
        job.remotePath = remote.isEmpty() ? QFileInfo(job.localPath).fileName() : remote;
        jobs->append(job);
    }

    for (const QString &spec : options.ftpDownloadSpecs) {
        QString remote;
        QString local;
        splitSpec(spec, &remote, &local);
        if (remote.isEmpty()) {
            if (error)
                *error = QStringLiteral("--ftp-download 缺少远端路径：%1").arg(spec);
            return false;
        }
        OutboundJob job;
        job.op = OutboundJob::Op::FtpDownload;
        job.remotePath = remote;
        job.localPath = absoluteLocal(local.isEmpty() ? QFileInfo(remote).fileName() : local);
        jobs->append(job);
    }

    for (const QString &spec : options.ftpUploadDirSpecs) {
        QString local;
        QString remote;
        splitSpec(spec, &local, &remote);
        if (local.isEmpty()) {
            if (error)
                *error = QStringLiteral("--ftp-upload-dir 缺少本地目录：%1").arg(spec);
            return false;
        }
        const QString localDir = absoluteLocal(local);
        if (!QFileInfo(localDir).isDir()) {
            if (error)
                *error = QStringLiteral("--ftp-upload-dir 的本地目录不存在：%1").arg(localDir);
            return false;
        }
        OutboundJob job;
        job.op = OutboundJob::Op::FtpUploadDir;
        job.localPath = localDir;
        job.remotePath = remote.isEmpty() ? QFileInfo(localDir).fileName()
                                          : QDir::fromNativeSeparators(remote).trimmed();
        jobs->append(job);
    }

    for (const QString &spec : options.ftpDownloadDirSpecs) {
        QString remote;
        QString local;
        splitSpec(spec, &remote, &local);
        if (remote.isEmpty()) {
            if (error)
                *error = QStringLiteral("--ftp-download-dir 缺少远端目录：%1").arg(spec);
            return false;
        }
        OutboundJob job;
        job.op = OutboundJob::Op::FtpDownloadDir;
        QString normalized = QDir::fromNativeSeparators(remote).trimmed();
        while (normalized.endsWith(QLatin1Char('/')) && normalized.size() > 1)
            normalized.chop(1);
        job.remotePath = normalized;
        job.localPath = absoluteLocal(local.isEmpty() ? QFileInfo(normalized).fileName() : local);
        jobs->append(job);
    }

    return true;
}

TaskPlanner::TaskPlanner(const OutboundConfig &config, int maxOutbound, FileLockRegistry *locks,
                         TransferStats *stats, QObject *parent)
    : QObject(parent), m_config(config), m_locks(locks), m_stats(stats)
{
    m_pool = new QThreadPool;
    m_pool->setMaxThreadCount(qMax(1, maxOutbound));
    m_pool->setExpiryTimeout(30000);
    m_pending.storeRelaxed(0);
    m_shutdown.storeRelaxed(0);
}

TaskPlanner::~TaskPlanner()
{
    m_shutdown.storeRelease(1);
    if (m_pool) {
        m_pool->waitForDone();
        delete m_pool;
        m_pool = nullptr;
    }
    qDeleteAll(m_tasks);
    m_tasks.clear();
}

bool TaskPlanner::setJobs(const QVector<OutboundJob> &jobs, QString *error)
{
    QSet<QString> localTargets;
    for (const OutboundJob &job : jobs) {
        if (job.op != OutboundJob::Op::Pull && job.op != OutboundJob::Op::PullDir
            && job.op != OutboundJob::Op::FtpDownload)
            continue;
        const QString key = normalizedKey(job.localPath);
        if (localTargets.contains(key)) {
            if (error)
                *error = QStringLiteral("同一批任务中存在重复的本地目标：%1")
                             .arg(job.localPath);
            return false;
        }
        localTargets.insert(key);
    }

    for (const OutboundJob &job : jobs)
        m_tasks.append(new OutboundTask(m_tasks.size(), job, m_config, m_locks, m_stats,
                                        this, nullptr, nullptr));
    return true;
}

void TaskPlanner::start()
{
    QVector<OutboundTask *> initial;
    {
        QMutexLocker locker(&m_mutex);
        if (m_started)
            return;
        m_started = true;
        const int count = qMin(m_pool->maxThreadCount(), m_tasks.size());
        for (int i = 0; i < count; ++i) {
            m_pending.fetchAndAddOrdered(1);
            initial.append(m_tasks.at(i));
            ++m_scheduled;
        }
        if (m_tasks.isEmpty())
            m_done = true;
    }

    for (OutboundTask *task : initial)
        m_pool->start(task);

    // 空任务时必须在释放锁之后再发信号，避免槽函数重入 setJobs/cancel 造成死锁。
    if (initial.isEmpty()) {
        bool done = false;
        {
            QMutexLocker locker(&m_mutex);
            done = m_done;
        }
        if (done)
            emit allFinished();
    }
}

void TaskPlanner::cancel(int waitMs)
{
    m_shutdown.storeRelease(1);
    if (m_pool)
        m_pool->waitForDone(qMax(0, waitMs));
}

bool TaskPlanner::isDone() const
{
    QMutexLocker locker(&m_mutex);
    return m_done;
}

int TaskPlanner::aggregateExitCode() const
{
    for (OutboundTask *task : m_tasks) {
        if (task->exitCode() != 0)
            return task->exitCode();
    }
    return 0;
}

QString TaskPlanner::lastMessage() const
{
    QMutexLocker locker(&m_mutex);
    for (int i = m_tasks.size() - 1; i >= 0; --i) {
        if (!m_tasks.at(i)->message().isEmpty())
            return m_tasks.at(i)->message();
    }
    return QString();
}

void TaskPlanner::notifyFinished(OutboundTask *task)
{
    OutboundTask *next = nullptr;
    bool allDone = false;
    {
        QMutexLocker locker(&m_mutex);

        const bool failed = !task->success() && !task->skipped();
        if (failed && m_config.failFast)
            m_stopScheduling = true;

        if (!m_stopScheduling && m_scheduled < m_tasks.size()) {
            next = m_tasks.at(m_scheduled);
            ++m_scheduled;
            m_pending.fetchAndAddOrdered(1);
        }

        const int remaining = m_pending.fetchAndAddOrdered(-1);
        if (remaining == 1 && (m_scheduled >= m_tasks.size() || m_stopScheduling)) {
            m_done = true;
            allDone = true;
        }
    }

    if (next)
        m_pool->start(next);
    if (allDone)
        emit allFinished();
}

bool TaskPlanner::scheduleWorker(OutboundTask *worker)
{
    if (!m_pool)
        return false;
    if (m_shutdown.loadAcquire() != 0)
        return false;
    if (m_stopScheduling)
        return false;
    m_pool->start(worker);
    return true;
}

void TaskPlanner::releaseThreadForChildren()
{
    if (m_pool)
        m_pool->releaseThread();
}

void TaskPlanner::reserveThreadForParent()
{
    if (m_pool)
        m_pool->reserveThread();
}
