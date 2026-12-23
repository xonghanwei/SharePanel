#include "disttask.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>

#include "distchunk.h"

namespace {

void setError(QString *error, const QString &text)
{
    if (error)
        *error = text;
}

} // namespace

QString distStateName(DistState state)
{
    switch (state) {
    case DistState::Idle:
        return QStringLiteral("idle");
    case DistState::Prepare:
        return QStringLiteral("prepare");
    case DistState::Announce:
        return QStringLiteral("announce");
    case DistState::WaitJoin:
        return QStringLiteral("waitJoin");
    case DistState::Streaming:
        return QStringLiteral("streaming");
    case DistState::Settle:
        return QStringLiteral("settle");
    case DistState::Repair:
        return QStringLiteral("repair");
    case DistState::Collect:
        return QStringLiteral("collect");
    case DistState::Done:
        return QStringLiteral("done");
    case DistState::Partial:
        return QStringLiteral("partial");
    case DistState::Failed:
        return QStringLiteral("failed");
    case DistState::Canceled:
        return QStringLiteral("canceled");
    }
    return QStringLiteral("unknown");
}

bool distStateFromName(const QString &name, DistState *state)
{
    static const QList<DistState> states = {
        DistState::Idle,      DistState::Prepare, DistState::Announce, DistState::WaitJoin,
        DistState::Streaming, DistState::Settle,  DistState::Repair,   DistState::Collect,
        DistState::Done,      DistState::Partial, DistState::Failed,   DistState::Canceled};
    for (DistState item : states) {
        if (distStateName(item) == name) {
            if (state)
                *state = item;
            return true;
        }
    }
    return false;
}

bool distTransitionAllowed(DistState from, DistState to)
{
    switch (from) {
    case DistState::Idle:
        return to == DistState::Prepare;
    case DistState::Prepare:
        return to == DistState::Announce || to == DistState::Failed || to == DistState::Canceled;
    case DistState::Announce:
        return to == DistState::WaitJoin || to == DistState::Failed || to == DistState::Canceled;
    case DistState::WaitJoin:
        return to == DistState::Streaming || to == DistState::Partial || to == DistState::Failed
               || to == DistState::Canceled;
    case DistState::Streaming:
        return to == DistState::Settle || to == DistState::Failed || to == DistState::Canceled;
    case DistState::Settle:
        return to == DistState::Repair || to == DistState::Collect || to == DistState::Canceled;
    case DistState::Repair:
        return to == DistState::Settle || to == DistState::Collect || to == DistState::Failed
               || to == DistState::Canceled;
    case DistState::Collect:
        return to == DistState::Done || to == DistState::Partial || to == DistState::Failed
               || to == DistState::Canceled;
    case DistState::Done:
    case DistState::Partial:
    case DistState::Failed:
    case DistState::Canceled:
        return false;
    }
    return false;
}

bool distStateTerminal(DistState state)
{
    return state == DistState::Done || state == DistState::Partial || state == DistState::Failed
           || state == DistState::Canceled;
}

bool distRelativePathSafe(const QString &path, QString *error)
{
    if (path.trimmed().isEmpty()) {
        setError(error, QStringLiteral("路径为空"));
        return false;
    }
    if (QDir::isAbsolutePath(path)) {
        setError(error, QStringLiteral("不允许绝对路径：%1").arg(path));
        return false;
    }
#ifdef Q_OS_WIN
    // 拒绝盘符相对路径（C:foo）与备用数据流语法，避免绕过根目录
    if (path.contains(QLatin1Char(':'))) {
        setError(error, QStringLiteral("路径包含非法字符：%1").arg(path));
        return false;
    }
#endif
    const QString cleaned = QDir::cleanPath(path);
    if (cleaned.isEmpty() || cleaned == QLatin1String(".") || cleaned == QLatin1String("..")
        || cleaned.startsWith(QStringLiteral("../"))) {
        setError(error, QStringLiteral("路径越界：%1").arg(path));
        return false;
    }
    return true;
}

// ---------------------------------------------------------------- DistManifest

