#include "distreceiver.h"

#include <QDataStream>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QDateTime>

#include "distchunk.h"

namespace {

void setError(QString *error, const QString &text)
{
    if (error)
        *error = text;
}

QString metaDirFor(const QString &storeRoot)
{
    return QDir(storeRoot).absoluteFilePath(QStringLiteral(".fileserver/dist-recv"));
}

/** 位图序列化：QDataStream → base64（跨版本稳定，含长度） */
QByteArray encodeBitmap(const QBitArray &bits)
{
    QByteArray raw;
    QDataStream stream(&raw, QIODevice::WriteOnly);
    stream.setVersion(QDataStream::Qt_5_15);
    stream << bits;
    return raw.toBase64();
}

QBitArray decodeBitmap(const QString &base64, bool *ok)
{
    QByteArray raw = QByteArray::fromBase64(base64.toUtf8());
    QDataStream stream(&raw, QIODevice::ReadOnly);
    stream.setVersion(QDataStream::Qt_5_15);
    QBitArray bits;
    stream >> bits;
    *ok = (stream.status() == QDataStream::Ok);
    return bits;
}

} // namespace

DistReceiver::DistReceiver(const Options &options)
    : m_options(options)
{
}

DistReceiver::~DistReceiver()
{
    closeParts();
}

QString DistReceiver::metaPathFor(const QString &taskId) const
{
    return QDir(metaDirFor(m_options.storeRoot))
        .absoluteFilePath(taskId + QStringLiteral(".json"));
}

bool DistReceiver::begin(const DistManifest &manifest, QString *error)
{
    if (m_active) {
        setError(error, QStringLiteral("接收器已初始化"));
        return false;
    }
    if (!manifest.validate(error))
        return false;

    const QString root = QDir(m_options.storeRoot).absolutePath();
    if (!QDir().mkpath(root)) {
        setError(error, QStringLiteral("接收根目录无法创建：%1").arg(root));
        return false;
    }

    // 读取磁盘接收检查点（R1）：任务匹配且文件清单一致才恢复
    QHash<int, QBitArray> restored;
    bool resumed = false;
    QFile metaFile(metaPathFor(manifest.taskId));
    if (metaFile.exists() && metaFile.open(QIODevice::ReadOnly)) {
        const QJsonObject meta = QJsonDocument::fromJson(metaFile.readAll()).object();
        metaFile.close();
        if (meta.value(QStringLiteral("taskId")).toString() == manifest.taskId
            && meta.value(QStringLiteral("chunkSize")).toInt() == manifest.chunkSize) {
            const QJsonArray files = meta.value(QStringLiteral("files")).toArray();
            for (const QJsonValue &value : files) {
                const QJsonObject item = value.toObject();
                bool ok = false;
                const QBitArray bits = decodeBitmap(
                    item.value(QStringLiteral("bitmap")).toString(), &ok);
                for (const DistFile &file : manifest.files) {
                    if (file.fid == item.value(QStringLiteral("fid")).toInt()
                        && file.path == item.value(QStringLiteral("path")).toString()
                        && file.size == static_cast<qint64>(
                            item.value(QStringLiteral("size")).toDouble())
                        && ok && bits.size() == file.chunks) {
                        restored.insert(file.fid, bits);
                        break;
                    }
                }
            }
            resumed = !restored.isEmpty();
        }
    }

    QList<Entry> entries;
    for (const DistFile &file : manifest.files) {
        Entry entry;
        entry.file = file;
        entry.finalPath = QDir(root).absoluteFilePath(file.path);
        entry.partPath = entry.finalPath + QStringLiteral(".part");

        // 先建目标目录，再打开临时文件
        const QFileInfo finalInfo(entry.finalPath);
        if (!QDir().mkpath(finalInfo.absolutePath())) {
            setError(error, QStringLiteral("目标目录无法创建：%1").arg(finalInfo.absolutePath()));
            for (Entry &created : entries)
                delete created.part;
            return false;
        }
        entry.part = new QFile(entry.partPath);
        // 恢复且磁盘已有 .part：不截断继续写入；否则全新开始
        const bool keepPart = resumed && restored.contains(file.fid)
                              && QFile::exists(entry.partPath);
        if (keepPart) {
            if (!entry.part->open(QIODevice::ReadWrite)) {
                setError(error, QStringLiteral("无法打开临时文件：%1").arg(entry.partPath));
                delete entry.part;
                for (Entry &created : entries)
                    delete created.part;
                return false;
            }
        } else {
            if (!entry.part->open(QIODevice::WriteOnly | QIODevice::Truncate)) {
                setError(error, QStringLiteral("无法创建临时文件：%1").arg(entry.partPath));
                delete entry.part;
                for (Entry &created : entries)
                    delete created.part;
                return false;
            }
            restored.remove(file.fid); // .part 缺失的文件按全新接收
        }

        if (restored.contains(file.fid))
            entry.bitmap = restored.value(file.fid);
        else
            entry.bitmap = QBitArray(file.chunks, false);
        // 位图与已收计数保持一致（防止恢复元数据自相矛盾）
        int receivedCount = 0;
        for (int index = 0; index < entry.bitmap.size(); ++index)
            if (entry.bitmap.testBit(index))
                ++receivedCount;
        entry.received = receivedCount;
        entries.append(entry);
    }

    m_entries = entries;
    m_manifest = manifest;
    m_active = true;
    m_committed = false;
    m_duplicates = 0;
    m_corrupt = 0;
    m_committedPaths.clear();
    m_resumed = resumed && !restored.isEmpty();
    // 无条件落盘占位检查点（R1）：任意时刻崩溃/被杀，重启后都能经 replay 通路续收
    saveBitmap(nullptr);
    return true;
}

