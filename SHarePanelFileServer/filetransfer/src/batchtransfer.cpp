#include "batchtransfer.h"

#include "transferclient.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QUuid>
#include <QtGlobal>

BatchTransferManager::BatchTransferManager(QObject *parent)
    : QObject(parent)
{
}

void BatchTransferManager::setConfig(const BatchConfig &cfg)
{
    m_config = cfg;
    m_config.host = cfg.host.trimmed();
    m_config.maxConcurrent = qBound(1, cfg.maxConcurrent, 4);
    m_config.timeoutSecs = qBound(1, cfg.timeoutSecs, 3600);
    m_config.chunkSize = qBound(1, cfg.chunkSize, 8 * 1024 * 1024);
}

BatchConfig BatchTransferManager::config() const
{
    return m_config;
}

QString BatchTransferManager::formatSize(qint64 bytes)
{
    if (bytes < 1024)
        return QStringLiteral("%1 B").arg(bytes);
    if (bytes < 1024LL * 1024)
        return QStringLiteral("%1 KB").arg(QString::number(bytes / 1024.0, 'f', 1));
    if (bytes < 1024LL * 1024 * 1024)
        return QStringLiteral("%1 MB").arg(QString::number(bytes / 1048576.0, 'f', 1));
    return QStringLiteral("%1 GB").arg(QString::number(bytes / 1073741824.0, 'f', 1));
}

QString BatchTransferManager::displayName(const BatchTask &t)
{
    if (t.op == QLatin1String("pull")) {
        const QString name = QFileInfo(t.remotePath).fileName();
        return name.isEmpty() ? t.remotePath : name;
    }
    const QString name = QFileInfo(t.localPath).fileName();
    return name.isEmpty() ? t.localPath : name;
}

void BatchTransferManager::emitLog(const QString &text)
{
    emit logLine(QStringLiteral("[%1] %2")
                     .arg(QDateTime::currentDateTime().toString(QStringLiteral("HH:mm:ss")), text));
}

int BatchTransferManager::indexOf(const QString &id) const
{
    for (int i = 0; i < m_tasks.size(); ++i) {
        if (m_tasks.at(i).id == id)
            return i;
    }
    return -1;
}

QString BatchTransferManager::enqueueSend(const QString &localPath, const QString &remotePath)
{
    BatchTask t;
    t.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    t.op = QStringLiteral("send");
    t.localPath = QFileInfo(localPath).absoluteFilePath();

    const QFileInfo info(t.localPath);
    t.size = (info.exists() && info.isFile()) ? info.size() : 0;
    const QString trimmed = remotePath.trimmed();
    t.remotePath = trimmed.isEmpty() ? info.fileName() : trimmed;
    t.status = BatchTaskStatus::Waiting;

    m_tasks.append(t);
    emit taskAdded(t.id);
    emitLog(QStringLiteral("入队 send：%1（%2）→ %3")
                .arg(displayName(t), formatSize(t.size), t.remotePath));
    return t.id;
}

QString BatchTransferManager::enqueuePull(const QString &remotePath, const QString &localDir)
{
    BatchTask t;
    t.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    t.op = QStringLiteral("pull");
    t.remotePath = remotePath.trimmed();

    QString name = QFileInfo(t.remotePath).fileName();
    if (name.isEmpty())
        name = QStringLiteral("download");
    const QString dir = QDir(localDir.trimmed()).absolutePath();
    t.localPath = QFileInfo(QDir(dir).absoluteFilePath(name)).absoluteFilePath();
    t.size = 0; // 待服务端 ready 后更新
    t.status = BatchTaskStatus::Waiting;

    m_tasks.append(t);
    emit taskAdded(t.id);
    emitLog(QStringLiteral("入队 pull：%1 → %2（大小待定）")
                .arg(t.remotePath, t.localPath));
    return t.id;
}

QList<BatchTask> BatchTransferManager::tasks() const
{
    return m_tasks;
}

BatchTask BatchTransferManager::task(const QString &id) const
{
    const int idx = indexOf(id);
    return idx < 0 ? BatchTask() : m_tasks.at(idx);
}