QJsonObject DistManifest::toJson() const
{
    QJsonArray fileArray;
    for (const DistFile &file : files) {
        QJsonObject item;
        item.insert(QStringLiteral("fid"), file.fid);
        item.insert(QStringLiteral("path"), file.path);
        item.insert(QStringLiteral("size"), static_cast<double>(file.size));
        item.insert(QStringLiteral("sha256"), file.sha256);
        item.insert(QStringLiteral("chunks"), file.chunks);
        fileArray.append(item);
    }
    QJsonObject object;
    object.insert(QStringLiteral("taskId"), taskId);
    object.insert(QStringLiteral("version"), version);
    object.insert(QStringLiteral("source"), source);
    object.insert(QStringLiteral("createdAt"), static_cast<double>(createdAt));
    object.insert(QStringLiteral("chunkSize"), chunkSize);
    object.insert(QStringLiteral("ttlSecs"), ttlSecs);
    object.insert(QStringLiteral("files"), fileArray);
    object.insert(QStringLiteral("targets"), QJsonArray::fromStringList(targets));
    return object;
}

bool DistManifest::fromJson(const QJsonObject &object, DistManifest *manifest, QString *error)
{
    if (!manifest) {
        setError(error, QStringLiteral("清单输出为空"));
        return false;
    }
    DistManifest parsed;
    parsed.taskId = object.value(QStringLiteral("taskId")).toString();
    parsed.version = object.value(QStringLiteral("version")).toInt(1);
    parsed.source = object.value(QStringLiteral("source")).toString();
    parsed.createdAt =
        static_cast<qint64>(object.value(QStringLiteral("createdAt")).toDouble());
    parsed.chunkSize = object.value(QStringLiteral("chunkSize")).toInt();
    parsed.ttlSecs = object.value(QStringLiteral("ttlSecs")).toInt(86400);
    const QJsonArray fileArray = object.value(QStringLiteral("files")).toArray();
    for (const QJsonValue &value : fileArray) {
        const QJsonObject item = value.toObject();
        DistFile file;
        file.fid = item.value(QStringLiteral("fid")).toInt(-1);
        file.path = item.value(QStringLiteral("path")).toString();
        file.size = static_cast<qint64>(item.value(QStringLiteral("size")).toDouble(-1));
        file.sha256 = item.value(QStringLiteral("sha256")).toString();
        file.chunks = item.value(QStringLiteral("chunks")).toInt(-1);
        parsed.files.append(file);
    }
    parsed.targets = object.value(QStringLiteral("targets"))
                         .toVariant()
                         .toStringList();
    if (!parsed.validate(error))
        return false;
    *manifest = parsed;
    return true;
}

bool DistManifest::validate(QString *error) const
{
    if (taskId.trimmed().isEmpty()) {
        setError(error, QStringLiteral("清单缺少 taskId"));
        return false;
    }
    if (chunkSize <= 0) {
        setError(error, QStringLiteral("清单分片大小非法：%1").arg(chunkSize));
        return false;
    }
    if (files.isEmpty()) {
        setError(error, QStringLiteral("清单文件列表为空"));
        return false;
    }
    for (const DistFile &file : files) {
        if (file.fid < 0) {
            setError(error, QStringLiteral("清单 fid 非法：%1").arg(file.fid));
            return false;
        }
        if (!distRelativePathSafe(file.path, error))
            return false;
        if (file.size < 0) {
            setError(error, QStringLiteral("清单文件大小非法：%1").arg(file.path));
            return false;
        }
        if (file.sha256.size() != 64) {
            setError(error, QStringLiteral("清单 SHA-256 非法：%1").arg(file.path));
            return false;
        }
        const int expected = DistChunk::chunkCount(file.size, chunkSize);
        if (file.chunks != expected) {
            setError(error, QStringLiteral("清单分片数与分片大小不匹配：%1（%2 != %3）")
                                .arg(file.path)
                                .arg(file.chunks)
                                .arg(expected));
            return false;
        }
    }
    return true;
}

// ---------------------------------------------------------------- DistTask

