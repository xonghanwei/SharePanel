#include "fileservice.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QStorageInfo>

#include <cerrno>
#include <cstring>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <io.h>
#else
#include <unistd.h>
#endif

namespace {

#ifdef Q_OS_WIN
const Qt::CaseSensitivity kPathCase = Qt::CaseInsensitive;
#else
const Qt::CaseSensitivity kPathCase = Qt::CaseSensitive;
#endif

QString normalized(const QString &path)
{
    return QDir::fromNativeSeparators(QDir::cleanPath(path));
}

bool isPathWithin(const QString &path, const QString &root)
{
    QString p = normalized(path);
    QString r = normalized(root);
    if (p.compare(r, kPathCase) == 0)
        return true;
    if (!r.endsWith(QLatin1Char('/')))
        r += QLatin1Char('/');
    return p.startsWith(r, kPathCase);
}

bool setError(QString *error, const QString &text)
{
    if (error)
        *error = text;
    return false;
}

QString nativeError()
{
#ifdef Q_OS_WIN
    return qt_error_string(static_cast<int>(GetLastError()));
#else
    return QString::fromLocal8Bit(std::strerror(errno));
#endif
}

} // namespace

namespace FileService {

QString partPathFor(const QString &finalPath)
{
    return finalPath + QStringLiteral(".part");
}

QString metaPathFor(const QString &finalPath)
{
    return finalPath + QStringLiteral(".part.meta");
}

qint64 blockSizeFor(qint64 size)
{
    if (size <= 0)
        return kMinBlockSize;

    qint64 block = (size + kMaxBlocksPerFile - 1) / kMaxBlocksPerFile;
    block = ((block + kMinBlockSize - 1) / kMinBlockSize) * kMinBlockSize;
    return qMax<qint64>(kMinBlockSize, block);
}

BlockMap makeBlockMap(qint64 size, qint64 blockSize)
{
    BlockMap map;
    map.size = qMax<qint64>(0, size);
    map.blockSize = blockSize > 0 ? blockSize : blockSizeFor(map.size);
    map.blockCount = map.size > 0 ? (map.size + map.blockSize - 1) / map.blockSize : 0;
    map.bits = QByteArray(static_cast<int>((map.blockCount + 7) / 8), '\0');
    return map;
}

void markBlocksUpTo(BlockMap &map, qint64 prefixBytes)
{
    if (prefixBytes <= 0 || map.blockSize <= 0)
        return;
    if (prefixBytes >= map.size) {
        for (qint64 i = 0; i < map.blockCount; ++i)
            setBlockComplete(map, i);
        return;
    }
    const qint64 limit = qMin(prefixBytes / map.blockSize, map.blockCount);
    for (qint64 i = 0; i < limit; ++i)
        setBlockComplete(map, i);
}

qint64 blockOffset(const BlockMap &map, qint64 index)
{
    return index * map.blockSize;
}

qint64 blockLength(const BlockMap &map, qint64 index)
{
    if (index < 0 || index >= map.blockCount)
        return 0;
    const qint64 start = blockOffset(map, index);
    return qMin(map.blockSize, map.size - start);
}

bool blockComplete(const BlockMap &map, qint64 index)
{
    if (index < 0 || index >= map.blockCount)
        return false;
    const int byte = static_cast<int>(index / 8);
    if (byte < 0 || byte >= map.bits.size())
        return false;
    return (map.bits.at(byte) & static_cast<char>(1u << (index % 8))) != 0;
}

void setBlockComplete(BlockMap &map, qint64 index)
{
    if (index < 0 || index >= map.blockCount)
        return;
    const int byte = static_cast<int>(index / 8);
    if (byte < 0 || byte >= map.bits.size())
        return;
    map.bits[byte] = static_cast<char>(map.bits.at(byte) | (1u << (index % 8)));
}

qint64 completeBlockCount(const BlockMap &map)
{
    qint64 count = 0;
    for (qint64 i = 0; i < map.blockCount; ++i) {
        if (blockComplete(map, i))
            ++count;
    }
    return count;
}

qint64 completeBytes(const BlockMap &map)
{
    qint64 bytes = 0;
    for (qint64 i = 0; i < map.blockCount; ++i) {
        if (blockComplete(map, i))
            bytes += blockLength(map, i);
    }
    return bytes;
}

qint64 contiguousBytes(const BlockMap &map)
{
    qint64 bytes = 0;
    for (qint64 i = 0; i < map.blockCount; ++i) {
        if (!blockComplete(map, i))
            break;
        bytes += blockLength(map, i);
    }
    return bytes;
}

qint64 firstIncompleteBlock(const BlockMap &map)
{
    for (qint64 i = 0; i < map.blockCount; ++i) {
        if (!blockComplete(map, i))
            return i;
    }
    return map.blockCount;
}

bool allBlocksComplete(const BlockMap &map)
{
    return map.blockCount == 0 || firstIncompleteBlock(map) == map.blockCount;
}

QString encodeBlocks(const BlockMap &map)
{
    return QString::fromLatin1(map.bits.toHex());
}

bool decodeBlocks(const QString &hex, BlockMap *map)
{
    if (!map)
        return false;
    const int expected = static_cast<int>((map->blockCount + 7) / 8);
    if (expected < 0)
        return false;

    const QString text = hex.trimmed();
    if (text.isEmpty())
        return expected == 0;

    // 允许对端发送比当前块数更长的位图（文件大小变化），只取前 expected 字节。
    const QByteArray bytes = QByteArray::fromHex(text.toLatin1());
    if (bytes.size() * 2 != text.size())
        return false; // 含非十六进制字符
    if (bytes.size() < expected)
        return false;

    map->bits = bytes.left(expected);
    return true;
}

bool readMeta(const QString &finalPath, PartMeta *meta, QString *error)
{
    const QString path = metaPathFor(finalPath);
    QFile file(path);
    if (!file.exists())
        return setError(error, QStringLiteral("续传元数据不存在：%1").arg(path));
    if (!file.open(QIODevice::ReadOnly))
        return setError(error, QStringLiteral("无法读取续传元数据：%1（%2）")
                                   .arg(path, file.errorString()));

    const QByteArray bytes = file.readAll();
    file.close();

    QJsonParseError parseError;
    const QJsonDocument doc = QJsonDocument::fromJson(bytes, &parseError);
    if (parseError.error != QJsonParseError::NoError || !doc.isObject())
        return setError(error, QStringLiteral("续传元数据不是合法 JSON：%1").arg(path));

    const QJsonObject obj = doc.object();
    PartMeta parsed;
    parsed.v = obj.value(QStringLiteral("v")).toInt(0);
    parsed.size = static_cast<qint64>(obj.value(QStringLiteral("size")).toDouble(-1));
    parsed.sha256 = obj.value(QStringLiteral("sha256")).toString().trimmed().toLower();
    parsed.chunk = obj.value(QStringLiteral("chunk")).toInt(0);
    parsed.verified = static_cast<qint64>(obj.value(QStringLiteral("verified")).toDouble(-1));
    parsed.blockSize = static_cast<qint64>(obj.value(QStringLiteral("block")).toDouble(0));
    parsed.blocks = obj.value(QStringLiteral("blocks")).toString().trimmed();
    parsed.updated = QDateTime::fromString(obj.value(QStringLiteral("updated")).toString(),
                                           Qt::ISODate);

    if (parsed.v < 1 || parsed.v > 3 || parsed.size < 0 || parsed.sha256.isEmpty()
        || parsed.chunk <= 0 || parsed.verified < 0)
        return setError(error, QStringLiteral("续传元数据字段非法：%1").arg(path));

    if (meta)
        *meta = parsed;
    return true;
}

bool writeMeta(const QString &finalPath, const PartMeta &meta, QString *error)
{
    if (meta.size < 0 || meta.sha256.isEmpty() || meta.chunk <= 0 || meta.verified < 0)
        return setError(error, QStringLiteral("拒绝写入非法的续传元数据"));
    if (meta.v >= 3 && (meta.blockSize <= 0 || meta.blocks.isEmpty()))
        return setError(error, QStringLiteral("拒绝写入缺少块位图的 v3 元数据"));

    const QString path = metaPathFor(finalPath);
    QString dirError;
    if (!ensureParentDir(path, &dirError))
        return setError(error, dirError);

    QJsonObject obj;
    obj.insert(QStringLiteral("v"), meta.v);
    obj.insert(QStringLiteral("size"), static_cast<double>(meta.size));
    obj.insert(QStringLiteral("sha256"), meta.sha256.trimmed().toLower());
    obj.insert(QStringLiteral("chunk"), meta.chunk);
    obj.insert(QStringLiteral("verified"), static_cast<double>(meta.verified));
    if (meta.v >= 3) {
        obj.insert(QStringLiteral("block"), static_cast<double>(meta.blockSize));
        obj.insert(QStringLiteral("blocks"), meta.blocks);
    }
    const QDateTime updated = meta.updated.isValid() ? meta.updated
                                                     : QDateTime::currentDateTimeUtc();
    obj.insert(QStringLiteral("updated"), updated.toUTC().toString(Qt::ISODate));

    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly))
        return setError(error, QStringLiteral("无法写入续传元数据：%1（%2）")
                                   .arg(path, file.errorString()));
    const QByteArray bytes = QJsonDocument(obj).toJson(QJsonDocument::Compact);
    if (file.write(bytes) != bytes.size())
        return setError(error, QStringLiteral("写入续传元数据失败：%1（%2）")
                                   .arg(path, file.errorString()));
    if (!file.commit())
        return setError(error, QStringLiteral("提交续传元数据失败：%1（%2）")
                                   .arg(path, file.errorString()));
    return true;
}

