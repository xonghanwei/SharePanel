#include "distmanager.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMetaObject>
#include <QMutexLocker>
#include <QPointer>
#include <QRandomGenerator>
#include <QThreadPool>

#include "cloudlink.h"
#include "cloudmqttclient.h"
#include "cloudspool.h"
#include "distchunk.h"
#include "log.h"

namespace {

const char *kDistFilter = "fsdist/v1/#";
const char *kStatusFilter = "fsrelay/nodes/+/status"; ///< 在线集合来源（状态心跳）
const int kSpoolOnlineWindowMs = 90000;               ///< 状态心跳 90 s 内视为在线

QString distScope(const QString &sn)
{
    return QStringLiteral("DIST:%1").arg(sn.isEmpty() ? QStringLiteral("-") : sn);
}

void setError(QString *error, const QString &text)
{
    if (error)
        *error = text;
}

/** 主题段拆分：fsdist/v1/chunk/{taskId}/{fid}/{idx} → ["fsdist","v1","chunk",...] */
QStringList topicLevels(const QString &topic)
{
    return topic.split(QLatin1Char('/'));
}

QString genTaskId(const QString &sn)
{
    const quint32 stamp = static_cast<quint32>(QDateTime::currentMSecsSinceEpoch() & 0xFFFFFFFFu);
    const quint32 random = static_cast<quint32>(QRandomGenerator::global()->generate());
    // 12 位 SN 哈希 + 8 位毫秒戳 + 12 位随机数 = 32 位十六进制（15.3）
    return QStringLiteral("%1%2%3")
        .arg(static_cast<quint64>(qHash(sn)), 12, 16, QLatin1Char('0'))
        .arg(stamp, 8, 16, QLatin1Char('0'))
        .arg(random, 12, 16, QLatin1Char('0'));
}

QString spoolKey(const QString &sn, const QString &path)
{
    return sn + QLatin1Char('\n') + path;
}

/** 接收检查点目录（与 DistReceiver::saveBitmap 的落盘位置一致，R1） */
QString metaDirFor(const QString &storeRoot)
{
    return QDir(storeRoot).absoluteFilePath(QStringLiteral(".fileserver/dist-recv"));
}

/**
 * 云端暂存上传任务（大文件分流的数据通道）：在线程池里执行阻塞的
 * CloudSpool::uploadFile，完成后回到 DistManager 主线程更新状态。
 */
class DistSpoolUploadTask : public QObject, public QRunnable
{
public:
    DistSpoolUploadTask(const QPointer<DistManager> &owner, CloudSpool *spool,
                        const QString &localPath, const QString &remotePath,
                        const QString &targetSn)
        : m_owner(owner)
        , m_spool(spool)
        , m_localPath(localPath)
        , m_remotePath(remotePath)
        , m_targetSn(targetSn)
    {
        setAutoDelete(true);
    }

    void run() override
    {
        QString objectId;
        QString error;
        const bool ok = m_spool && m_spool->uploadFile(m_localPath, m_targetSn, m_remotePath,
                                                       &objectId, &error);
        if (DistManager *manager = m_owner.data()) {
            QMetaObject::invokeMethod(
                manager,
                [manager, sn = m_targetSn, path = m_remotePath, ok, objectId, error]() {
                    manager->onSpoolUploadDone(sn, path, ok, objectId, error);
                },
                Qt::QueuedConnection);
        }
    }

private:
    QPointer<DistManager> m_owner;
    CloudSpool *m_spool = nullptr;
    QString m_localPath;
    QString m_remotePath;
    QString m_targetSn;
};

} // namespace

DistManager::DistManager(const Options &options, CloudLink *link, QObject *parent)
    : QObject(parent)
    , m_options(options)
    , m_link(link)
{
    m_pump = new QTimer(this);
    m_pump->setInterval(qMax(5, m_options.pumpIntervalMs));
    connect(m_pump, &QTimer::timeout, this, &DistManager::pump);

    m_phase = new QTimer(this);
    m_phase->setSingleShot(true);
    connect(m_phase, &QTimer::timeout, this, &DistManager::onPhaseTimeout);

    // 静默 NACK（15.15-2）：接收中位图有空洞且 5 s 无新分片时主动索要补发
    m_silence = new QTimer(this);
    m_silence->setInterval(5000);
    connect(m_silence, &QTimer::timeout, this, &DistManager::onSilenceTimeout);

    m_task.setWindowSize(m_options.windowSize);
    bindMqtt();
    if (m_link) {
        // MQTT 客户端可能因配置变更被重建，重连后重新绑定并订阅
        connect(m_link, &CloudLink::changed, this, &DistManager::bindMqtt);
    }
    tryResumeCheckpoint();
    refreshSnapshot();
}

DistManager::~DistManager()
{
    teardownSender(QStringLiteral("管理器销毁"));
    teardownReceiver();
}

void DistManager::bindMqtt()
{
    CloudMqttClient *client = m_link ? m_link->mqttClient() : nullptr;
    if (client != m_mqtt) {
        if (m_mqtt)
            m_mqtt->disconnect(this);
        m_mqtt = client;
        m_filterSubscribed = false;
        if (m_mqtt) {
            connect(m_mqtt, &CloudMqttClient::messageReceived, this, &DistManager::onMessage);
            // CONNACK 成功（含断线重连）后触发接收端位图重报（15.5 断线恢复）
            connect(m_mqtt, &CloudMqttClient::changed, this, &DistManager::onMqttReconnected);
        }
    }
    if (m_mqtt && !m_filterSubscribed) {
        m_filterSubscribed = m_mqtt->subscribeFilter(QLatin1String(kDistFilter));
        // 在线集合来源：节点状态心跳（大文件分流的目标解析用，15.15-4）
        m_mqtt->subscribeFilter(QLatin1String(kStatusFilter));
    }
    refreshSnapshot();
}

