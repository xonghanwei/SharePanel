#include "spoolstore.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QUuid>

#include "log.h"
#include "protocol.h"

namespace {

constexpr qint64 kMinBlockSize = 64 * 1024;
constexpr qint64 kMaxBlockSize = 16 * 1024 * 1024;
constexpr qint64 kDefaultBlockSize = 4 * 1024 * 1024;

qint64 nowMs()
{
    return QDateTime::currentMSecsSinceEpoch();
}

bool looksLikeSha256(const QString &text)
{
    if (text.size() != 64)
        return false;
    for (const QChar ch : text) {
        if (!((ch >= QLatin1Char('0') && ch <= QLatin1Char('9'))
              || (ch >= QLatin1Char('a') && ch <= QLatin1Char('f'))
              || (ch >= QLatin1Char('A') && ch <= QLatin1Char('F'))))
            return false;
    }
    return true;
}

} // namespace

SpoolStore::SpoolStore(const CloudConfig &config, MetaDb *db)
    : m_config(config)
    , m_db(db)
{
}

bool SpoolStore::open(QString *error)
{
    m_dir = m_config.spoolDir();
    QDir dir(m_dir);
    if (!dir.exists() && !dir.mkpath(QStringLiteral("."))) {
        if (error)
            *error = QStringLiteral("无法创建暂存目录：%1").arg(m_dir);
        return false;
    }
    return true;
}

QString SpoolStore::objectFilePath(const QString &objectId) const
{
    return QDir(m_dir).filePath(objectId + QStringLiteral(".part"));
}

bool SpoolStore::checkQuota(const SpoolObject &object, QString *error) const
{
    if (m_config.maxSpoolBytes > 0 && totalBytes() + object.size > m_config.maxSpoolBytes) {
        if (error)
            *error = QStringLiteral("云端暂存总配额不足（上限 %1 字节）").arg(m_config.maxSpoolBytes);
        return false;
    }
    if (m_config.maxSpoolBytesPerNode > 0
        && bytesFor(object.targetSn) + object.size > m_config.maxSpoolBytesPerNode) {
        if (error)
            *error = QStringLiteral("目标节点 %1 的暂存配额不足（上限 %2 字节）")
                         .arg(object.targetSn)
                         .arg(m_config.maxSpoolBytesPerNode);
        return false;
    }
    return true;
}

SpoolObject SpoolStore::beginUpload(const QString &fromSn, const QString &targetSn,
                                    const QString &path, qint64 size, const QString &sha256,
                                    qint64 blockSize, bool *resumable, QString *error)
{
    SpoolObject result;
    if (resumable)
        *resumable = false;

    if (targetSn.isEmpty() || path.isEmpty() || size < 0) {
        if (error)
            *error = QStringLiteral("上传参数非法");
        return result;
    }
    if (!sha256.isEmpty() && !looksLikeSha256(sha256)) {
        if (error)
            *error = QStringLiteral("sha256 形态非法");
        return result;
    }
    if (blockSize <= 0)
        blockSize = kDefaultBlockSize;
    if (blockSize < kMinBlockSize || blockSize > kMaxBlockSize) {
        if (error)
            *error = QStringLiteral("blockSize 需在 %1~%2 之间")
                         .arg(kMinBlockSize)
                         .arg(kMaxBlockSize);
        return result;
    }

    // 1) 同内容、未提交的对象直接续传
    const QVector<SpoolObject> existing = m_db->objectsFor(targetSn);
    for (const SpoolObject &item : existing) {
        if (item.committed || item.fromSn != fromSn || item.path != path)
            continue;
        if (item.size != size || item.sha256.compare(sha256, Qt::CaseInsensitive) != 0)
            continue;
        if (resumable)
            *resumable = true;
        return item;
    }

    // 2) 同路径但内容已变：清理旧的未提交对象，避免云端堆积与目标端错配
    for (const SpoolObject &item : existing) {
        if (item.committed || item.fromSn != fromSn || item.path != path)
            continue;
        QFile::remove(objectFilePath(item.objectId));
        m_db->removeObject(item.objectId, nullptr);
    }

    SpoolObject object;
    object.objectId = QStringLiteral("spo_")
                      + QUuid::createUuid()
                            .toString(QUuid::WithoutBraces)
                            .remove(QLatin1Char('-'));
    object.targetSn = targetSn;
    object.fromSn = fromSn;
    object.path = path;
    object.size = size;
    object.sha256 = sha256.toLower();
    object.blockSize = blockSize;
    object.blocks = QString(static_cast<int>((size + blockSize - 1) / blockSize),
                            QLatin1Char('0'));
    object.createdAt = nowMs();
    object.expiresAt = m_config.spoolTtlMs > 0 ? object.createdAt + m_config.spoolTtlMs : 0;
    object.committed = false;

    if (!checkQuota(object, error))
        return SpoolObject();

    QFile file(objectFilePath(object.objectId));
    if (!file.open(QIODevice::WriteOnly)) {
        if (error)
            *error = QStringLiteral("无法创建暂存文件：%1").arg(file.errorString());
        return SpoolObject();
    }
    file.resize(size);
    file.close();

    if (!m_db->upsertObject(object, error))
        return SpoolObject();

    Log::info(QStringLiteral("C"),
              QStringLiteral("[CLOUD_SPOOL_NEW] %1 → %2，%3 字节（%4 块）")
                  .arg(fromSn, targetSn, QString::number(size))
                  .arg(object.blockCount()));
    return object;
}