bool DistTask::prepare(const QString &taskId, const QString &source,
                       const QStringList &relativePaths, const QString &storeRoot, int chunkSize,
                       int maxPayloadBytes, QString *error)
{
    if (m_state != DistState::Idle) {
        setError(error, QStringLiteral("任务已初始化，不能重复 prepare"));
        return false;
    }
    if (taskId.trimmed().isEmpty()) {
        setError(error, QStringLiteral("taskId 不能为空"));
        return false;
    }
    if (source.trimmed().isEmpty()) {
        setError(error, QStringLiteral("source 不能为空"));
        return false;
    }
    if (relativePaths.isEmpty()) {
        setError(error, QStringLiteral("源文件列表为空"));
        return false;
    }
    if (chunkSize <= 0)
        chunkSize = DistChunk::kDefaultChunkBytes;
    if (chunkSize < DistChunk::kMinChunkBytes) {
        setError(error, QStringLiteral("分片大小过小：%1（下限 %2）")
                            .arg(chunkSize)
                            .arg(DistChunk::kMinChunkBytes));
        return false;
    }
    if (maxPayloadBytes > 0) {
        // 按 32 位 taskId 的最长主题前缀估算开销
        const int needed = chunkSize + DistChunk::kHeaderBytes + 60 + 7;
        if (needed > maxPayloadBytes) {
            setError(error, QStringLiteral("分片大小超过单包上限：%1 字节 > %2 字节")
                                .arg(needed)
                                .arg(maxPayloadBytes));
            return false;
        }
    }

    DistManifest manifest;
    manifest.taskId = taskId;
    manifest.source = source;
    manifest.createdAt = QDateTime::currentMSecsSinceEpoch();
    manifest.chunkSize = chunkSize;
    manifest.ttlSecs = 86400;
    manifest.targets = QStringList{QStringLiteral("*")};

    for (int index = 0; index < relativePaths.size(); ++index) {
        const QString &relative = relativePaths.at(index);
        QString pathError;
        if (!distRelativePathSafe(relative, &pathError)) {
            setError(error, pathError);
            return false;
        }
        const QString cleaned = QDir::cleanPath(relative);
        QFile file(QDir(storeRoot).absoluteFilePath(cleaned));
        if (!file.exists()) {
            setError(error, QStringLiteral("源文件不存在：%1").arg(cleaned));
            return false;
        }
        if (!file.open(QIODevice::ReadOnly)) {
            setError(error, QStringLiteral("源文件无法读取：%1").arg(cleaned));
            return false;
        }
        DistFile entry;
        entry.fid = index;
        entry.path = cleaned;
        entry.size = file.size();
        QString hashError;
        entry.sha256 = DistChunk::sha256Hex(file, entry.size, &hashError);
        file.close();
        if (entry.sha256.isEmpty()) {
            setError(error, hashError.isEmpty()
                                ? QStringLiteral("计算哈希失败：%1").arg(cleaned)
                                : hashError);
            return false;
        }
        entry.chunks = DistChunk::chunkCount(entry.size, chunkSize);
        manifest.files.append(entry);
    }

    if (!manifest.validate(error))
        return false;

    m_manifest = manifest;
    QString transitionError;
    if (!transition(DistState::Prepare, &transitionError)) {
        setError(error, transitionError);
        return false;
    }
    return true;
}

bool DistTask::transition(DistState next, QString *error)
{
    if (!distTransitionAllowed(m_state, next)) {
        setError(error, QStringLiteral("非法状态流转：%1 → %2")
                            .arg(distStateName(m_state), distStateName(next)));
        return false;
    }
    m_state = next;
    return true;
}

void DistTask::onJoin(int expected, int ready, int skipped)
{
    m_expected = qMax(0, expected);
    m_ready = qBound(0, ready, m_expected);
    m_skipped = qMax(0, skipped);
}

void DistTask::onChunkSent(int fid, quint32 index)
{
    const qint64 key = (static_cast<qint64>(fid) << 32) | static_cast<qint64>(index);
    if (m_sentKeys.contains(key))
        return; // 重复包/重传不重复计量，也不占窗口
    m_sentKeys.insert(key);
    ++m_sentChunks;
    ++m_inflight;
}