void DistManager::onMqttReconnected()
{
    if (!m_mqtt || !m_mqtt->connected())
        return; // changed 也在断链时发出，只有真正连上才处理

    // 断点续跑（15.15-3）：进程重启后首次连上时恢复落盘任务
    if (!m_receiver && m_resumed && !m_activeTaskId.isEmpty()) {
        const DistState state = m_task.state();
        Log::info(distScope(m_options.sn),
                  QStringLiteral("[DIST] 连接就绪，续跑落盘任务 %1（状态 %2）")
                      .arg(m_activeTaskId, distStateName(state)));
        switch (state) {
        case DistState::Announce:
        case DistState::WaitJoin:
            // 尚未发分片：重新等待加入（窗口内 ready==0 会触发 announce 重播）
            m_phase->start(m_options.joinWindowMs);
            break;
        case DistState::Streaming:
            m_pump->start(); // 发送计划已排空标记 → pump 自动转入 Settle 并发 finish
            break;
        default:
            republishFinish(m_activeTaskId); // Settle/Repair/Collect：finish 栅栏索要缺片
            m_phase->start(m_options.settleWindowMs);
            break;
        }
        refreshSnapshot();
        return;
    }

    // 接收检查点扫描（R1）：进程重启后磁盘上残留的未完成任务 → 请求发起端重播清单续收
    if (!m_receiver && !m_resumed && m_task.state() == DistState::Idle) {
        QDir metaDir(metaDirFor(m_options.storeRoot));
        const QFileInfoList metas =
            metaDir.entryInfoList(QStringList{QStringLiteral("*.json")}, QDir::Files);
        for (const QFileInfo &info : metas) {
            QFile metaFile(info.absoluteFilePath());
            if (!metaFile.open(QIODevice::ReadOnly))
                continue;
            const QJsonObject meta = QJsonDocument::fromJson(metaFile.readAll()).object();
            metaFile.close();
            const QString taskId = meta.value(QStringLiteral("taskId")).toString();
            const qint64 createdAt = static_cast<qint64>(
                meta.value(QStringLiteral("createdAt")).toDouble());
            const qint64 ttlSecs = 86400; // meta 未单存 TTL，按默认 24 h 判断
            if (taskId.isEmpty()
                || QDateTime::currentMSecsSinceEpoch()
                       > createdAt + ttlSecs * 1000) {
                // 过期残留：删除 meta 与对应 .part
                const QJsonArray files = meta.value(QStringLiteral("files")).toArray();
                for (const QJsonValue &value : files) {
                    const QString path = value.toObject().value(QStringLiteral("path")).toString();
                    if (!path.isEmpty())
                        QFile::remove(QDir(m_options.storeRoot).absoluteFilePath(path)
                                      + QStringLiteral(".part"));
                }
                QFile::remove(info.absoluteFilePath());
                Log::warn(distScope(m_options.sn),
                          QStringLiteral("[DIST] 清理过期的接收检查点：%1").arg(info.fileName()));
                continue;
            }
            QJsonObject replay;
            replay.insert(QStringLiteral("action"), QStringLiteral("replay"));
            replay.insert(QStringLiteral("source"), m_options.sn);
            publishJson(QStringLiteral("fsdist/v1/control/%1").arg(taskId), replay, 1, nullptr);
            Log::info(distScope(m_options.sn),
                      QStringLiteral("[DIST] 发现磁盘接收检查点 %1，请求发起端重播清单续收")
                          .arg(taskId));
        }
        if (metas.isEmpty())
            return;
        refreshSnapshot();
        return; // 重播 announce 到达后走 handleAnnounce 的恢复路径
    }

    if (!m_receiver || m_receiverTaskId.isEmpty())
        return; // 上下文丢失（错过 announce / 进程重启）：等待发起端 announce 重播

    // 任务过期：放弃接收并清理临时文件（15.4 清单 ttlSecs）
    const DistManifest &manifest = m_receiver->manifest();
    const qint64 expiresAt = manifest.createdAt + static_cast<qint64>(manifest.ttlSecs) * 1000;
    if (QDateTime::currentMSecsSinceEpoch() > expiresAt) {
        Log::warn(distScope(m_options.sn),
                  QStringLiteral("[DIST] 任务 %1 已过 TTL，重连后放弃接收").arg(m_receiverTaskId));
        teardownReceiver();
        refreshSnapshot();
        return;
    }

    // 重报 receiving + 缺片位图（QoS1）：发起端据此定点补发
    QJsonObject progress;
    progress.insert(QStringLiteral("sn"), m_options.sn);
    progress.insert(QStringLiteral("state"), QStringLiteral("receiving"));
    progress.insert(QStringLiteral("received"), m_receiver->received());
    progress.insert(QStringLiteral("total"), m_receiver->totalChunks());
    progress.insert(QStringLiteral("missing"), missingArrayOfReceiver());
    publishJson(QStringLiteral("fsdist/v1/progress/%1/%2").arg(m_receiverTaskId, m_options.sn),
                progress, 1, nullptr);
    ++m_reReports;
    Log::info(distScope(m_options.sn),
              QStringLiteral("[DIST] 重连完成，任务 %1 重报接收进度 %2/%3 并请求补发")
                  .arg(m_receiverTaskId)
                  .arg(m_receiver->received())
                  .arg(m_receiver->totalChunks()));
    refreshSnapshot();
}

QJsonArray DistManager::missingArrayOfReceiver() const
{
    QJsonArray missing;
    if (!m_receiver)
        return missing;
    for (const DistFile &file : m_receiver->manifest().files) {
        const QString ranges = m_receiver->rangesFor(file.fid);
        if (ranges.isEmpty())
            continue;
        QJsonObject item;
        item.insert(QStringLiteral("fid"), file.fid);
        item.insert(QStringLiteral("ranges"), ranges);
        missing.append(item);
    }
    return missing;
}

// ---------------------------------------------------------------- 断点续跑

QString DistManager::checkpointPath() const
{
    QDir storeDir(m_options.storeRoot);
    storeDir.mkpath(QStringLiteral(".fileserver"));
    return storeDir.absoluteFilePath(QStringLiteral(".fileserver/dist-task.json"));
}

void DistManager::saveCheckpoint()
{
    const DistState state = m_task.state();
    if (state == DistState::Idle || state == DistState::Prepare || distStateTerminal(state))
        return;
    QString error;
    if (!m_task.save(checkpointPath(), &error))
        Log::warn(distScope(m_options.sn),
                  QStringLiteral("[DIST] 检查点保存失败：%1").arg(error));
}

void DistManager::dropCheckpoint()
{
    QFile::remove(checkpointPath());
}

void DistManager::tryResumeCheckpoint()
{
    const QString path = checkpointPath();
    if (!QFileInfo::exists(path))
        return;
    QString error;
    DistTask probe;
    if (!probe.load(path, &error)) {
        Log::warn(distScope(m_options.sn),
                  QStringLiteral("[DIST] 检查点损坏，忽略并清理：%1").arg(error));
        dropCheckpoint();
        return;
    }
    const DistState state = probe.state();
    if (state == DistState::Idle || state == DistState::Prepare || distStateTerminal(state)) {
        dropCheckpoint(); // 终态残留文件，直接清理
        return;
    }
    const DistManifest &manifest = probe.manifest();
    const qint64 expiresAt = manifest.createdAt + static_cast<qint64>(manifest.ttlSecs) * 1000;
    if (QDateTime::currentMSecsSinceEpoch() > expiresAt) {
        Log::warn(distScope(m_options.sn),
                  QStringLiteral("[DIST] 检查点任务 %1 已过 TTL，放弃恢复").arg(manifest.taskId));
        dropCheckpoint();
        return;
    }

    m_task = DistTask();
    m_task.setWindowSize(m_options.windowSize);
    if (!m_task.load(path, &error)) {
        Log::warn(distScope(m_options.sn),
                  QStringLiteral("[DIST] 检查点读取失败：%1").arg(error));
        dropCheckpoint();
        return;
    }
    // 重建源文件句柄；任一源文件不可读则放弃恢复
    for (const DistFile &file : m_task.manifest().files) {
        auto *source = new QFile(QDir(m_options.storeRoot).absoluteFilePath(file.path));
        if (!source->open(QIODevice::ReadOnly)) {
            delete source;
            for (QFile *opened : m_sources)
                opened->deleteLater();
            m_sources.clear();
            Log::warn(distScope(m_options.sn),
                      QStringLiteral("[DIST] 恢复失败：源文件不可读（%1）").arg(file.path));
            m_task = DistTask();
            dropCheckpoint();
            return;
        }
        m_sources.insert(file.fid, source);
    }

    m_activeTaskId = m_task.manifest().taskId;
    m_announceRetries = 0;
    m_resumed = true;
    ++m_resumedTotal;
    m_planCursor = 0;
    buildSendPlan();
    m_planCursor = m_sendPlan.size(); // 不重发 plan：缺片由接收端位图经 finish 栅栏索要
    Log::info(distScope(m_options.sn),
              QStringLiteral("[DIST] 检查点恢复：任务 %1（状态 %2，已发 %3/%4 片）")
                  .arg(m_activeTaskId)
                  .arg(distStateName(state))
                  .arg(m_task.sentChunks())
                  .arg(m_task.totalChunks()));
}

// ---------------------------------------------------------------- 发起端