CliOptions BatchTransferManager::buildOptions(const BatchTask &t) const
{
    CliOptions options;
    options.listenEnabled = false;
    options.host = m_config.host;
    options.targetPort = m_config.port;
    options.resume = m_config.resume;
    options.overwrite = m_config.overwrite;
    options.timeoutSecs = m_config.timeoutSecs;
    options.chunkSize = m_config.chunkSize;

    if (t.op == QLatin1String("pull")) {
        options.op = CliOptions::Op::Pull;
        options.remotePath = t.remotePath;
        options.destPath = t.localPath;
    } else {
        options.op = CliOptions::Op::Send;
        options.sourcePath = t.localPath;
        options.destPath = t.remotePath;
    }
    return options;
}

void BatchTransferManager::start()
{
    if (m_running) {
        emitLog(QStringLiteral("批量传输正在进行中，忽略重复开始"));
        return;
    }

    m_running = true;
    m_paused = false;
    m_batchNotified = false;
    emitLog(QStringLiteral("批量开始：共 %1 个任务，并发 %2")
                .arg(m_tasks.size())
                .arg(qBound(1, m_config.maxConcurrent, 4)));

    if (m_tasks.isEmpty()) {
        m_running = false;
        emitLog(QStringLiteral("没有可执行的任务"));
        return;
    }
    schedule();
}

void BatchTransferManager::schedule()
{
    if (!m_running || m_paused || m_scheduling)
        return;

    m_scheduling = true;
    const int limit = qBound(1, m_config.maxConcurrent, 4);
    while (m_active.size() < limit) {
        int next = -1;
        for (int i = 0; i < m_tasks.size(); ++i) {
            if (m_tasks.at(i).status == BatchTaskStatus::Waiting) {
                next = i;
                break;
            }
        }
        if (next < 0)
            break;
        startTask(next);
    }
    m_scheduling = false;

    maybeFinishBatch();
}

void BatchTransferManager::startTask(int index)
{
    const QString id = m_tasks.at(index).id;
    const BatchTask snapshot = m_tasks.at(index);

    m_tasks[index].status = BatchTaskStatus::Running;
    m_tasks[index].message.clear();
    m_tasks[index].exitCode = 0;
    m_tasks[index].speedBps = 0.0;
    emit taskUpdated(id);

    emitLog(QStringLiteral("开始 %1：%2（%3）")
                .arg(snapshot.op, displayName(snapshot), formatSize(snapshot.size)));
    if (snapshot.op == QLatin1String("pull")) {
        emitLog(QStringLiteral("  pull 目标：%1 ← %2")
                    .arg(snapshot.localPath, snapshot.remotePath));
    }

    TransferClient *client = new TransferClient(buildOptions(snapshot), this);
    m_active.insert(id, client);

    connect(client, &TransferClient::progress, this,
            [this, id, client](qint64 transferred, qint64 total, double bps) {
                if (m_active.value(id, nullptr) != client)
                    return;
                const int idx = indexOf(id);
                if (idx < 0)
                    return;
                if (total > 0)
                    m_tasks[idx].size = total;
                m_tasks[idx].transferred = transferred;
                m_tasks[idx].speedBps = bps;
                emit taskProgress(id, transferred, m_tasks.at(idx).size, bps);
            });
    connect(client, &TransferClient::finished, this,
            [this, id, client](int exitCode, const QString &summary) {
                onClientFinished(id, client, exitCode, summary);
            });

    client->start();
}

