#include "transfermanager.h"

#include "filelockregistry.h"
#include "log.h"
#include "taskplanner.h"

#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QUuid>

#include <algorithm>

namespace {
constexpr int kMaxActive = 3;
constexpr int kRetries = 3;

QString actionText(const QString &action)
{
    if (action == QLatin1String("push"))
        return QStringLiteral("推送文件");
    if (action == QLatin1String("pushDir"))
        return QStringLiteral("推送目录");
    if (action == QLatin1String("pull"))
        return QStringLiteral("拉取文件");
    if (action == QLatin1String("pullDir"))
        return QStringLiteral("拉取目录");
    if (action == QLatin1String("sync"))
        return QStringLiteral("目录同步");
    return action;
}
} // namespace

TransferManager::TransferManager(const ServerConfig &config, QObject *parent)
    : QThread(parent), m_config(config)
{
}

TransferManager::~TransferManager()
{
    stop();
}

void TransferManager::run()
{
    m_locks = new FileLockRegistry(m_config.storeDir + QStringLiteral("/.locks"), 30);
    m_stats = new TransferStats;
    exec();

    for (TaskPlanner *planner : m_running)
        delete planner;
    m_running.clear();
    delete m_stats;
    m_stats = nullptr;
    delete m_locks;
    m_locks = nullptr;
}

void TransferManager::stop()
{
    requestInterruption();
    {
        QMutexLocker locker(&m_mutex);
        for (auto it = m_jobs.begin(); it != m_jobs.end(); ++it) {
            if (it->state == QLatin1String("queued") || it->state == QLatin1String("running"))
                it->state = QStringLiteral("cancelled");
        }
        m_queue.clear();
    }
    for (TaskPlanner *planner : m_running)
        planner->cancel(0);
    quit();
    wait(5000);
}

QString TransferManager::submit(const TransferRequest &request, QString *error)
{
    static const QStringList kActions = {QStringLiteral("push"), QStringLiteral("pushDir"),
                                         QStringLiteral("pull"), QStringLiteral("pullDir"),
                                         QStringLiteral("sync")};
    if (!kActions.contains(request.action)) {
        if (error)
            *error = QStringLiteral("不支持的传输类型：%1").arg(request.action);
        return QString();
    }
    if (request.host.isEmpty() || request.port == 0) {
        if (error)
            *error = QStringLiteral("目标终端地址无效");
        return QString();
    }

    QString localTarget = request.localPath;
    const QFileInfo local(request.localPath);
    const bool pushFromLocal = request.action == QLatin1String("push")
                               || request.action == QLatin1String("pushDir")
                               || request.action == QLatin1String("sync");
    if (pushFromLocal) {
        if (!local.exists()) {
            if (error)
                *error = QStringLiteral("本地路径不存在：%1").arg(request.localPath);
            return QString();
        }
        if (request.action != QLatin1String("push") && !local.isDir()) {
            if (error)
                *error = QStringLiteral("目录同步需要选择目录：%1").arg(request.localPath);
            return QString();
        }
        if (request.action == QLatin1String("push") && !local.isFile()) {
            if (error)
                *error = QStringLiteral("推送文件需要选择文件：%1").arg(request.localPath);
            return QString();
        }
    } else {
        // 拉取：本地目标可以尚不存在，由传输任务创建
        if (request.localPath.trimmed().isEmpty()) {
            if (error)
                *error = QStringLiteral("缺少本地目标路径");
            return QString();
        }
        if (request.action == QLatin1String("pull")) {
            const QFileInfo targetInfo(localTarget);
            if (targetInfo.isDir() || localTarget.endsWith(QLatin1Char('/'))
                || localTarget.endsWith(QLatin1Char('\\'))) {
                localTarget = QDir(localTarget).filePath(QFileInfo(request.remotePath).fileName());
            }
            if (localTarget.trimmed().isEmpty()) {
                if (error)
                    *error = QStringLiteral("缺少本地目标文件路径");
                return QString();
            }
        }
    }

    Job job;
    job.id = QUuid::createUuid().toString(QUuid::WithoutBraces).left(12);
    job.action = request.action;
    job.peerId = request.peerId;
    job.peerName = request.peerName;
    job.host = request.host;
    job.port = request.port;
    job.localPath = localTarget;
    job.remotePath = request.remotePath.trimmed();
    if (job.remotePath.isEmpty()) {
        if (request.action == QLatin1String("push") || request.action == QLatin1String("pull"))
            job.remotePath = QFileInfo(job.localPath).fileName();
    }
    job.deleteExtras = request.deleteExtras;
    job.overwrite = request.overwrite
                    || request.action == QLatin1String("push")
                    || request.action == QLatin1String("pull");
    job.state = QStringLiteral("queued");
    job.createdMs = QDateTime::currentMSecsSinceEpoch();
    job.message = actionText(request.action);

    {
        QMutexLocker locker(&m_mutex);
        m_jobs.insert(job.id, job);
        m_queue.append(job.id);
    }

    QMetaObject::invokeMethod(this, [this]() { startNext(); }, Qt::QueuedConnection);
    return job.id;
}