bool DistManager::start(const QStringList &relativePaths, const QStringList &targets,
                        QString *taskId, QString *error)
{
    if (m_spoolActive) {
        setError(error, QStringLiteral("已有暂存分流任务进行中，等待其完成后再发起新任务"));
        return false;
    }
    if (m_task.state() != DistState::Idle && !distStateTerminal(m_task.state())) {
        setError(error, QStringLiteral("已有分发任务进行中（%1）").arg(m_task.manifest().taskId));
        return false;
    }
    if (!m_mqtt || !m_mqtt->connected()) {
        setError(error, QStringLiteral("MQTT 通道未连接，无法发起分发"));
        return false;
    }

    // 大文件分流（15.15-4）：任一文件超过 MQTT 单文件上限 → 整个任务改走云端暂存
    qint64 maxFileSize = 0;
    for (const QString &rel : relativePaths) {
        const QFileInfo info(QDir(m_options.storeRoot).absoluteFilePath(rel));
        if (info.isFile())
            maxFileSize = qMax(maxFileSize, info.size());
    }
    if (maxFileSize > m_options.mqttMaxFileBytes)
        return startSpoolRoute(relativePaths, targets, taskId, error);

    // 重置任务状态并重新绑定
    m_task = DistTask();
    m_task.setWindowSize(m_options.windowSize);
    m_acks.clear();
    m_joinedSns.clear();
    m_skippedSns.clear();
    m_activeTaskId.clear();
    m_announceRetries = 0;
    for (QFile *source : m_sources)
        source->deleteLater();
    m_sources.clear();
    m_sendPlan.clear();
    m_planCursor = 0;

    const QString id = genTaskId(m_options.sn);
    QString prepareError;
    if (!m_task.prepare(id, m_options.sn, relativePaths, m_options.storeRoot, m_options.chunkSize,
                        m_options.maxPayloadBytes, &prepareError)) {
        setError(error, prepareError);
        return false;
    }
    // 目标列表：显式 SN 或 "*" 广播（写进清单，接收端据此自筛）
    const QStringList routeTargets =
        targets.isEmpty() ? QStringList{QStringLiteral("*")} : targets;
    m_task.setTargets(routeTargets);

    // 打开源文件（读取分片用）
    for (const DistFile &file : m_task.manifest().files) {
        auto *source = new QFile(QDir(m_options.storeRoot).absoluteFilePath(file.path));
        if (!source->open(QIODevice::ReadOnly)) {
            setError(error, QStringLiteral("源文件无法读取：%1").arg(file.path));
            delete source;
            for (QFile *opened : m_sources)
                opened->deleteLater();
            m_sources.clear();
            return false;
        }
        m_sources.insert(file.fid, source);
    }

    // 发布清单（QoS1，见 15.10）
    QJsonObject announce = m_task.manifest().toJson();
    QString publishError;
    if (!publishJson(QStringLiteral("fsdist/v1/announce/%1").arg(id), announce, 1, &publishError)) {
        setError(error, publishError);
        for (QFile *opened : m_sources)
            opened->deleteLater();
        m_sources.clear();
        return false;
    }

    QString transitionError;
    if (!m_task.transition(DistState::Announce, &transitionError)) {
        setError(error, transitionError);
        return false;
    }
    m_activeTaskId = id;
    m_planCursor = 0;
    buildSendPlan();
    if (taskId)
        *taskId = id;

    // join 窗口：等待各接收节点上报 ready（15.6.1）
    m_phase->start(m_options.joinWindowMs);
    saveCheckpoint();
    Log::info(distScope(m_options.sn),
              QStringLiteral("[DIST] 任务 %1 已发布清单：%2 个文件 / %3 片，等待加入（%4 ms）")
                  .arg(id)
                  .arg(m_task.manifest().files.size())
                  .arg(m_task.totalChunks())
                  .arg(m_options.joinWindowMs));
    refreshSnapshot();
    emit changed();
    return true;
}

bool DistManager::cancel(const QString &taskId, QString *error)
{
    // 暂存分流任务：线程池中的上传不可中断，执行"逻辑取消"（R3）
    // ——运行中的上传自然结束但结果被忽略，未完成条目标记 canceled
    if (m_spoolActive) {
        if (!taskId.isEmpty() && taskId != m_spoolTaskId) {
            setError(error, QStringLiteral("任务 ID 不匹配"));
            return false;
        }
        m_spoolCanceled = true;
        m_spoolActive = false;
        for (auto it = m_spoolStates.begin(); it != m_spoolStates.end(); ++it) {
            if (it.value().state != QLatin1String("done"))
                it.value().state = QStringLiteral("canceled");
        }
        Log::info(distScope(m_options.sn),
                  QStringLiteral("[DIST] 暂存分流任务 %1 已逻辑取消（运行中的上传将自然结束并被忽略）")
                      .arg(m_spoolTaskId));
        refreshSnapshot();
        emit changed();
        return true;
    }
    if (!taskId.isEmpty() && taskId != m_activeTaskId) {
        setError(error, QStringLiteral("任务号不匹配"));
        return false;
    }
    if (m_task.state() == DistState::Idle || distStateTerminal(m_task.state())) {
        setError(error, QStringLiteral("当前没有进行中的分发任务"));
        return false;
    }
    // 通知接收端取消（尽力而为），随后清理本地状态
    if (m_mqtt && m_mqtt->connected() && !m_activeTaskId.isEmpty()) {
        QJsonObject control;
        control.insert(QStringLiteral("action"), QStringLiteral("cancel"));
        control.insert(QStringLiteral("source"), m_options.sn);
        publishJson(QStringLiteral("fsdist/v1/control/%1").arg(m_activeTaskId), control, 1,
                    nullptr);
    }
    QString transitionError;
    if (!m_task.transition(DistState::Canceled, &transitionError))
        setError(error, transitionError);
    teardownSender(QStringLiteral("任务取消"));
    Log::info(distScope(m_options.sn),
              QStringLiteral("[DIST] 任务已取消：%1").arg(m_task.manifest().taskId));
    refreshSnapshot();
    emit changed();
    return true;
}

void DistManager::buildSendPlan()
{
    m_sendPlan.clear();
    for (const DistFile &file : m_task.manifest().files) {
        for (quint32 index = 0; index < static_cast<quint32>(file.chunks); ++index)
            m_sendPlan.append(qMakePair(file.fid, index));
    }
}

void DistManager::pump()
{
    if (m_task.state() != DistState::Streaming && m_task.state() != DistState::Repair)
        return;
    // 每个 tick 释放一个窗口名额：与客户端限流队列的出队节奏一致（15.9 发送窗口）
    m_task.onChunkDrained();

    bool published = false;
    while (m_task.windowHasRoom() && m_planCursor < m_sendPlan.size()) {
        const auto pair = m_sendPlan.at(m_planCursor);
        const int fid = pair.first;
        const quint32 index = pair.second;
        QFile *source = m_sources.value(fid);
        const DistFile *file = nullptr;
        for (const DistFile &entry : m_task.manifest().files) {
            if (entry.fid == fid) {
                file = &entry;
                break;
            }
        }
        if (!source || !file) {
            ++m_planCursor;
            continue;
        }
        QByteArray data;
        QString error;
        if (!DistChunk::readChunk(*source, file->size, m_options.chunkSize, index, &data, &error)) {
            Log::warn(distScope(m_options.sn),
                      QStringLiteral("[DIST] 分片读取失败：fid=%1 index=%2（%3）")
                          .arg(fid)
                          .arg(index)
                          .arg(error));
            break;
        }
        DistChunk::Header header;
        header.fid = static_cast<quint16>(fid);
        header.index = index;
        header.offset = static_cast<quint64>(index) * static_cast<quint64>(m_options.chunkSize);
        const QByteArray packet = DistChunk::encode(header, data);
        const QString topic = QStringLiteral("fsdist/v1/chunk/%1/%2/%3")
                                  .arg(m_activeTaskId)
                                  .arg(fid)
                                  .arg(index);
        QString publishError;
        if (!m_mqtt->publish(topic, packet, false, 0, &publishError)) {
            // 队列满打点；断链静默等待重连（重连后由位图重报/NACK 补齐缺口）
            if (publishError.contains(QStringLiteral("队列已满")))
                Log::warn(distScope(m_options.sn),
                          QStringLiteral("[DIST] 分片发送队列已满：index=%1")
                              .arg(index));
            break;
        }
        ++m_recentSent; // 窗口自适应样本（R2）
        m_task.onChunkSent(fid, index);
        ++m_planCursor;
        published = true;
    }

    // 全部排空 → SETTLE：发 finish 栅栏（QoS1），等 nack/ack
    if (m_planCursor >= m_sendPlan.size() && m_task.state() == DistState::Streaming) {
        QString transitionError;
        if (m_task.transition(DistState::Settle, &transitionError))
            beginSettle();
    }
    // 窗口自适应评估（R2）：每 64 个样本按 NACK 率调整一次
    if (m_recentSent + m_recentNacked >= 64) {
        const int before = m_task.windowSize();
        m_task.adjustWindow(m_recentSent, m_recentNacked);
        m_recentSent = 0;
        m_recentNacked = 0;
        const int after = m_task.windowSize();
        if (after != before)
            Log::info(distScope(m_options.sn),
                      QStringLiteral("[DIST] 发送窗口自适应：%1 → %2").arg(before).arg(after));
    }
    if (published)
        refreshSnapshot();
}

void DistManager::beginSettle()
{
    QJsonObject control;
    control.insert(QStringLiteral("action"), QStringLiteral("finish"));
    control.insert(QStringLiteral("source"), m_options.sn);
    publishJson(QStringLiteral("fsdist/v1/control/%1").arg(m_activeTaskId), control, 1, nullptr);
    m_phase->start(m_options.settleWindowMs);
    saveCheckpoint();
    Log::info(distScope(m_options.sn),
              QStringLiteral("[DIST] 任务 %1 分片发送完成（%2 片），进入 SETTLE 等待 %3 ms")
                  .arg(m_activeTaskId)
                  .arg(m_task.sentChunks())
                  .arg(m_options.settleWindowMs));
    refreshSnapshot();
}