DistReceiver::Entry *DistReceiver::entryFor(int fid)
{
    for (Entry &entry : m_entries) {
        if (entry.file.fid == fid)
            return &entry;
    }
    return nullptr;
}

bool DistReceiver::onChunk(const QByteArray &packet, QString *error)
{
    if (!m_active) {
        setError(error, QStringLiteral("接收器未初始化"));
        return false;
    }

    DistChunk::Header header;
    QByteArray data;
    if (!DistChunk::decode(packet, &header, &data, error)) {
        ++m_corrupt;
        return false;
    }

    Entry *entry = entryFor(static_cast<int>(header.fid));
    if (!entry) {
        ++m_corrupt;
        setError(error, QStringLiteral("未知文件序号：fid=%1").arg(header.fid));
        return false;
    }
    if (header.index >= static_cast<quint32>(entry->file.chunks)) {
        ++m_corrupt;
        setError(error, QStringLiteral("分片序号越界：fid=%1 index=%2（共 %3 片）")
                            .arg(header.fid)
                            .arg(header.index)
                            .arg(entry->file.chunks));
        return false;
    }

    const qint64 offset = static_cast<qint64>(header.index) * m_manifest.chunkSize;
    if (static_cast<qint64>(header.offset) != offset) {
        ++m_corrupt;
        setError(error, QStringLiteral("分片偏移与序号不一致：index=%1 offset=%2 期望 %3")
                            .arg(header.index)
                            .arg(header.offset)
                            .arg(offset));
        return false;
    }
    const int expectedLength =
        static_cast<int>(qMin<qint64>(m_manifest.chunkSize, entry->file.size - offset));
    if (data.size() != expectedLength) {
        ++m_corrupt;
        setError(error, QStringLiteral("分片长度不符：index=%1 实际 %2 期望 %3")
                            .arg(header.index)
                            .arg(data.size())
                            .arg(expectedLength));
        return false;
    }

    // 重复包过滤：位图已置位直接丢弃，不重复写盘
    if (entry->bitmap.testBit(static_cast<int>(header.index))) {
        ++m_duplicates;
        return true;
    }

    if (!entry->part->seek(offset)) {
        ++m_corrupt;
        setError(error, QStringLiteral("分片定位失败：index=%1").arg(header.index));
        return false;
    }
    if (entry->part->write(data) != data.size()) {
        ++m_corrupt;
        setError(error, QStringLiteral("分片写入失败：index=%1").arg(header.index));
        return false;
    }
    entry->bitmap.setBit(static_cast<int>(header.index));
    ++entry->received;
    return true;
}

bool DistReceiver::hasHole() const
{
    for (const Entry &entry : m_entries) {
        if (entry.received < entry.file.chunks)
            return true;
    }
    return false;
}

QString DistReceiver::rangesFor(int fid) const
{
    for (const Entry &entry : m_entries) {
        if (entry.file.fid != fid)
            continue;
        QList<quint32> missing;
        for (int index = 0; index < entry.file.chunks; ++index) {
            if (!entry.bitmap.testBit(index))
                missing.append(static_cast<quint32>(index));
        }
        return DistChunk::compressRanges(missing);
    }
    return QString();
}

QString DistReceiver::nackPayload(int round) const
{
    QJsonArray missingArray;
    for (const Entry &entry : m_entries) {
        const QString ranges = rangesFor(entry.file.fid);
        if (ranges.isEmpty())
            continue;
        QJsonObject item;
        item.insert(QStringLiteral("fid"), entry.file.fid);
        item.insert(QStringLiteral("ranges"), ranges);
        missingArray.append(item);
    }
    QJsonObject object;
    object.insert(QStringLiteral("round"), round);
    object.insert(QStringLiteral("missing"), missingArray);
    return QString::fromUtf8(QJsonDocument(object).toJson(QJsonDocument::Compact));
}