bool TransferManager::cancel(const QString &id)
{
    TaskPlanner *planner = nullptr;
    {
        QMutexLocker locker(&m_mutex);
        auto it = m_jobs.find(id);
        if (it == m_jobs.end())
            return false;
        if (it->state == QLatin1String("done") || it->state == QLatin1String("failed")
            || it->state == QLatin1String("cancelled"))
            return false;
        it->state = QStringLiteral("cancelled");
        it->message = QStringLiteral("已取消");
        it->endedMs = QDateTime::currentMSecsSinceEpoch();
        m_queue.removeAll(id);
        planner = m_running.value(id, nullptr);
    }
    if (planner)
        planner->cancel(0);
    return true;
}

QJsonArray TransferManager::snapshot() const
{
    QVector<Job> jobs;
    {
        QMutexLocker locker(&m_mutex);
        jobs.reserve(m_jobs.size());
        for (const Job &job : m_jobs)
            jobs.append(job);
    }
    std::sort(jobs.begin(), jobs.end(),
              [](const Job &a, const Job &b) { return a.createdMs > b.createdMs; });

    QJsonArray array;
    for (const Job &job : jobs) {
        QJsonObject object;
        object.insert(QStringLiteral("id"), job.id);
        object.insert(QStringLiteral("action"), job.action);
        object.insert(QStringLiteral("actionText"), actionText(job.action));
        object.insert(QStringLiteral("peerId"), job.peerId);
        object.insert(QStringLiteral("peerName"), job.peerName);
        object.insert(QStringLiteral("host"), job.host);
        object.insert(QStringLiteral("port"), job.port);
        object.insert(QStringLiteral("localPath"), job.localPath);
        object.insert(QStringLiteral("remotePath"), job.remotePath);
        object.insert(QStringLiteral("deleteExtras"), job.deleteExtras);
        object.insert(QStringLiteral("state"), job.state);
        object.insert(QStringLiteral("done"), static_cast<double>(job.done));
        object.insert(QStringLiteral("total"), static_cast<double>(job.total));
        object.insert(QStringLiteral("currentFile"), job.currentFile);
        object.insert(QStringLiteral("filesOk"), job.filesOk);
        object.insert(QStringLiteral("filesSkipped"), job.filesSkipped);
        object.insert(QStringLiteral("filesFailed"), job.filesFailed);
        object.insert(QStringLiteral("message"), job.message);
        object.insert(QStringLiteral("createdMs"), static_cast<double>(job.createdMs));
        object.insert(QStringLiteral("startedMs"), static_cast<double>(job.startedMs));
        object.insert(QStringLiteral("endedMs"), static_cast<double>(job.endedMs));
        object.insert(QStringLiteral("retries"), kRetries);
        array.append(object);
    }
    return array;
}

void TransferManager::startNext()
{
    QStringList starting;
    {
        QMutexLocker locker(&m_mutex);
        while (m_active < kMaxActive && !m_queue.isEmpty()) {
            const QString id = m_queue.takeFirst();
            auto it = m_jobs.find(id);
            if (it == m_jobs.end() || it->state != QLatin1String("queued"))
                continue;
            it->state = QStringLiteral("running");
            it->startedMs = QDateTime::currentMSecsSinceEpoch();
            it->message.clear();
            ++m_active;
            starting.append(id);
        }
    }
    for (const QString &id : starting)
        startJob(id);
}