bool SpoolStore::writeBlock(const QString &objectId, int block, qint64 offset,
                            const QByteArray &data, const QString &crcHex, QString *error)
{
    SpoolObject object = m_db->object(objectId);
    if (object.objectId.isEmpty()) {
        if (error)
            *error = QStringLiteral("暂存对象不存在：%1").arg(objectId);
        return false;
    }
    if (object.committed) {
        if (error)
            *error = QStringLiteral("对象已提交，不能继续写入");
        return false;
    }
    if (block < 0 || block >= object.blockCount()) {
        if (error)
            *error = QStringLiteral("块号越界：%1（共 %2 块）").arg(block).arg(object.blockCount());
        return false;
    }
    const qint64 expectedOffset = block * object.blockSize;
    if (offset != expectedOffset) {
        if (error)
            *error = QStringLiteral("块偏移不匹配：期望 %1，实际 %2")
                         .arg(expectedOffset)
                         .arg(offset);
        return false;
    }
    const qint64 expectedSize =
        qMin<qint64>(object.blockSize, object.size - expectedOffset);
    if (data.size() != expectedSize) {
        if (error)
            *error = QStringLiteral("块长度不匹配：期望 %1，实际 %2")
                         .arg(expectedSize)
                         .arg(data.size());
        return false;
    }
    if (!crcHex.isEmpty() && !Protocol::crc32Matches(data, crcHex)) {
        if (error)
            *error = QStringLiteral("块 CRC32 校验失败");
        return false;
    }

    QFile file(objectFilePath(objectId));
    if (!file.open(QIODevice::ReadWrite)) {
        if (error)
            *error = QStringLiteral("无法打开暂存文件：%1").arg(file.errorString());
        return false;
    }
    if (!file.seek(expectedOffset) || file.write(data) != data.size()) {
        if (error)
            *error = QStringLiteral("写入暂存文件失败：%1").arg(file.errorString());
        return false;
    }
    file.flush();
    file.close();

    if (block < object.blocks.size())
        object.blocks[block] = QLatin1Char('1');
    return m_db->upsertObject(object, error);
}

QString SpoolStore::sha256OfFile(const QString &path, QString *error) const
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        if (error)
            *error = QStringLiteral("无法读取暂存文件：%1").arg(file.errorString());
        return QString();
    }
    QCryptographicHash hash(QCryptographicHash::Sha256);
    if (!hash.addData(&file)) {
        if (error)
            *error = QStringLiteral("读取暂存文件失败：%1").arg(file.errorString());
        return QString();
    }
    return QString::fromLatin1(hash.result().toHex());
}

