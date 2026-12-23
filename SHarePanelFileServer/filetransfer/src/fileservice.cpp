#include "fileservice.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>

namespace FileService {

QString partPathFor(const QString &path)
{
    return path + QStringLiteral(".part");
}

bool computeSha256(const QString &path, QString *hash, QString *error)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        if (error)
            *error = QStringLiteral("无法打开文件：%1（%2）").arg(path, file.errorString());
        return false;
    }

    QCryptographicHash hasher(QCryptographicHash::Sha256);
    const int block = 1024 * 1024;
    QByteArray buffer;
    while (!file.atEnd()) {
        buffer = file.read(block);
        if (buffer.isEmpty() && file.error() != QFile::NoError) {
            if (error)
                *error = QStringLiteral("读取文件失败：%1（%2）").arg(path, file.errorString());
            return false;
        }
        hasher.addData(buffer);
    }
    file.close();

    if (hash)
        *hash = QString::fromLatin1(hasher.result().toHex());
    return true;
}

bool resolveRemotePath(const QString &storeDir, const QString &requested, bool allowAny,
                       QString *resolved, QString *error)
{
    const QString path = requested.trimmed();
    if (path.isEmpty()) {
        if (error)
            *error = QStringLiteral("远端路径为空");
        return false;
    }

    if (allowAny) {
        if (resolved)
            *resolved = QFileInfo(path).absoluteFilePath();
        return true;
    }

    if (QDir::isAbsolutePath(path)) {
        if (error)
            *error = QStringLiteral("不允许绝对路径：%1（需在 store-dir 内使用相对路径）").arg(path);
        return false;
    }

    const QString cleaned = QDir::cleanPath(path);
    if (cleaned.contains(QStringLiteral(".."))) {
        if (error)
            *error = QStringLiteral("路径越界：%1").arg(path);
        return false;
    }

    const QDir root(storeDir);
    if (!root.exists() && error)
        *error = QStringLiteral("store-dir 不存在：%1").arg(storeDir);
    const QString full = root.absoluteFilePath(cleaned);
    const QString rootPath = root.absolutePath();
    if (!full.startsWith(rootPath + QLatin1Char('/')) && full != rootPath) {
        if (error)
            *error = QStringLiteral("路径越界：%1").arg(path);
        return false;
    }

    if (resolved)
        *resolved = full;
    return true;
}

bool ensureParentDir(const QString &path, QString *error)
{
    const QString dir = QFileInfo(path).absolutePath();
    if (dir.isEmpty())
        return true;
    if (!QDir().mkpath(dir)) {
        if (error)
            *error = QStringLiteral("无法创建目录：%1").arg(dir);
        return false;
    }
    return true;
}

bool removeIfExists(const QString &path, QString *error)
{
    if (!QFileInfo::exists(path))
        return true;
    QFile file(path);
    if (!file.remove()) {
        if (error)
            *error = QStringLiteral("无法删除文件：%1（%2）").arg(path, file.errorString());
        return false;
    }
    return true;
}

qint64 fileSize(const QString &path)
{
    const QFileInfo info(path);
    if (!info.exists() || !info.isFile())
        return -1;
    return info.size();
}

} // namespace FileService