void DistManager::onPhaseTimeout()
{
    const DistState state = m_task.state();
    if (state == DistState::Announce) {
        // join 窗口结束且无任何节点加入：重播 announce（15.5，最多 3 次）
        if (m_task.readyNodes() == 0 && m_task.skippedNodes() == 0
            && m_announceRetries < 3) {
            ++m_announceRetries;
            republishAnnounce(m_activeTaskId);
            m_phase->start(m_options.joinWindowMs);
            refreshSnapshot();
            return;
        }
        if (m_task.readyNodes() == 0 && m_task.skippedNodes() == 0) {
            Log::warn(distScope(m_options.sn),
                      QStringLiteral("[DIST] 任务 %1 重播 %2 次后仍无节点加入，标记失败")
                          .arg(m_activeTaskId)
                          .arg(m_announceRetries));
            QString transitionError;
            if (m_task.transition(DistState::Failed, &transitionError))
                teardownSender(transitionError);
            refreshSnapshot();
            return;
        }
        // join 窗口结束：进入 WaitJoin → Streaming，发 start 指令
        QString transitionError;
        if (m_task.transition(DistState::WaitJoin, &transitionError)
            && m_task.transition(DistState::Streaming, &transitionError)) {
            QJsonObject control;
            control.insert(QStringLiteral("action"), QStringLiteral("start"));
            control.insert(QStringLiteral("source"), m_options.sn);
            control.insert(QStringLiteral("targets"),
                           QJsonArray::fromStringList(m_task.manifest().targets));
            publishJson(QStringLiteral("fsdist/v1/control/%1").arg(m_activeTaskId), control, 1,
                        nullptr);
            m_pump->start();
            saveCheckpoint();
            Log::info(distScope(m_options.sn),
                      QStringLiteral("[DIST] 任务 %1 加入窗口结束（ready=%2 skipped=%3），开始发送")
                          .arg(m_activeTaskId)
                          .arg(m_task.readyNodes())
                          .arg(m_task.skippedNodes()));
        } else {
            teardownSender(transitionError);
        }
    } else if (state == DistState::Settle) {
        beginCollect();
    } else if (state == DistState::Collect) {
        finalizeSender();
    }
    refreshSnapshot();
}

void DistManager::beginCollect()
{
    QString transitionError;
    if (m_task.transition(DistState::Collect, &transitionError)) {
        // ack 已全部到位时立即收尾，避免白等 collect 窗口
        if (m_task.readyNodes() > 0 && m_acks.size() >= m_task.readyNodes())
            finalizeSender();
        else {
            m_phase->start(m_options.collectWindowMs);
            saveCheckpoint();
        }
        Log::info(distScope(m_options.sn),
                  QStringLiteral("[DIST] 任务 %1 进入 COLLECT：已收到 %2/%3 个确认")
                      .arg(m_activeTaskId)
                      .arg(m_acks.size())
                      .arg(m_task.readyNodes()));
    } else {
        teardownSender(transitionError);
    }
    refreshSnapshot();
}

void DistManager::finalizeSender()
{
    const int ready = m_task.readyNodes();
    int success = 0;
    int failed = 0;
    QStringList successSns;
    QJsonArray failedList;
    for (auto it = m_acks.constBegin(); it != m_acks.constEnd(); ++it) {
        if (it.value() == QLatin1String("success")) {
            ++success;
            successSns.append(it.key());
        } else {
            ++failed;
            failedList.append(QJsonObject{
                {QStringLiteral("sn"), it.key()},
                {QStringLiteral("reason"), it.value()},
            });
        }
    }
    QString transitionError;
    const bool allOk = ready > 0 && success == ready && failed == 0;
    if (m_task.transition(allOk ? DistState::Done : DistState::Partial, &transitionError)) {
        Log::info(distScope(m_options.sn),
                  QStringLiteral("[DIST] 任务 %1 收尾：%2（成功 %3 / 失败 %4 / 应答节点 %5）")
                      .arg(m_activeTaskId)
                      .arg(allOk ? QStringLiteral("全部成功") : QStringLiteral("部分完成"))
                      .arg(success)
                      .arg(failed)
                      .arg(ready));
        // 全局汇总报文（15.4 summary，QoS1）：供审计与离线观测（R4）
        QJsonArray skippedList;
        for (const QString &sn : m_skippedSns)
            skippedList.append(sn);
        qint64 totalBytes = 0;
        for (const DistFile &file : m_task.manifest().files)
            totalBytes += file.size;
        QJsonObject summary;
        summary.insert(QStringLiteral("taskId"), m_activeTaskId);
        summary.insert(QStringLiteral("source"), m_options.sn);
        summary.insert(QStringLiteral("totalNodes"), ready);
        summary.insert(QStringLiteral("success"), QJsonArray::fromStringList(successSns));
        summary.insert(QStringLiteral("failed"), failedList);
        summary.insert(QStringLiteral("skipped"), skippedList);
        summary.insert(QStringLiteral("bytes"), double(totalBytes));
        summary.insert(QStringLiteral("elapsedMs"),
                       double(QDateTime::currentMSecsSinceEpoch()
                              - m_task.manifest().createdAt));
        publishJson(QStringLiteral("fsdist/v1/summary/%1").arg(m_activeTaskId), summary, 1,
                    nullptr);
    }
    m_pump->stop();
    // 源文件句柄保留：终态后仍需响应迟到的 receiving 补发请求（下次 start() 时统一清理）
    m_sendPlan.clear();
    m_resumed = false;
    dropCheckpoint();
    refreshSnapshot();
    emit changed();
}

void DistManager::teardownSender(const QString &reason)
{
    m_pump->stop();
    m_phase->stop();
    for (QFile *source : m_sources)
        source->deleteLater();
    m_sources.clear();
    m_sendPlan.clear();
    m_planCursor = 0;
    m_announceRetries = 0;
    m_resumed = false;
    dropCheckpoint();
    if (!reason.isEmpty() && m_activeTaskId.isEmpty())
        Log::debug(distScope(m_options.sn), QStringLiteral("[DIST] 发起端清理：%1").arg(reason));
    refreshSnapshot();
}

void DistManager::handleProgress(const QString &taskId, const QString &sn,
                                 const QJsonObject &payload)
{
    if (taskId != m_activeTaskId)
        return;
    if (sn == m_options.sn)
        return; // 忽略自己消息的回显（发起端同样订阅了 fsdist/#）
    const QString state = payload.value(QStringLiteral("state")).toString();
    if (state == QLatin1String("ready") || state == QLatin1String("skipped")) {
        if (m_joinedSns.contains(sn))
            return; // 重播/重发导致的重复加入应答，不重复计数
        m_joinedSns.insert(sn);
        if (state == QLatin1String("skipped"))
            m_skippedSns.insert(sn);
        const int ready = m_task.readyNodes() + (state == QLatin1String("ready") ? 1 : 0);
        const int skipped = m_task.skippedNodes() + (state == QLatin1String("skipped") ? 1 : 0);
        m_task.onJoin(ready + skipped, ready, skipped);
        Log::info(distScope(m_options.sn),
                  QStringLiteral("[DIST] 节点 %1 加入任务 %2（%3）").arg(sn, taskId, state));
        refreshSnapshot();
    } else if (state == QLatin1String("receiving")) {
        // 断线重连的接收端重报位图：按缺片区间定点补发（15.5 断线恢复）。
        // 发送流仍在推进（Streaming）时不重发 finish；已过发送阶段则补一个新栅栏。
        const QJsonArray missing = payload.value(QStringLiteral("missing")).toArray();
        const int resent = resendMissingRanges(taskId, missing, true);
        const DistState current = m_task.state();
        if (resent > 0
            && (current == DistState::Settle || current == DistState::Repair
                || current == DistState::Collect)) {
            republishFinish(taskId);
            if (current == DistState::Settle || current == DistState::Repair)
                m_phase->start(m_options.settleWindowMs);
        }
        Log::info(distScope(m_options.sn),
                  QStringLiteral("[DIST] 节点 %1 断线恢复（received %2/%3），补发 %4 片")
                      .arg(sn)
                      .arg(payload.value(QStringLiteral("received")).toInt())
                      .arg(payload.value(QStringLiteral("total")).toInt())
                      .arg(resent));
    }
}