bool SpoolStore::commit(const QString &objectId, QString *error)
{
    SpoolObject object = m_db->object(objectId);
    if (object.objectId.isEmpty()) {
        if (error)
            *error = QStringLiteral("暂存对象不存在：%1").arg(objectId);
        return false;
    }
    if (object.committed)
        return true;

    for (int i = 0; i < object.blockCount(); ++i) {
        if (!object.hasBlock(i)) {
            if (error)
                *error = QStringLiteral("仍有缺失块：第 %1 块未上传").arg(i);
            return false;
        }
    }

    if (!object.sha256.isEmpty()) {
        const QString actual = sha256OfFile(objectFilePath(objectId), error);
        if (actual.isEmpty())
            return false;
        if (actual.compare(object.sha256, Qt::CaseInsensitive) != 0) {
            if (error)
                *error = QStringLiteral("整文件 SHA-256 不匹配：期望 %1，实际 %2")
                             .arg(object.sha256, actual);
            return false;
        }
    }

    object.committed = true;
    if (!m_db->upsertObject(object, error))
        return false;
    Log::info(QStringLiteral("C"),
              QStringLiteral("[CLOUD_SPOOL_COMMIT] %1（%2 字节，目标 %3）")
                  .arg(objectId)
                  .arg(object.size)
                  .arg(object.targetSn));
    return true;
}

bool SpoolStore::remove(const QString &objectId, QString *error)
{
    const SpoolObject object = m_db->object(objectId);
    if (object.objectId.isEmpty())
        return true;
    QFile::remove(objectFilePath(objectId));
    const bool ok = m_db->removeObject(objectId, error);
    if (ok) {
        Log::info(QStringLiteral("C"),
                  QStringLiteral("[CLOUD_SPOOL_DEL] %1（目标 %2）")
                      .arg(objectId, object.targetSn));
    }
    return ok;
}

QByteArray SpoolStore::readBlock(const QString &objectId, int block, QString *error)
{
    const SpoolObject object = m_db->object(objectId);
    if (object.objectId.isEmpty()) {
        if (error)
            *error = QStringLiteral("暂存对象不存在：%1").arg(objectId);
        return QByteArray();
    }
    if (block < 0 || block >= object.blockCount()) {
        if (error)
            *error = QStringLiteral("块号越界：%1").arg(block);
        return QByteArray();
    }
    const qint64 offset = block * object.blockSize;
    const qint64 length = qMin<qint64>(object.blockSize, object.size - offset);

    QFile file(objectFilePath(objectId));
    if (!file.open(QIODevice::ReadOnly)) {
        if (error)
            *error = QStringLiteral("无法读取暂存文件：%1").arg(file.errorString());
        return QByteArray();
    }
    if (!file.seek(offset)) {
        if (error)
            *error = QStringLiteral("暂存文件定位失败");
        return QByteArray();
    }
    const QByteArray data = file.read(length);
    if (data.size() != length) {
        if (error)
            *error = QStringLiteral("暂存文件长度不足：期望 %1，实际 %2")
                         .arg(length)
                         .arg(data.size());
        return QByteArray();
    }
    return data;
}

int SpoolStore::purgeExpired()
{
    const QVector<SpoolObject> expired = m_db->expiredObjects(nowMs());
    int removed = 0;
    for (const SpoolObject &object : expired) {
        QFile::remove(objectFilePath(object.objectId));
        if (m_db->removeObject(object.objectId, nullptr))
            ++removed;
    }
    if (removed > 0) {
        Log::info(QStringLiteral("C"),
                  QStringLiteral("[CLOUD_SPOOL_EXPIRE] 清理 %1 个过期对象").arg(removed));
    }
    return removed;
}

int SpoolStore::objectCount() const
{
    return m_db->allObjects().size();
}

qint64 SpoolStore::totalBytes() const
{
    qint64 total = 0;
    for (const SpoolObject &object : m_db->allObjects())
        total += object.size;
    return total;
}

qint64 SpoolStore::bytesFor(const QString &targetSn) const
{
    return m_db->bytesFor(targetSn);
}