void BatchTransferManager::onClientFinished(const QString &id, TransferClient *client,
                                            int exitCode, const QString &summary)
{
    if (m_active.value(id, nullptr) != client)
        return;
    m_active.remove(id);
    client->deleteLater();

    const int idx = indexOf(id);
    if (idx < 0) {
        schedule();
        return;
    }

    const BatchTask current = m_tasks.at(idx);

    if (current.status == BatchTaskStatus::Paused) {
        // 暂停引发的 finished(7) 不计入失败，保留已传字节
        m_tasks[idx].speedBps = 0.0;
        m_tasks[idx].message = QStringLiteral("已暂停（可从 %1 续传）")
                                   .arg(formatSize(m_tasks.at(idx).transferred));
        emit taskProgress(id, current.transferred, current.size, 0.0);
        emit taskUpdated(id);
        schedule();
        return;
    }
    if (current.status == BatchTaskStatus::Cancelled) {
        m_tasks[idx].speedBps = 0.0;
        emit taskProgress(id, current.transferred, current.size, 0.0);
        emit taskUpdated(id);
        schedule();
        return;
    }

    if (exitCode == 0) {
        m_tasks[idx].status = BatchTaskStatus::Completed;
        m_tasks[idx].exitCode = 0;
        m_tasks[idx].speedBps = 0.0;
        m_tasks[idx].transferred = m_tasks.at(idx).size;
        m_tasks[idx].message = summary;
        emit taskProgress(id, m_tasks.at(idx).size, m_tasks.at(idx).size, 0.0);
        emit taskUpdated(id);
        emit taskFinished(id, static_cast<int>(BatchTaskStatus::Completed), summary);
        emitLog(QStringLiteral("完成 %1：%2（%3）")
                    .arg(current.op, displayName(current), formatSize(m_tasks.at(idx).size)));
    } else {
        m_tasks[idx].status = BatchTaskStatus::Failed;
        m_tasks[idx].exitCode = exitCode;
        m_tasks[idx].speedBps = 0.0;
        m_tasks[idx].message = summary;
        emit taskProgress(id, current.transferred, current.size, 0.0);
        emit taskUpdated(id);
        emit taskFinished(id, static_cast<int>(BatchTaskStatus::Failed), summary);
        emitLog(QStringLiteral("失败 %1：%2（%3，退出码 %4）：%5")
                    .arg(current.op, displayName(current), formatSize(current.size))
                    .arg(exitCode)
                    .arg(summary));
    }

    schedule();
}

void BatchTransferManager::maybeFinishBatch()
{
    if (!m_running || m_batchNotified)
        return;

    int completed = 0;
    int failed = 0;
    int cancelled = 0;
    for (int i = 0; i < m_tasks.size(); ++i) {
        switch (m_tasks.at(i).status) {
        case BatchTaskStatus::Completed:
            ++completed;
            break;
        case BatchTaskStatus::Failed:
            ++failed;
            break;
        case BatchTaskStatus::Cancelled:
            ++cancelled;
            break;
        default:
            return; // 仍有 Waiting/Running/Paused 任务
        }
    }

    m_batchNotified = true;
    m_running = false;
    m_paused = false;
    emitLog(QStringLiteral("批量结束：完成 %1 / 失败 %2 / 取消 %3")
                .arg(completed)
                .arg(failed)
                .arg(cancelled));
    emit batchFinished(completed, failed, cancelled);
}

void BatchTransferManager::pauseAll()
{
    if (!m_running) {
        emitLog(QStringLiteral("批量未在运行，无需暂停"));
        return;
    }
    m_paused = true;

    QStringList ids;
    for (int i = 0; i < m_tasks.size(); ++i) {
        if (m_tasks.at(i).status == BatchTaskStatus::Running)
            ids << m_tasks.at(i).id;
    }

    for (const QString &id : ids) {
        const int idx = indexOf(id);
        if (idx < 0)
            continue;
        const BatchTask snapshot = m_tasks.at(idx);
        m_tasks[idx].status = BatchTaskStatus::Paused;
        m_tasks[idx].speedBps = 0.0;
        m_tasks[idx].message = QStringLiteral("已暂停（已传 %1）")
                                   .arg(formatSize(m_tasks.at(idx).transferred));
        emit taskProgress(id, snapshot.transferred, snapshot.size, 0.0);
        emit taskUpdated(id);
        emitLog(QStringLiteral("暂停 %1：%2（%3，已传 %4）")
                    .arg(snapshot.op, displayName(snapshot), formatSize(snapshot.size),
                         formatSize(snapshot.transferred)));
    }
    emitLog(QStringLiteral("已暂停：不再启动新任务，共暂停 %1 个运行中任务").arg(ids.size()));

    // 标记完成后再 abort，finished(7) 不会被计入失败
    for (const QString &id : ids) {
        TransferClient *client = m_active.value(id, nullptr);
        if (client)
            client->abortTransfer();
    }
}