bool removeIfExists(const QString &path, QString *error)
{
    if (!QFileInfo::exists(path))
        return true;
    QFile file(path);
    if (!file.remove())
        return setError(error, QStringLiteral("无法删除文件：%1（%2）").arg(path, file.errorString()));
    return true;
}

bool removePartFiles(const QString &finalPath, QString *error)
{
    if (!removeIfExists(partPathFor(finalPath), error))
        return false;
    return removeIfExists(metaPathFor(finalPath), error);
}

bool truncateFile(const QString &path, qint64 size, QString *error)
{
    if (size < 0)
        return setError(error, QStringLiteral("截断长度非法：%1").arg(size));

    QFile file(path);
    if (!file.exists()) {
        if (size != 0)
            return setError(error, QStringLiteral("文件不存在：%1").arg(path));
        if (!file.open(QIODevice::WriteOnly))
            return setError(error, QStringLiteral("无法创建文件：%1（%2）")
                                       .arg(path, file.errorString()));
        file.close();
        return true;
    }

    if (!file.open(QIODevice::ReadWrite))
        return setError(error, QStringLiteral("无法打开文件：%1（%2）")
                                   .arg(path, file.errorString()));
    if (!file.resize(size))
        return setError(error, QStringLiteral("无法截断文件：%1（%2）")
                                   .arg(path, file.errorString()));
    if (!file.flush())
        return setError(error, QStringLiteral("刷新文件失败：%1（%2）")
                                   .arg(path, file.errorString()));
    file.close();
    return true;
}