void DistManager::handleNack(const QString &taskId, const QJsonObject &payload)
{
    if (taskId != m_activeTaskId)
        return;
    const DistState state = m_task.state();
    if (state != DistState::Settle && state != DistState::Repair)
        return;

    // 解析缺失区间并定点重传（15.5 重传请求）
    const QJsonArray entries = payload.value(QStringLiteral("missing")).toArray();
    const int missing = resendMissingRanges(taskId, entries, false);

    m_task.onNack(missing);
    m_task.bumpRetryRound();
    if (!m_task.canRetry()) {
        Log::warn(distScope(m_options.sn),
                  QStringLiteral("[DIST] 任务 %1 重传轮次用尽（%2 轮），转入收尾")
                      .arg(taskId)
                      .arg(m_task.retryRounds()));
        beginCollect();
        return;
    }
    if (state == DistState::Settle) {
        QString transitionError;
        if (m_task.transition(DistState::Repair, &transitionError))
            m_task.transition(DistState::Settle, &transitionError);
    } else if (state == DistState::Repair) {
        QString transitionError;
        m_task.transition(DistState::Settle, &transitionError);
    }
    if (missing > 0)
        republishFinish(taskId); // 新 finish 栅栏：接收端补收完成后重新校验提交
    m_phase->start(m_options.settleWindowMs); // 再等一轮 nack/ack
    Log::info(distScope(m_options.sn),
              QStringLiteral("[DIST] 任务 %1 重传 %2 片（第 %3 轮，退避 %4 ms）")
                  .arg(taskId)
                  .arg(missing)
                  .arg(m_task.retryRounds())
                  .arg(m_task.retryDelayMs()));
    refreshSnapshot();
}

/** 按 missing 区间定点补发分片（NACK 与 receiving 重报共用），返回实际补发片数 */
int DistManager::resendMissingRanges(const QString &taskId, const QJsonArray &entries,
                                     bool fromRecovery)
{
    int resent = 0;
    for (const QJsonValue &value : entries) {
        const QJsonObject item = value.toObject();
        const int fid = item.value(QStringLiteral("fid")).toInt(-1);
        QFile *source = m_sources.value(fid);
        const DistFile *file = nullptr;
        for (const DistFile &entry : m_task.manifest().files) {
            if (entry.fid == fid) {
                file = &entry;
                break;
            }
        }
        if (!source || !file)
            continue;
        const QString ranges = item.value(QStringLiteral("ranges")).toString();
        for (const QString &part : ranges.split(QLatin1Char(','))) {
            int begin = 0;
            int end = 0;
            const int dash = part.indexOf(QLatin1Char('-'));
            if (dash > 0) {
                begin = part.left(dash).toInt();
                end = part.mid(dash + 1).toInt();
            } else {
                begin = end = part.toInt();
            }
            for (int index = begin; index <= end; ++index) {
                if (index < 0 || index >= file->chunks)
                    continue;
                QByteArray data;
                QString chunkError;
                if (!DistChunk::readChunk(*source, file->size, m_options.chunkSize,
                                          static_cast<quint32>(index), &data, &chunkError))
                    continue;
                DistChunk::Header header;
                header.fid = static_cast<quint16>(fid);
                header.index = static_cast<quint32>(index);
                header.offset = static_cast<quint64>(index)
                                * static_cast<quint64>(m_options.chunkSize);
                const QByteArray packet = DistChunk::encode(header, data);
                const QString topic = QStringLiteral("fsdist/v1/chunk/%1/%2/%3")
                                          .arg(taskId)
                                          .arg(fid)
                                          .arg(index);
                if (m_mqtt->publish(topic, packet, false, 0, nullptr))
                    ++resent;
            }
        }
    }
    if (resent > 0) {
        if (fromRecovery)
            m_recoveryResends += resent;
        else
            m_nackResends += resent;
        // 窗口自适应样本：补发量同时计入发送与 NACK 侧（R2）
        m_recentSent += resent;
        m_recentNacked += resent;
        refreshSnapshot();
    }
    return resent;
}

/** 重发 finish 栅栏（QoS1）：接收端补收完成后据此重新校验提交 */
void DistManager::republishFinish(const QString &taskId)
{
    QJsonObject control;
    control.insert(QStringLiteral("action"), QStringLiteral("finish"));
    control.insert(QStringLiteral("source"), m_options.sn);
    publishJson(QStringLiteral("fsdist/v1/control/%1").arg(taskId), control, 1, nullptr);
}

/** 重播 announce 清单（QoS1）：响应 replay 请求或 join 窗口超时（15.5） */
void DistManager::republishAnnounce(const QString &taskId)
{
    if (taskId != m_task.manifest().taskId)
        return;
    ++m_announceReplays;
    publishJson(QStringLiteral("fsdist/v1/announce/%1").arg(taskId), m_task.manifest().toJson(), 1,
                nullptr);
    Log::info(distScope(m_options.sn),
              QStringLiteral("[DIST] 任务 %1 重播清单（第 %2 次重播）")
                  .arg(taskId)
                  .arg(m_announceRetries));
}

void DistManager::handleAck(const QString &taskId, const QString &sn, const QJsonObject &payload)
{
    if (taskId != m_activeTaskId)
        return;
    const QString status = payload.value(QStringLiteral("status")).toString();
    m_acks.insert(sn, status.isEmpty() ? QStringLiteral("failed") : status);
    if (payload.value(QStringLiteral("reason")).toString().isEmpty()) {
        Log::info(distScope(m_options.sn),
                  QStringLiteral("[DIST] 节点 %1 确认任务 %2：%3").arg(sn, taskId, status));
    } else {
        Log::warn(distScope(m_options.sn),
                  QStringLiteral("[DIST] 节点 %1 确认任务 %2：%3（%4）")
                      .arg(sn, taskId, status,
                           payload.value(QStringLiteral("reason")).toString()));
    }
    // 全部 ready 节点都有终态确认时提前收尾
    if (m_task.readyNodes() > 0 && m_acks.size() >= m_task.readyNodes()) {
        if (m_task.state() == DistState::Collect)
            finalizeSender();
        else if (m_task.state() == DistState::Settle)
            beginCollect(); // ack 齐了无需等 settle 窗口
    }
    refreshSnapshot();
}

// ---------------------------------------------------------------- 接收端