void DistTask::setWindowSize(int chunks)
{
    m_windowSize = qBound(1, chunks, 4096);
    // 记录本任务窗口上限（自适应只在该上限内调整，R2）
    if (m_windowSize > m_maxWindow)
        m_maxWindow = m_windowSize;
    if (m_inflight > m_windowSize)
        m_inflight = m_windowSize;
}

void DistTask::adjustWindow(int sent, int nacked)
{
    const int total = sent + nacked;
    if (total < 8)
        return; // 样本不足，不做判断
    const double rate = static_cast<double>(nacked) / static_cast<double>(total);
    if (rate > 0.05 && m_windowSize > kMinAutoWindow) {
        // 高丢包：收窄一半（下限 8），减少无效流量与重传代价
        setWindowSize(qMax(kMinAutoWindow, m_windowSize / 2));
    } else if (nacked == 0 && m_windowSize < m_maxWindow) {
        // 链路健康：翻倍恢复至上限
        setWindowSize(qMin(m_maxWindow, m_windowSize * 2));
    }
}

void DistTask::onChunkDrained()
{
    if (m_inflight > 0)
        --m_inflight;
}

int DistTask::retryDelayMs() const
{
    const int delay = 2000 << qMin(m_retryRounds, 2); // 2 s → 4 s → 8 s
    return qMin(delay, 8000);
}

void DistTask::onNack(int missingChunks)
{
    m_nackedChunks += qMax(0, missingChunks);
}

int DistTask::totalChunks() const
{
    int total = 0;
    for (const DistFile &file : m_manifest.files)
        total += file.chunks;
    return total;
}

QJsonObject DistTask::toJson() const
{
    QJsonObject object = m_manifest.toJson();
    object.insert(QStringLiteral("state"), distStateName(m_state));
    object.insert(QStringLiteral("expected"), m_expected);
    object.insert(QStringLiteral("ready"), m_ready);
    object.insert(QStringLiteral("skipped"), m_skipped);
    object.insert(QStringLiteral("sent"), m_sentChunks);
    object.insert(QStringLiteral("nacked"), m_nackedChunks);
    object.insert(QStringLiteral("retryRounds"), m_retryRounds);
    return object;
}

bool DistTask::fromJson(const QJsonObject &object, QString *error)
{
    DistManifest manifest;
    if (!DistManifest::fromJson(object, &manifest, error))
        return false;
    DistState state = DistState::Idle;
    if (!distStateFromName(object.value(QStringLiteral("state")).toString(), &state)) {
        setError(error, QStringLiteral("任务状态非法：%1")
                            .arg(object.value(QStringLiteral("state")).toString()));
        return false;
    }
    m_manifest = manifest;
    m_state = state;
    m_expected = object.value(QStringLiteral("expected")).toInt();
    m_ready = object.value(QStringLiteral("ready")).toInt();
    m_skipped = object.value(QStringLiteral("skipped")).toInt();
    m_sentChunks = object.value(QStringLiteral("sent")).toInt();
    m_nackedChunks = object.value(QStringLiteral("nacked")).toInt();
    m_retryRounds = object.value(QStringLiteral("retryRounds")).toInt();
    m_sentKeys.clear();
    m_inflight = 0; // 恢复后窗口从空开始，由上层重新排空
    return true;
}

bool DistTask::save(const QString &path, QString *error) const
{
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        setError(error, QStringLiteral("任务状态无法写入：%1").arg(path));
        return false;
    }
    const QByteArray data = QJsonDocument(toJson()).toJson(QJsonDocument::Compact);
    const bool ok = file.write(data) == data.size();
    file.close();
    if (!ok)
        setError(error, QStringLiteral("任务状态写入不完整：%1").arg(path));
    return ok;
}

bool DistTask::load(const QString &path, QString *error)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        setError(error, QStringLiteral("任务状态无法读取：%1").arg(path));
        return false;
    }
    const QByteArray data = file.readAll();
    file.close();
    QJsonParseError parseError{};
    const QJsonDocument document = QJsonDocument::fromJson(data, &parseError);
    if (!document.isObject()) {
        setError(error, QStringLiteral("任务状态不是合法 JSON：%1").arg(parseError.errorString()));
        return false;
    }
    return fromJson(document.object(), error);
}