qint64 fileSize(const QString &path)
{
    const QFileInfo info(path);
    if (!info.exists() || !info.isFile())
        return -1;
    return info.size();
}

bool planResume(const QString &finalPath, qint64 expectedSize, const QString &expectedSha256,
                bool allowResume, bool blockMode, ResumePlan *plan, QString *error)
{
    if (!plan)
        return setError(error, QStringLiteral("内部错误：ResumePlan 为空"));
    if (expectedSize < 0 || expectedSha256.trimmed().isEmpty())
        return setError(error, QStringLiteral("续传判定参数非法"));

    const QString part = partPathFor(finalPath);
    const QString expected = expectedSha256.trimmed().toLower();
    ResumePlan result;
    result.map = makeBlockMap(expectedSize);

    auto finishStartFromZero = [&](const QString &reason, bool removeFiles) -> bool {
        if (removeFiles) {
            QString removeError;
            if (!removePartFiles(finalPath, &removeError))
                return setError(error, removeError);
        } else {
            removeIfExists(metaPathFor(finalPath), nullptr);
        }
        if (blockMode) {
            // 块模式需要定长 .part：未写入的块保持空洞，由位图决定是否可信。
            QString createError;
            if (!QFileInfo::exists(part)) {
                QFile file(part);
                if (!file.open(QIODevice::WriteOnly))
                    return setError(error, QStringLiteral("无法创建临时文件：%1（%2）")
                                               .arg(part, file.errorString()));
                file.close();
            }
            if (!truncateFile(part, expectedSize, &createError))
                return setError(error, createError);
        }
        result.action = ResumePlan::Action::StartFromZero;
        result.offset = 0;
        result.partSize = blockMode ? expectedSize : 0;
        result.map = makeBlockMap(expectedSize);
        result.reason = reason;
        *plan = result;
        return true;
    };

    if (!allowResume)
        return finishStartFromZero(QStringLiteral("续传已禁用，从头传输"), true);

    if (!QFileInfo::exists(part))
        return finishStartFromZero(QStringLiteral("无临时文件，从头传输"), false);

    PartMeta meta;
    QString metaError;
    if (!readMeta(finalPath, &meta, &metaError))
        return finishStartFromZero(QStringLiteral("续传元数据缺失或损坏，已重置"), true);

    if (meta.size != expectedSize || meta.sha256.compare(expected, Qt::CaseInsensitive) != 0)
        return finishStartFromZero(QStringLiteral("续传元数据与请求不匹配，已重置"), true);

    if (meta.verified > expectedSize)
        return finishStartFromZero(QStringLiteral("续传偏移超出文件大小，已重置"), true);

    const qint64 actual = fileSize(part);
    if (actual < 0)
        return finishStartFromZero(QStringLiteral("临时文件不可读，已重置"), true);

    // 位图：只有元数据版本与块大小都匹配时才信任位图，否则退化为连续前缀。
    BlockMap map = makeBlockMap(expectedSize);
    bool bitmapTrusted = false;
    if (meta.v >= 3 && meta.blockSize == map.blockSize && !meta.blocks.isEmpty()) {
        if (decodeBlocks(meta.blocks, &map))
            bitmapTrusted = true;
        else
            return finishStartFromZero(QStringLiteral("续传位图损坏，已重置"), true);
    }
    if (!bitmapTrusted)
        markBlocksUpTo(map, qMin(meta.verified, expectedSize));

    // 任何超出文件实际长度的完成块都不可信（例如 .part 被外部截断）。
    for (qint64 i = 0; i < map.blockCount; ++i) {
        if (blockComplete(map, i) && blockOffset(map, i) + blockLength(map, i) > actual) {
            map.bits[static_cast<int>(i / 8)] =
                static_cast<char>(map.bits.at(static_cast<int>(i / 8))
                                  & ~(1u << (i % 8)));
        }
    }

    if (allBlocksComplete(map)) {
        QString hash;
        QString hashError;
        if (computeSha256(part, &hash, &hashError)
            && hash.compare(expected, Qt::CaseInsensitive) == 0) {
            result.action = ResumePlan::Action::AlreadyComplete;
            result.offset = expectedSize;
            result.partSize = actual;
            result.map = map;
            result.reason = QStringLiteral("临时文件完整且哈希一致");
            *plan = result;
            return true;
        }

        QString truncateError;
        if (!truncateFile(part, 0, &truncateError))
            return setError(error, truncateError);
        return finishStartFromZero(QStringLiteral("临时文件哈希不符，已重置"), false);
    }

    if (!blockMode) {
        // 顺序续传：只保留连续前缀，保证旧版对端语义不变。
        const qint64 verified = qMin(contiguousBytes(map), actual);
        if (actual != verified) {
            QString truncateError;
            if (!truncateFile(part, verified, &truncateError))
                return setError(error, truncateError);
        }

        BlockMap kept = makeBlockMap(expectedSize);
        markBlocksUpTo(kept, verified);

        meta.v = 3;
        meta.verified = verified;
        meta.blockSize = kept.blockSize;
        meta.blocks = encodeBlocks(kept);
        meta.updated = QDateTime::currentDateTimeUtc();
        QString metaWriteError;
        if (!writeMeta(finalPath, meta, &metaWriteError))
            return setError(error, metaWriteError);

        result.action = verified > 0 ? ResumePlan::Action::Resume
                                     : ResumePlan::Action::StartFromZero;
        result.offset = verified;
        result.partSize = verified;
        result.map = kept;
        result.reason = verified > 0 ? QStringLiteral("从已验证前缀续传")
                                     : QStringLiteral("已验证前缀为 0，从头传输");
        *plan = result;
        return true;
    }

    // 块模式：保留空洞，把 .part 补齐到期望长度。
    if (actual != expectedSize) {
        QString resizeError;
        if (!truncateFile(part, expectedSize, &resizeError))
            return setError(error, resizeError);
    }

    const qint64 doneBlocks = completeBlockCount(map);
    const qint64 doneBytes = completeBytes(map);

    meta.v = 3;
    meta.verified = contiguousBytes(map);
    meta.blockSize = map.blockSize;
    meta.blocks = encodeBlocks(map);
    meta.updated = QDateTime::currentDateTimeUtc();
    QString metaWriteError;
    if (!writeMeta(finalPath, meta, &metaWriteError))
        return setError(error, metaWriteError);

    result.action = doneBytes > 0 ? ResumePlan::Action::Resume
                                  : ResumePlan::Action::StartFromZero;
    result.offset = meta.verified;
    result.partSize = expectedSize;
    result.map = map;
    result.reason = doneBlocks > 0
                        ? QStringLiteral("块级续传：已完成 %1/%2 块")
                              .arg(doneBlocks)
                              .arg(map.blockCount)
                        : QStringLiteral("无已完成块，从头传输");
    *plan = result;
    return true;
}