void DistManager::handleAnnounce(const QString &taskId, const QJsonObject &payload)
{
    // 自己发布的 announce 回环：忽略
    if (taskId == m_activeTaskId)
        return;

    DistManifest manifest;
    QString error;
    if (!DistManifest::fromJson(payload, &manifest, &error)) {
        Log::warn(distScope(m_options.sn),
                  QStringLiteral("[DIST] 清单非法（任务 %1）：%2").arg(taskId, error));
        return;
    }
    const QStringList targets = manifest.targets;
    if (!targets.contains(QStringLiteral("*")) && !targets.contains(m_options.sn))
        return; // 非目标节点：静默忽略

    // 已有同任务接收器：发起端重启后的断点续跑会重播 announce，幂等重发加入应答
    if (m_receiver && m_receiverTaskId == taskId) {
        QJsonObject progress;
        progress.insert(QStringLiteral("sn"), m_options.sn);
        progress.insert(QStringLiteral("state"), QStringLiteral("ready"));
        progress.insert(QStringLiteral("received"), m_receiver->received());
        progress.insert(QStringLiteral("total"), m_receiver->totalChunks());
        publishJson(QStringLiteral("fsdist/v1/progress/%1/%2").arg(taskId, m_options.sn), progress,
                    0, nullptr);
        return;
    }

    // 已提交过的文件（同路径 + 同大小 + 同哈希）视为 skipped
    bool allPresent = !manifest.files.isEmpty();
    for (const DistFile &file : manifest.files) {
        const QString finalPath =
            QDir(m_options.storeRoot).absoluteFilePath(QDir::cleanPath(file.path));
        QFileInfo info(finalPath);
        if (!info.exists() || info.size() != file.size) {
            allPresent = false;
            break;
        }
        QFile existing(finalPath);
        if (!existing.open(QIODevice::ReadOnly)) {
            allPresent = false;
            break;
        }
        const QString actual = DistChunk::sha256Hex(existing, file.size, &error);
        existing.close();
        if (actual.isEmpty() || actual.compare(file.sha256, Qt::CaseInsensitive) != 0) {
            allPresent = false;
            break;
        }
    }

    QJsonObject progress;
    progress.insert(QStringLiteral("sn"), m_options.sn);
    progress.insert(QStringLiteral("state"), allPresent ? QStringLiteral("skipped")
                                                        : QStringLiteral("ready"));
    if (allPresent) {
        publishJson(QStringLiteral("fsdist/v1/progress/%1/%2").arg(taskId, m_options.sn), progress,
                    0, nullptr);
        Log::info(distScope(m_options.sn),
                  QStringLiteral("[DIST] 任务 %1 内容已存在，跳过接收").arg(taskId));
        return;
    }

    // 预检失败（路径越界 / 无法创建 .part）也要回报，避免发起端空等
    auto *receiver = new DistReceiver(DistReceiver::Options{m_options.storeRoot, true});
    if (!receiver->begin(manifest, &error)) {
        delete receiver;
        progress.insert(QStringLiteral("state"), QStringLiteral("failed"));
        progress.insert(QStringLiteral("reason"), error);
        publishJson(QStringLiteral("fsdist/v1/progress/%1/%2").arg(taskId, m_options.sn), progress,
                    0, nullptr);
        Log::warn(distScope(m_options.sn),
                  QStringLiteral("[DIST] 任务 %1 预检失败：%2").arg(taskId, error));
        return;
    }

    teardownReceiver(); // 一个节点同时只接收一个分发任务
    m_receiver = receiver;
    m_receiverTaskId = taskId;
    m_lastChunkMs = QDateTime::currentMSecsSinceEpoch();
    m_silence->start(); // 静默 NACK 巡检（15.15-2）
    if (receiver->resumed()) {
        // 磁盘检查点恢复（R1）：位图不全 → 直接报 receiving 请发起端补发
        ++m_recvResumed;
        progress.insert(QStringLiteral("state"), QStringLiteral("receiving"));
        progress.insert(QStringLiteral("received"), receiver->received());
        progress.insert(QStringLiteral("total"), receiver->totalChunks());
        progress.insert(QStringLiteral("missing"), missingArrayOfReceiver());
        publishJson(QStringLiteral("fsdist/v1/progress/%1/%2").arg(taskId, m_options.sn), progress,
                    1, nullptr);
        Log::info(distScope(m_options.sn),
                  QStringLiteral("[DIST] 任务 %1 从磁盘检查点恢复接收（已收 %2/%3 片），请求补发")
                      .arg(taskId)
                      .arg(receiver->received())
                      .arg(receiver->totalChunks()));
    } else {
        publishJson(QStringLiteral("fsdist/v1/progress/%1/%2").arg(taskId, m_options.sn), progress,
                    0, nullptr);
        Log::info(distScope(m_options.sn),
                  QStringLiteral("[DIST] 接受任务 %1：%2 个文件 / %3 片")
                      .arg(taskId)
                      .arg(manifest.files.size())
                      .arg(receiver->totalChunks()));
    }
    refreshSnapshot();
}

void DistManager::handleReceiverChunk(const QByteArray &payload)
{
    if (!m_receiver) {
        ++m_ignoredChunks;
        return;
    }
    m_lastChunkMs = QDateTime::currentMSecsSinceEpoch(); // 任何分片到达都重置静默计时
    QString error;
    if (!m_receiver->onChunk(payload, &error)) {
        // CRC/offset/长度问题：丢弃该片，等 finish 栅栏 NACK 补收（15.5）
        Log::debug(distScope(m_options.sn),
                   QStringLiteral("[DIST] 分片被拒：%1").arg(error));
        return;
    }
    // 位图检查点：每 32 片落盘一次（R1），崩溃后可续收
    if (m_receiver->received() % 32 == 0)
        m_receiver->saveBitmap(nullptr);
}

void DistManager::finishReceiver()
{
    if (!m_receiver || m_receiverTaskId.isEmpty())
        return;
    const QString topic =
        QStringLiteral("fsdist/v1/ack/%1/%2").arg(m_receiverTaskId, m_options.sn);
    if (m_receiver->hasHole()) {
        // finish 栅栏到位仍有空洞：携带缺片区间请求重传（QoS1）
        QJsonObject nack;
        nack.insert(QStringLiteral("sn"), m_options.sn);
        nack.insert(QStringLiteral("round"), 1);
        QJsonArray missing;
        for (const DistFile &file : m_receiver->manifest().files) {
            const QString ranges = m_receiver->rangesFor(file.fid);
            if (ranges.isEmpty())
                continue;
            QJsonObject item;
            item.insert(QStringLiteral("fid"), file.fid);
            item.insert(QStringLiteral("ranges"), ranges);
            missing.append(item);
        }
        nack.insert(QStringLiteral("missing"), missing);
        publishJson(QStringLiteral("fsdist/v1/nack/%1/%2").arg(m_receiverTaskId, m_options.sn),
                    nack, 1, nullptr);
        Log::info(distScope(m_options.sn),
                  QStringLiteral("[DIST] 任务 %1 请求重传缺失分片").arg(m_receiverTaskId));
        refreshSnapshot();
        return;
    }

    QJsonObject ack;
    ack.insert(QStringLiteral("sn"), m_options.sn);
    QString error;
    if (m_receiver->finish(&error)) {
        ack.insert(QStringLiteral("status"), QStringLiteral("success"));
        if (!m_receiver->manifest().files.isEmpty())
            ack.insert(QStringLiteral("sha256"),
                       m_receiver->manifest().files.first().sha256);
        Log::info(distScope(m_options.sn),
                  QStringLiteral("[DIST] 任务 %1 接收完成并提交 %2 个文件")
                      .arg(m_receiverTaskId)
                      .arg(m_receiver->committedPaths().size()));
    } else {
        ack.insert(QStringLiteral("status"), QStringLiteral("failed"));
        ack.insert(QStringLiteral("reason"), error);
        Log::warn(distScope(m_options.sn),
                  QStringLiteral("[DIST] 任务 %1 校验失败：%2").arg(m_receiverTaskId, error));
    }
    publishJson(topic, ack, 1, nullptr);
    teardownReceiver();
    refreshSnapshot();
}

void DistManager::teardownReceiver()
{
    m_silence->stop();
    if (m_receiver) {
        m_receiver->cancel(); // 清理 .part 与位图，不产生半文件
        delete m_receiver;
        m_receiver = nullptr;
    }
    m_receiverTaskId.clear();
}

void DistManager::onSilenceTimeout()
{
    if (!m_receiver || m_receiverTaskId.isEmpty())
        return;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (m_lastChunkMs > 0 && now - m_lastChunkMs < 4900)
        return; // 分片仍在到达，不构成静默
    bool hasHole = false;
    for (const DistFile &file : m_receiver->manifest().files) {
        if (!m_receiver->rangesFor(file.fid).isEmpty()) {
            hasHole = true;
            break;
        }
    }
    if (!hasHole)
        return; // 位图已满，等 finish 栅栏触发校验提交
    if (m_silentNacks >= 12) {
        Log::warn(distScope(m_options.sn),
                  QStringLiteral("[DIST] 任务 %1 静默 NACK 达到上限，停止补发请求")
                      .arg(m_receiverTaskId));
        m_silence->stop();
        return;
    }
    QJsonObject nack;
    nack.insert(QStringLiteral("sn"), m_options.sn);
    nack.insert(QStringLiteral("round"), 0);
    nack.insert(QStringLiteral("missing"), missingArrayOfReceiver());
    m_receiver->saveBitmap(nullptr); // 发出补发请求前落盘位图（R1）
    publishJson(QStringLiteral("fsdist/v1/nack/%1/%2").arg(m_receiverTaskId, m_options.sn), nack,
                1, nullptr);
    ++m_silentNacks;
    Log::info(distScope(m_options.sn),
              QStringLiteral("[DIST] 任务 %1 静默 5 s 无新分片，主动请求补发（第 %2 次）")
                  .arg(m_receiverTaskId)
                  .arg(m_silentNacks));
    refreshSnapshot();
}

// ---------------------------------------------------------------- 大文件分流