bool DistReceiver::saveBitmap(QString *error)
{
    if (m_entries.isEmpty())
        return false;
    QJsonArray fileList;
    for (const Entry &entry : m_entries) {
        fileList.append(QJsonObject{
            {QStringLiteral("fid"), entry.file.fid},
            {QStringLiteral("path"), entry.file.path},
            {QStringLiteral("size"), double(entry.file.size)},
            {QStringLiteral("bitmap"), QString::fromUtf8(encodeBitmap(entry.bitmap))},
        });
    }
    QJsonObject meta;
    meta.insert(QStringLiteral("taskId"), m_manifest.taskId);
    meta.insert(QStringLiteral("createdAt"), double(m_manifest.createdAt));
    meta.insert(QStringLiteral("chunkSize"), m_manifest.chunkSize);
    meta.insert(QStringLiteral("files"), fileList);
    // 原子写：先写临时文件再替换
    QDir().mkpath(metaDirFor(m_options.storeRoot));
    const QString metaPath = metaPathFor(m_manifest.taskId);
    const QString tmpPath = metaPath + QStringLiteral(".tmp");
    QFile tmp(tmpPath);
    if (!tmp.open(QIODevice::WriteOnly | QIODevice::Truncate)
        || tmp.write(QJsonDocument(meta).toJson(QJsonDocument::Compact)) < 0) {
        setError(error, QStringLiteral("接收检查点写入失败：%1").arg(tmpPath));
        return false;
    }
    tmp.close();
    QFile::remove(metaPath);
    if (!QFile::rename(tmpPath, metaPath)) {
        setError(error, QStringLiteral("接收检查点替换失败：%1").arg(metaPath));
        return false;
    }
    return true;
}

void DistReceiver::deleteMeta()
{
    QFile::remove(metaPathFor(m_manifest.taskId));
}

int DistReceiver::received() const
{
    int total = 0;
    for (const Entry &entry : m_entries)
        total += entry.received;
    return total;
}

int DistReceiver::totalChunks() const
{
    int total = 0;
    for (const Entry &entry : m_entries)
        total += entry.file.chunks;
    return total;
}

bool DistReceiver::finish(QString *error)
{
    if (!m_active) {
        setError(error, QStringLiteral("接收器未初始化"));
        return false;
    }
    if (hasHole()) {
        QStringList detail;
        for (const Entry &entry : m_entries) {
            const QString ranges = rangesFor(entry.file.fid);
            if (!ranges.isEmpty())
                detail.append(QStringLiteral("%1:%2").arg(entry.file.fid).arg(ranges));
        }
        setError(error, QStringLiteral("仍有缺失分片：%1").arg(detail.join(QLatin1Char(';'))));
        return false;
    }

    // 先整体校验，全部通过后才提交，避免"部分文件已提交、部分失败"
    for (Entry &entry : m_entries) {
        entry.part->flush();
        entry.part->close();
        QFile verify(entry.partPath);
        if (!verify.open(QIODevice::ReadOnly)) {
            setError(error, QStringLiteral("校验时无法读取临时文件：%1").arg(entry.partPath));
            return false;
        }
        QString hashError;
        const QString actual = DistChunk::sha256Hex(verify, entry.file.size, &hashError);
        verify.close();
        if (actual.isEmpty()) {
            setError(error, hashError.isEmpty() ? QStringLiteral("计算校验值失败") : hashError);
            return false;
        }
        if (actual.compare(entry.file.sha256, Qt::CaseInsensitive) != 0) {
            setError(error, QStringLiteral("文件校验失败（SHA-256 不一致）：%1")
                                .arg(entry.file.path));
            if (!m_options.keepPartOnFailure)
                QFile::remove(entry.partPath);
            return false;
        }
    }

    for (Entry &entry : m_entries) {
        if (QFile::exists(entry.finalPath) && !QFile::remove(entry.finalPath)) {
            setError(error, QStringLiteral("无法替换目标文件：%1").arg(entry.file.path));
            return false;
        }
        if (!QFile::rename(entry.partPath, entry.finalPath)) {
            setError(error, QStringLiteral("原子提交失败：%1").arg(entry.file.path));
            return false;
        }
        m_committedPaths.append(entry.finalPath);
        delete entry.part;
        entry.part = nullptr;
    }

    // 提交后关闭句柄（part 指针已清空）
    m_active = false;
    m_committed = true;
    deleteMeta(); // 提交成功，接收检查点使命完成（R1）
    return true;
}

void DistReceiver::cancel()
{
    cleanupParts();
    m_active = false;
    deleteMeta(); // 中止接收，清理检查点（R1）
}

void DistReceiver::closeParts()
{
    for (Entry &entry : m_entries) {
        if (entry.part) {
            entry.part->close();
            delete entry.part;
            entry.part = nullptr;
        }
    }
}

void DistReceiver::cleanupParts()
{
    for (Entry &entry : m_entries) {
        if (entry.part) {
            entry.part->close();
            delete entry.part;
            entry.part = nullptr;
        }
        if (!entry.partPath.isEmpty())
            QFile::remove(entry.partPath);
    }
    m_entries.clear();
}