bool computeSha256(const QString &path, QString *hash, QString *error,
                   const ProgressFn &progress)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return setError(error, QStringLiteral("无法打开文件：%1（%2）")
                                   .arg(path, file.errorString()));

    const qint64 total = file.size();
    const qint64 block = 1024 * 1024;
    const qint64 progressInterval = 4 * 1024 * 1024;

    QCryptographicHash hasher(QCryptographicHash::Sha256);
    qint64 done = 0;
    qint64 sinceProgress = 0;

    while (!file.atEnd()) {
        const QByteArray buffer = file.read(block);
        if (buffer.isEmpty() && file.error() != QFile::NoError)
            return setError(error, QStringLiteral("读取文件失败：%1（%2）")
                                       .arg(path, file.errorString()));
        hasher.addData(buffer);
        done += buffer.size();
        sinceProgress += buffer.size();
        if (progress && sinceProgress >= progressInterval) {
            sinceProgress = 0;
            if (!progress(done, total))
                return setError(error, QStringLiteral("已取消"));
        }
    }
    file.close();

    if (progress && !progress(done, total))
        return setError(error, QStringLiteral("已取消"));

    if (hash)
        *hash = QString::fromLatin1(hasher.result().toHex());
    return true;
}

bool resolveRemotePath(const QString &storeDir, const QString &requested, bool allowAny,
                       QString *resolved, QString *error)
{
    const QString path = requested.trimmed();
    if (path.isEmpty())
        return setError(error, QStringLiteral("远端路径为空"));

    if (allowAny) {
        if (resolved)
            *resolved = QFileInfo(path).absoluteFilePath();
        return true;
    }

    if (QDir::isAbsolutePath(path))
        return setError(error, QStringLiteral("不允许绝对路径：%1（需在 store-dir 内使用相对路径）")
                                   .arg(path));

#ifdef Q_OS_WIN
    // 拒绝盘符相对路径（C:foo）与备用数据流语法，避免绕过根目录
    if (path.contains(QLatin1Char(':')))
        return setError(error, QStringLiteral("路径包含非法字符：%1").arg(path));
#endif

    const QString cleaned = QDir::cleanPath(path);
    if (cleaned.isEmpty() || cleaned == QLatin1String(".")
        || cleaned == QLatin1String("..")
        || cleaned.startsWith(QStringLiteral("../")))
        return setError(error, QStringLiteral("路径越界：%1").arg(path));

    const QString rootCanonical = QFileInfo(storeDir).canonicalFilePath();
    if (rootCanonical.isEmpty())
        return setError(error, QStringLiteral("store-dir 不存在：%1").arg(storeDir));

    const QString full = QDir(rootCanonical).absoluteFilePath(cleaned);
    if (!isPathWithin(full, rootCanonical))
        return setError(error, QStringLiteral("路径越界：%1").arg(path));

    // 校验路径中已存在部分（含符号链接）解析后仍在根目录内
    QString existing = full;
    while (!QFileInfo::exists(existing)) {
        const QFileInfo info(existing);
        const QString parent = info.absolutePath();
        if (info.fileName().isEmpty() || parent == existing)
            break;
        existing = parent;
    }
    const QString canonicalExisting = QFileInfo(existing).canonicalFilePath();
    if (!canonicalExisting.isEmpty() && !isPathWithin(canonicalExisting, rootCanonical))
        return setError(error, QStringLiteral("路径经符号链接逃逸出 store-dir：%1").arg(path));

    if (resolved)
        *resolved = full;
    return true;
}