QStringList DistManager::resolveSpoolTargets(const QStringList &targets) const
{
    QStringList result;
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (targets.contains(QStringLiteral("*")) || targets.isEmpty()) {
        // "*"：最近 90 s 有状态心跳的节点（不含自己）
        for (auto it = m_onlineSns.constBegin(); it != m_onlineSns.constEnd(); ++it) {
            if (it.key() == m_options.sn)
                continue;
            if (now - it.value() <= kSpoolOnlineWindowMs)
                result.append(it.key());
        }
    } else {
        for (const QString &sn : targets) {
            if (sn != m_options.sn && !result.contains(sn))
                result.append(sn);
        }
    }
    return result;
}

bool DistManager::startSpoolRoute(const QStringList &relativePaths, const QStringList &targets,
                                  QString *taskId, QString *error)
{
    CloudSpool *spool = m_link ? m_link->spool() : nullptr;
    if (!spool || !spool->valid()) {
        setError(error, QStringLiteral("大文件分流需要云端暂存服务（--cloud-spool-url 未配置）"));
        return false;
    }

    // 收集源文件（路径沙箱 + 存在性校验）
    QList<DistFile> files;
    for (int fid = 0; fid < relativePaths.size(); ++fid) {
        const QString rel = relativePaths.at(fid);
        QString pathError;
        if (!distRelativePathSafe(rel, &pathError)) {
            setError(error, pathError);
            return false;
        }
        const QFileInfo info(QDir(m_options.storeRoot).absoluteFilePath(rel));
        if (!info.isFile()) {
            setError(error, QStringLiteral("源文件不存在：%1").arg(rel));
            return false;
        }
        DistFile file;
        file.fid = fid;
        file.path = rel;
        file.size = info.size();
        files.append(file);
    }

    const QStringList resolved = resolveSpoolTargets(targets);
    if (resolved.isEmpty()) {
        setError(error,
                 QStringLiteral("没有可用的目标节点：暂存分流目标来自状态心跳（等待 %1 s 窗口）")
                     .arg(kSpoolOnlineWindowMs / 1000));
        return false;
    }

    m_spoolTaskId = genTaskId(m_options.sn);
    m_spoolFiles = files;
    m_spoolTargets = resolved;
    m_spoolStates.clear();
    m_spoolActive = true;
    m_spoolCanceled = false;
    for (const QString &sn : resolved)
        for (const DistFile &file : files)
            submitSpoolUpload(sn, file.path);
    if (taskId)
        *taskId = m_spoolTaskId;
    Log::info(distScope(m_options.sn),
              QStringLiteral("[DIST] 任务 %1 超过 MQTT 单文件上限，改走云端暂存：%2 个文件 × %3 个目标")
                  .arg(m_spoolTaskId)
                  .arg(files.size())
                  .arg(resolved.size()));
    refreshSnapshot();
    emit changed();
    return true;
}

void DistManager::submitSpoolUpload(const QString &sn, const QString &path)
{
    CloudSpool *spool = m_link ? m_link->spool() : nullptr;
    if (!spool || !spool->valid())
        return;
    const QString key = spoolKey(sn, path);
    if (!m_spoolStates.contains(key))
        m_spoolStates.insert(key, SpoolItemState{});
    m_spoolStates[key].state = QStringLiteral("running");
    auto *upload = new DistSpoolUploadTask(QPointer<DistManager>(this), spool,
                                           QDir(m_options.storeRoot).absoluteFilePath(path),
                                           path, sn);
    QThreadPool::globalInstance()->start(upload);
    refreshSnapshot();
}

void DistManager::retrySpoolUpload(const QString &sn, const QString &path)
{
    const QString key = spoolKey(sn, path);
    if (m_spoolCanceled || !m_spoolStates.contains(key))
        return;
    SpoolItemState &item = m_spoolStates[key];
    if (item.state != QLatin1String("retrying"))
        return;
    Log::info(distScope(m_options.sn),
              QStringLiteral("[DIST] 暂存上传重推：目标 %1 / %2（第 %3 次尝试）")
                  .arg(sn, path)
                  .arg(item.attempts + 1));
    submitSpoolUpload(sn, path);
}

void DistManager::onSpoolUploadDone(const QString &sn, const QString &path, bool ok,
                                    const QString &objectId, const QString &error)
{
    const QString key = spoolKey(sn, path);
    if (!m_spoolStates.contains(key))
        return;
    if (m_spoolCanceled) {
        // 任务已逻辑取消：忽略迟到的上传结果
        Log::debug(distScope(m_options.sn),
                   QStringLiteral("[DIST] 任务已取消，忽略目标 %1 / %2 的上传结果").arg(sn, path));
        return;
    }
    SpoolItemState item = m_spoolStates.value(key);
    if (!ok && item.attempts < 2) {
        // 失败自动重推（R3）：至多 2 次重试，30 s 后执行
        item.attempts += 1;
        item.state = QStringLiteral("retrying");
        item.error = error;
        m_spoolStates.insert(key, item);
        Log::warn(distScope(m_options.sn),
                  QStringLiteral("[DIST] 暂存上传失败，%1 s 后自动重推：目标 %2 / %3（%4）")
                      .arg(30)
                      .arg(sn, path, error));
        const QPointer<DistManager> owner(this);
        const QString targetSn = sn;
        const QString relPath = path;
        QTimer::singleShot(30000, this, [owner, targetSn, relPath]() {
            if (owner)
                owner->retrySpoolUpload(targetSn, relPath);
        });
        refreshSnapshot();
        return;
    }
    item.state = ok ? QStringLiteral("done") : QStringLiteral("failed");
    item.objectId = objectId;
    item.error = error;
    m_spoolStates.insert(key, item);
    if (ok) {
        Log::info(distScope(m_options.sn),
                  QStringLiteral("[DIST] 暂存上传完成：目标 %1 / %2（objectId %3）")
                      .arg(sn, path, objectId));
    } else {
        Log::warn(distScope(m_options.sn),
                  QStringLiteral("[DIST] 暂存上传失败（已重推 %1 次）：目标 %2 / %3（%4）")
                      .arg(item.attempts)
                      .arg(sn, path, error));
    }

    // 全部条目终态 → 任务收尾（保留状态展示直到下一个任务覆盖）
    bool allDone = true;
    int done = 0;
    int failed = 0;
    for (auto it = m_spoolStates.constBegin(); it != m_spoolStates.constEnd(); ++it) {
        if (it.value().state == QLatin1String("done"))
            ++done;
        else if (it.value().state == QLatin1String("failed"))
            ++failed;
        else
            allDone = false;
    }
    if (allDone) {
        m_spoolActive = false;
        Log::info(distScope(m_options.sn),
                  QStringLiteral("[DIST] 暂存分流任务 %1 收尾：成功 %2 / 失败 %3（目标节点上线后经暂存巡检自动拉取）")
                      .arg(m_spoolTaskId)
                      .arg(done)
                      .arg(failed));
    }
    refreshSnapshot();
    emit changed();
}

// ---------------------------------------------------------------- 消息路由