void TransferManager::startJob(const QString &id)
{
    TransferRequest request;
    {
        QMutexLocker locker(&m_mutex);
        auto it = m_jobs.find(id);
        if (it == m_jobs.end())
            return;
        request.action = it->action;
        request.peerId = it->peerId;
        request.peerName = it->peerName;
        request.host = it->host;
        request.port = it->port;
        request.localPath = it->localPath;
        request.remotePath = it->remotePath;
        request.deleteExtras = it->deleteExtras;
        request.overwrite = it->overwrite;
    }

    OutboundConfig config;
    config.host = request.host;
    config.port = request.port;
    config.timeoutSecs = m_config.timeoutSecs;
    config.chunkSize = m_config.chunkSize;
    config.retries = kRetries;
    config.resume = true;
    config.overwrite = request.overwrite;
    config.dirParallel = 1;
    config.remoteCheck = request.action == QLatin1String("pushDir")
                         || request.action == QLatin1String("sync");
    config.deleteExtras = request.deleteExtras && request.action == QLatin1String("sync");

    config.progressCallback = [this, id](qint64 done, qint64 total, const QString &file) {
        QMutexLocker locker(&m_mutex);
        auto it = m_jobs.find(id);
        if (it == m_jobs.end())
            return;
        it->state = QStringLiteral("running");
        it->done = done;
        it->total = total;
        it->currentFile = file;
    };
    config.fileCallback = [this, id](const QString &status, const QString &file,
                                     const QString &code) {
        QMutexLocker locker(&m_mutex);
        auto it = m_jobs.find(id);
        if (it == m_jobs.end())
            return;
        if (status == QLatin1String("ok")) {
            ++it->filesOk;
        } else if (status == QLatin1String("skipped")) {
            ++it->filesSkipped;
        } else {
            ++it->filesFailed;
            it->message = code.isEmpty() ? QStringLiteral("失败：%1").arg(file)
                                         : QStringLiteral("%1：%2").arg(code, file);
        }
    };

    OutboundJob job;
    if (request.action == QLatin1String("push"))
        job.op = OutboundJob::Op::Send;
    else if (request.action == QLatin1String("pushDir") || request.action == QLatin1String("sync"))
        job.op = OutboundJob::Op::SendDir;
    else if (request.action == QLatin1String("pull"))
        job.op = OutboundJob::Op::Pull;
    else
        job.op = OutboundJob::Op::PullDir;
    job.localPath = request.localPath;
    job.remotePath = request.remotePath;

    auto *planner = new TaskPlanner(config, 1, m_locks, m_stats);
    QString error;
    if (!planner->setJobs({job}, &error)) {
        delete planner;
        {
            QMutexLocker locker(&m_mutex);
            auto it = m_jobs.find(id);
            if (it != m_jobs.end()) {
                it->state = QStringLiteral("failed");
                it->message = error;
                it->endedMs = QDateTime::currentMSecsSinceEpoch();
            }
            --m_active;
        }
        QMetaObject::invokeMethod(this, [this]() { startNext(); }, Qt::QueuedConnection);
        return;
    }

    {
        QMutexLocker locker(&m_mutex);
        m_running.insert(id, planner);
    }
    connect(planner, &TaskPlanner::allFinished, this,
            [this, id, planner]() { finishJob(id, planner); }, Qt::QueuedConnection);
    planner->start();
}

void TransferManager::finishJob(const QString &id, TaskPlanner *planner)
{
    const int code = planner->aggregateExitCode();
    const QString failure = planner->lastMessage();
    {
        QMutexLocker locker(&m_mutex);
        m_running.remove(id);
        auto it = m_jobs.find(id);
        if (it != m_jobs.end() && it->state != QLatin1String("cancelled")) {
            it->state = code == 0 ? QStringLiteral("done") : QStringLiteral("failed");
            if (code == 0)
                it->message = QStringLiteral("完成");
            else if (!failure.isEmpty())
                it->message = failure;
            else
                it->message = QStringLiteral("传输失败（退出码 %1）").arg(code);
            it->endedMs = QDateTime::currentMSecsSinceEpoch();
            if (code == 0 && it->total > 0)
                it->done = it->total;
        }
        --m_active;
    }
    planner->deleteLater();
    startNext();
}