bool ensureStoreDir(const QString &dir, QString *resolved, QString *error)
{
    const QString path = dir.trimmed();
    if (path.isEmpty())
        return setError(error, QStringLiteral("store-dir 为空"));

    if (!QDir(path).exists() && !QDir().mkpath(path))
        return setError(error, QStringLiteral("无法创建 store-dir：%1").arg(path));

    const QFileInfo info(path);
    if (!info.isDir())
        return setError(error, QStringLiteral("store-dir 不是目录：%1").arg(path));

    const QString canonical = info.canonicalFilePath();
    if (canonical.isEmpty())
        return setError(error, QStringLiteral("无法解析 store-dir：%1").arg(path));

    if (resolved)
        *resolved = canonical;
    return true;
}

bool ensureParentDir(const QString &path, QString *error)
{
    const QString dir = QFileInfo(path).absolutePath();
    if (dir.isEmpty())
        return true;
    if (!QDir().mkpath(dir))
        return setError(error, QStringLiteral("无法创建目录：%1").arg(dir));
    return true;
}

bool checkDiskSpace(const QString &path, qint64 neededBytes, QString *error)
{
    if (neededBytes <= 0)
        return true;

    const QFileInfo info(path);
    const QString target = info.exists() && info.isDir() ? info.absoluteFilePath()
                                                         : info.absolutePath();
    const QStorageInfo storage(target);
    if (!storage.isValid() || !storage.isReady())
        return true;

    const qint64 available = storage.bytesAvailable();
    if (available >= neededBytes)
        return true;

    return setError(error, QStringLiteral("磁盘空间不足：需要 %1 字节，可用 %2 字节（%3）")
                               .arg(neededBytes)
                               .arg(available)
                               .arg(target));
}