void BatchTransferManager::resumeAll()
{
    if (!m_running) {
        emitLog(QStringLiteral("批量已结束，请重新开始"));
        return;
    }
    m_paused = false;

    QStringList ids;
    for (int i = 0; i < m_tasks.size(); ++i) {
        if (m_tasks.at(i).status == BatchTaskStatus::Paused)
            ids << m_tasks.at(i).id;
    }

    // 暂停任务重新入队（追加到队尾），从 .part 续传点继续
    QList<BatchTask> moved;
    QList<BatchTask> kept;
    for (int i = 0; i < m_tasks.size(); ++i) {
        if (m_tasks.at(i).status == BatchTaskStatus::Paused) {
            BatchTask t = m_tasks.at(i);
            t.status = BatchTaskStatus::Waiting;
            t.speedBps = 0.0;
            t.message = QStringLiteral("等待续传（已传 %1）").arg(formatSize(t.transferred));
            moved.append(t);
        } else {
            kept.append(m_tasks.at(i));
        }
    }
    m_tasks = kept + moved;

    for (const BatchTask &t : qAsConst(moved)) {
        emit taskUpdated(t.id);
        emitLog(QStringLiteral("恢复 %1：%2（%3，从 %4 续传）")
                    .arg(t.op, displayName(t), formatSize(t.size), formatSize(t.transferred)));
    }
    if (!moved.isEmpty())
        emitLog(QStringLiteral("继续传输：重新入队 %1 个任务").arg(moved.size()));

    schedule();
}

void BatchTransferManager::cancelTask(const QString &id)
{
    const int idx = indexOf(id);
    if (idx < 0)
        return;

    const BatchTask snapshot = m_tasks.at(idx);
    if (snapshot.status == BatchTaskStatus::Completed
        || snapshot.status == BatchTaskStatus::Failed
        || snapshot.status == BatchTaskStatus::Cancelled) {
        return;
    }

    const bool wasActive = (snapshot.status == BatchTaskStatus::Running);
    const bool isPull = snapshot.op == QLatin1String("pull");

    m_tasks[idx].status = BatchTaskStatus::Cancelled;
    m_tasks[idx].exitCode = 7;
    m_tasks[idx].speedBps = 0.0;
    m_tasks[idx].message = QStringLiteral("已取消");
    emit taskProgress(id, snapshot.transferred, snapshot.size, 0.0);
    emit taskUpdated(id);
    emit taskFinished(id, static_cast<int>(BatchTaskStatus::Cancelled),
                     m_tasks.at(idx).message);

    QString detail;
    if (wasActive) {
        // 先中止客户端（关闭本地文件句柄）再删除 .part，避免 Windows 占用
        TransferClient *client = m_active.value(id, nullptr);
        if (client)
            client->abortTransfer();
    }

    if (isPull) {
        const QString partPath = snapshot.localPath + QStringLiteral(".part");
        if (QFile::exists(partPath) && !QFile::remove(partPath))
            detail = QStringLiteral("（本地 .part 删除失败，请手动清理）");
        else
            detail = QStringLiteral("（本地 .part 已删除）");
    } else {
        detail = QStringLiteral("（远端 .part 保留，可续传）");
    }
    emitLog(QStringLiteral("取消 %1：%2（%3）%4")
                .arg(snapshot.op, displayName(snapshot), formatSize(snapshot.size), detail));

    schedule();
}

void BatchTransferManager::cancelAll()
{
    QStringList ids;
    for (int i = 0; i < m_tasks.size(); ++i) {
        const BatchTaskStatus status = m_tasks.at(i).status;
        if (status == BatchTaskStatus::Waiting || status == BatchTaskStatus::Running
            || status == BatchTaskStatus::Paused) {
            ids << m_tasks.at(i).id;
        }
    }
    if (ids.isEmpty()) {
        emitLog(QStringLiteral("没有待取消的任务"));
        return;
    }
    emitLog(QStringLiteral("全部取消：共 %1 个任务").arg(ids.size()));
    for (const QString &id : ids)
        cancelTask(id);
}

void BatchTransferManager::clearFinished()
{
    const int before = m_tasks.size();
    QList<BatchTask> kept;
    kept.reserve(m_tasks.size());
    for (int i = 0; i < m_tasks.size(); ++i) {
        const BatchTaskStatus status = m_tasks.at(i).status;
        const bool finished = (status == BatchTaskStatus::Completed
                               || status == BatchTaskStatus::Failed
                               || status == BatchTaskStatus::Cancelled);
        if (finished && !m_active.contains(m_tasks.at(i).id))
            continue;
        kept.append(m_tasks.at(i));
    }
    m_tasks = kept;

    const int removed = before - m_tasks.size();
    if (removed > 0)
        emitLog(QStringLiteral("清空已完成：移除 %1 个任务").arg(removed));
    else
        emitLog(QStringLiteral("没有可清空的已结束任务"));
}

bool BatchTransferManager::isRunning() const
{
    return m_running;
}

bool BatchTransferManager::isPaused() const
{
    return m_paused;
}