void DistManager::onMessage(const QString &topic, const QByteArray &payload)
{
    const QStringList levels = topicLevels(topic);
    // 节点状态心跳：维护在线集合（fsrelay/nodes/{sn}/status）
    if (levels.size() == 4 && levels.at(0) == QLatin1String("fsrelay")
        && levels.at(1) == QLatin1String("nodes") && levels.at(3) == QLatin1String("status")) {
        m_onlineSns.insert(levels.at(2), QDateTime::currentMSecsSinceEpoch());
        refreshSnapshot(); // 在线集合变化即时可见（分流目标解析依赖）
        return;
    }
    // fsdist/v1/{kind}/{taskId}[/{sn}[/...]]
    if (levels.size() < 4 || levels.at(0) != QLatin1String("fsdist")
        || levels.at(1) != QLatin1String("v1"))
        return;
    const QString kind = levels.at(2);
    const QString taskId = levels.at(3);
    const QString sn = levels.size() >= 5 ? levels.at(4) : QString();

    QJsonObject object;
    const QByteArray trimmed = payload;
    QJsonParseError parseError{};
    const QJsonDocument document = QJsonDocument::fromJson(trimmed, &parseError);
    if (kind != QLatin1String("chunk")) {
        if (!document.isObject())
            return;
        object = document.object();
    }

    if (kind == QLatin1String("announce")) {
        handleAnnounce(taskId, object);
    } else if (kind == QLatin1String("control")) {
        const QString action = object.value(QStringLiteral("action")).toString();
        const QString source = object.value(QStringLiteral("source")).toString();
        if (action == QLatin1String("finish")) {
            finishReceiver();
        } else if (action == QLatin1String("cancel")) {
            if (m_receiver && m_receiverTaskId == taskId) {
                teardownReceiver();
                Log::info(distScope(m_options.sn),
                          QStringLiteral("[DIST] 任务 %1 已被发起端取消，清理接收状态").arg(taskId));
                refreshSnapshot();
            }
        } else if (action == QLatin1String("replay") && source != m_options.sn) {
            // 接收端请求重播清单：清单仍在内存且任务未终态时重播 announce（15.5）
            if (taskId == m_task.manifest().taskId && !distStateTerminal(m_task.state()))
                republishAnnounce(taskId);
        }
        // start / replay：接收端无需动作（分片直接落盘）
    } else if (kind == QLatin1String("chunk")) {
        handleReceiverChunk(payload);
    } else if (kind == QLatin1String("progress")) {
        handleProgress(taskId, sn, object);
    } else if (kind == QLatin1String("nack")) {
        handleNack(taskId, object);
    } else if (kind == QLatin1String("ack")) {
        handleAck(taskId, sn, object);
    } else if (kind == QLatin1String("summary")) {
        // 全局汇总（R4）：发起端发布，供审计/观测；接收端仅记录
        if (object.value(QStringLiteral("source")).toString() != m_options.sn)
            Log::info(distScope(m_options.sn),
                      QStringLiteral("[DIST] 任务 %1 全局汇总：totalNodes=%2 bytes=%3 elapsedMs=%4")
                          .arg(taskId)
                          .arg(object.value(QStringLiteral("totalNodes")).toInt())
                          .arg(object.value(QStringLiteral("bytes")).toDouble(), 0, 'f', 0)
                          .arg(object.value(QStringLiteral("elapsedMs")).toDouble(), 0, 'f', 0));
    }
}

// ---------------------------------------------------------------- 发布与状态

bool DistManager::publishJson(const QString &topic, const QJsonObject &payload, int qos,
                              QString *error)
{
    if (!m_mqtt) {
        setError(error, QStringLiteral("MQTT 客户端未绑定"));
        return false;
    }
    const QByteArray data = QJsonDocument(payload).toJson(QJsonDocument::Compact);
    QString publishError;
    if (!m_mqtt->publish(topic, data, false, qos, &publishError)) {
        setError(error, publishError);
        Log::warn(distScope(m_options.sn),
                  QStringLiteral("[DIST] 发布失败（主题 %1）：%2").arg(topic, publishError));
        return false;
    }
    return true;
}

QJsonObject DistManager::statusJson() const
{
    QMutexLocker locker(&m_mutex);
    return m_statusCache;
}

void DistManager::refreshSnapshot()
{
    QJsonObject sender;
    sender.insert(QStringLiteral("taskId"), m_activeTaskId);
    sender.insert(QStringLiteral("state"), distStateName(m_task.state()));
    sender.insert(QStringLiteral("files"), m_task.manifest().files.size());
    sender.insert(QStringLiteral("total"), m_task.totalChunks());
    sender.insert(QStringLiteral("sent"), m_task.sentChunks());
    sender.insert(QStringLiteral("ready"), m_task.readyNodes());
    sender.insert(QStringLiteral("skipped"), m_task.skippedNodes());
    sender.insert(QStringLiteral("nacked"), m_task.nackedChunks());
    sender.insert(QStringLiteral("retryRounds"), m_task.retryRounds());
    sender.insert(QStringLiteral("window"), m_task.windowSize());
    sender.insert(QStringLiteral("inflight"), m_task.inflight());
    sender.insert(QStringLiteral("announceReplays"), m_announceReplays);
    sender.insert(QStringLiteral("recoveryResends"), m_recoveryResends);
    sender.insert(QStringLiteral("nackResends"), m_nackResends);
    sender.insert(QStringLiteral("resumed"), m_resumed);
    sender.insert(QStringLiteral("resumedTotal"), m_resumedTotal);
    QJsonArray ackArray;
    for (auto it = m_acks.constBegin(); it != m_acks.constEnd(); ++it) {
        QJsonObject item;
        item.insert(QStringLiteral("sn"), it.key());
        item.insert(QStringLiteral("status"), it.value());
        ackArray.append(item);
    }
    sender.insert(QStringLiteral("acks"), ackArray);

    QJsonObject receiver;
    receiver.insert(QStringLiteral("active"), m_receiver != nullptr);
    receiver.insert(QStringLiteral("taskId"), m_receiverTaskId);
    receiver.insert(QStringLiteral("reReports"), m_reReports); // 跨任务累计：断线重报次数
    receiver.insert(QStringLiteral("silentNacks"), m_silentNacks);
    receiver.insert(QStringLiteral("resumedTotal"), m_recvResumed); // 检查点恢复次数（R1）
    if (m_receiver) {
        receiver.insert(QStringLiteral("received"), m_receiver->received());
        receiver.insert(QStringLiteral("total"), m_receiver->totalChunks());
        receiver.insert(QStringLiteral("duplicates"), m_receiver->duplicateDropped());
        receiver.insert(QStringLiteral("corrupt"), m_receiver->corruptDropped());
        receiver.insert(QStringLiteral("committed"),
                        QJsonArray::fromStringList(m_receiver->committedPaths()));
    } else {
        receiver.insert(QStringLiteral("received"), 0);
        receiver.insert(QStringLiteral("total"), 0);
    }

    QJsonObject spool;
    spool.insert(QStringLiteral("active"), m_spoolActive);
    spool.insert(QStringLiteral("taskId"), m_spoolTaskId);
    spool.insert(QStringLiteral("canceled"), m_spoolCanceled);
    spool.insert(QStringLiteral("onlineNodes"), resolveSpoolTargets({QStringLiteral("*")}).size());
    int spoolDone = 0;
    int spoolFailed = 0;
    QJsonArray spoolItems;
    for (auto it = m_spoolStates.constBegin(); it != m_spoolStates.constEnd(); ++it) {
        const int sep = it.key().indexOf(QLatin1Char('\n'));
        QJsonObject item;
        item.insert(QStringLiteral("sn"), it.key().left(sep));
        item.insert(QStringLiteral("path"), it.key().mid(sep + 1));
        item.insert(QStringLiteral("state"), it.value().state);
        item.insert(QStringLiteral("attempts"), it.value().attempts);
        if (!it.value().objectId.isEmpty())
            item.insert(QStringLiteral("objectId"), it.value().objectId);
        if (!it.value().error.isEmpty())
            item.insert(QStringLiteral("error"), it.value().error);
        spoolItems.append(item);
        if (it.value().state == QLatin1String("done"))
            ++spoolDone;
        else if (it.value().state == QLatin1String("failed"))
            ++spoolFailed;
    }
    spool.insert(QStringLiteral("items"), spoolItems);
    spool.insert(QStringLiteral("done"), spoolDone);
    spool.insert(QStringLiteral("failed"), spoolFailed);
    spool.insert(QStringLiteral("total"), m_spoolStates.size());

    QJsonObject object;
    object.insert(QStringLiteral("activeRoute"), m_spoolActive
                       ? QStringLiteral("spool")
                       : (m_task.state() != DistState::Idle && !distStateTerminal(m_task.state())
                              ? QStringLiteral("mqtt")
                              : QStringLiteral("none")));
    object.insert(QStringLiteral("sender"), sender);
    object.insert(QStringLiteral("receiver"), receiver);
    object.insert(QStringLiteral("spool"), spool);
    object.insert(QStringLiteral("ignoredChunks"), m_ignoredChunks);

    QMutexLocker locker(&m_mutex);
    m_statusCache = object;
}

// ---------------------------------------------------------------- 线程安全入口

bool DistManager::startThreadSafe(const QStringList &relativePaths, const QStringList &targets,
                                  QString *taskId, QString *error)
{
    QString id;
    QString startError;
    bool ok = false;
    QMetaObject::invokeMethod(
        this,
        [&]() { ok = start(relativePaths, targets, &id, &startError); },
        Qt::BlockingQueuedConnection);
    if (taskId)
        *taskId = id;
    if (error)
        *error = startError;
    return ok;
}

bool DistManager::cancelThreadSafe(const QString &taskId, QString *error)
{
    QString cancelError;
    bool ok = false;
    QMetaObject::invokeMethod(
        this,
        [&]() { ok = cancel(taskId, &cancelError); },
        Qt::BlockingQueuedConnection);
    if (error)
        *error = cancelError;
    return ok;
}