bool syncFile(QFile &file, QString *error)
{
    if (!file.isOpen())
        return setError(error, QStringLiteral("文件未打开，无法落盘"));
    if (!file.flush())
        return setError(error, QStringLiteral("刷新文件失败：%1").arg(file.errorString()));

#ifdef Q_OS_WIN
    const qintptr handle = file.handle();
    if (handle == -1)
        return setError(error, QStringLiteral("无法获取文件句柄"));
    const intptr_t osHandle = _get_osfhandle(static_cast<int>(handle));
    if (osHandle == -1)
        return setError(error, QStringLiteral("无法获取系统文件句柄"));
    if (!FlushFileBuffers(reinterpret_cast<HANDLE>(osHandle)))
        return setError(error, QStringLiteral("落盘失败：%1").arg(nativeError()));
#else
    if (::fsync(static_cast<int>(file.handle())) != 0)
        return setError(error, QStringLiteral("落盘失败：%1").arg(nativeError()));
#endif
    return true;
}

CommitStatus commitPart(const QString &partPath, const QString &finalPath, bool overwrite,
                        QString *error)
{
    if (!QFileInfo::exists(partPath)) {
        setError(error, QStringLiteral("临时文件不存在：%1").arg(partPath));
        return CommitStatus::IoError;
    }
    if (!overwrite && QFileInfo::exists(finalPath)) {
        setError(error, QStringLiteral("目标文件已存在：%1").arg(finalPath));
        return CommitStatus::Exists;
    }

    QString dirError;
    if (!ensureParentDir(finalPath, &dirError)) {
        setError(error, dirError);
        return CommitStatus::IoError;
    }

#ifdef Q_OS_WIN
    DWORD flags = MOVEFILE_WRITE_THROUGH;
    if (overwrite)
        flags |= MOVEFILE_REPLACE_EXISTING;
    if (!MoveFileExW(reinterpret_cast<LPCWSTR>(QDir::toNativeSeparators(partPath).utf16()),
                     reinterpret_cast<LPCWSTR>(QDir::toNativeSeparators(finalPath).utf16()),
                     flags)) {
        const DWORD code = GetLastError();
        if (code == ERROR_ALREADY_EXISTS || code == ERROR_FILE_EXISTS) {
            setError(error, QStringLiteral("目标文件已存在：%1").arg(finalPath));
            return CommitStatus::Exists;
        }
        setError(error, QStringLiteral("提交文件失败：%1（%2）").arg(finalPath, nativeError()));
        return CommitStatus::IoError;
    }
    return CommitStatus::Ok;
#else
    const QByteArray from = QFile::encodeName(partPath);
    const QByteArray to = QFile::encodeName(finalPath);

    if (overwrite) {
        if (::rename(from.constData(), to.constData()) != 0) {
            setError(error, QStringLiteral("提交文件失败：%1（%2）").arg(finalPath, nativeError()));
            return CommitStatus::IoError;
        }
        return CommitStatus::Ok;
    }

    // 不覆盖：link 在同一文件系统上是原子的，目标已存在时返回 EEXIST
    if (::link(from.constData(), to.constData()) == 0) {
        ::unlink(from.constData());
        return CommitStatus::Ok;
    }
    if (errno == EEXIST) {
        setError(error, QStringLiteral("目标文件已存在：%1").arg(finalPath));
        return CommitStatus::Exists;
    }
    if (errno == EPERM || errno == EOPNOTSUPP || errno == ENOSYS) {
        if (QFileInfo::exists(finalPath)) {
            setError(error, QStringLiteral("目标文件已存在：%1").arg(finalPath));
            return CommitStatus::Exists;
        }
        if (::rename(from.constData(), to.constData()) == 0)
            return CommitStatus::Ok;
    }
    setError(error, QStringLiteral("提交文件失败：%1（%2）").arg(finalPath, nativeError()));
    return CommitStatus::IoError;
#endif
}

} // namespace FileService
