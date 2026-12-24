#include "SharedFileStore.h"

#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>

namespace syncplayer::manager {

SharedFileStore::SharedFileStore(QString root)
    : root_(QDir::cleanPath(std::move(root)))
{
}

bool SharedFileStore::ensure(QString* error) const
{
    if (QDir().mkpath(root_)) {
        return true;
    }
    if (error != nullptr) {
        *error = QStringLiteral("无法创建共享目录: %1").arg(root_);
    }
    return false;
}

QString SharedFileStore::resolve(const QString& relative, QString* error) const
{
    QString clean = relative;
    clean.replace(QLatin1Char('\\'), QLatin1Char('/'));
    if (clean.startsWith(QLatin1Char('/')) || QDir::isAbsolutePath(clean)) {
        if (error != nullptr) {
            *error = QStringLiteral("不允许绝对路径");
        }
        return {};
    }
    clean = QDir::cleanPath(clean);
    if (clean == QLatin1String(".") || clean.isEmpty()) {
        return root_;
    }
    if (clean == QLatin1String("..") || clean.startsWith(QLatin1String("../"))) {
        if (error != nullptr) {
            *error = QStringLiteral("路径越界");
        }
        return {};
    }
    return QDir(root_).filePath(clean);
}

QJsonObject SharedFileStore::list() const
{
    QJsonArray files;
    QDirIterator it(root_, QDir::Files, QDirIterator::Subdirectories);
    int count = 0;
    while (it.hasNext() && count < 5000) {
        it.next();
        const QFileInfo info = it.fileInfo();
        QString relative = QDir(root_).relativeFilePath(info.absoluteFilePath());
        relative.replace(QLatin1Char('\\'), QLatin1Char('/'));
        QJsonObject object;
        object.insert(QStringLiteral("path"), relative);
        object.insert(QStringLiteral("sizeBytes"), static_cast<double>(info.size()));
        object.insert(QStringLiteral("modifiedMs"),
                      static_cast<double>(info.lastModified().toMSecsSinceEpoch()));
        files.append(object);
        ++count;
    }
    QJsonObject root;
    root.insert(QStringLiteral("root"), root_);
    root.insert(QStringLiteral("files"), files);
    return root;
}

QString SharedFileStore::importFile(const QString& sourcePath, QString* error) const
{
    const QFileInfo source(sourcePath);
    if (!source.isFile()) {
        if (error != nullptr) {
            *error = QStringLiteral("文件不存在: %1").arg(sourcePath);
        }
        return {};
    }
    if (!ensure(error)) {
        return {};
    }
    const QString sourceAbsolute = source.absoluteFilePath();
    if (sourceAbsolute.startsWith(root_ + QLatin1Char('/'))) {
        return QDir(root_).relativeFilePath(sourceAbsolute);
    }
    QString target = QDir(root_).filePath(source.fileName());
    if (QFileInfo::exists(target)) {
        const QString base = source.completeBaseName();
        const QString suffix = source.suffix();
        for (int index = 1; index < 1000; ++index) {
            const QString name = suffix.isEmpty()
                ? QStringLiteral("%1 (%2)").arg(base).arg(index)
                : QStringLiteral("%1 (%2).%3").arg(base).arg(index).arg(suffix);
            target = QDir(root_).filePath(name);
            if (!QFileInfo::exists(target)) {
                break;
            }
        }
    }
    if (!QFile::copy(sourceAbsolute, target)) {
        if (error != nullptr) {
            *error = QStringLiteral("复制文件失败");
        }
        return {};
    }
    QString relative = QDir(root_).relativeFilePath(target);
    relative.replace(QLatin1Char('\\'), QLatin1Char('/'));
    return relative;
}

bool SharedFileStore::writeChunk(const QString& relative, qint64 offset,
                                 const QByteArray& data, QString* error) const
{
    const QString path = resolve(relative, error);
    if (path.isEmpty()) {
        return false;
    }
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    if (!file.open(QIODevice::ReadWrite)) {
        if (error != nullptr) {
            *error = QStringLiteral("无法写入文件: %1").arg(path);
        }
        return false;
    }
    if (offset == 0) {
        file.resize(0);
    }
    if (!file.seek(offset)) {
        if (error != nullptr) {
            *error = QStringLiteral("定位写入位置失败");
        }
        return false;
    }
    if (file.write(data) != data.size()) {
        if (error != nullptr) {
            *error = QStringLiteral("写入文件失败");
        }
        return false;
    }
    file.flush();
    return true;
}

QByteArray SharedFileStore::readChunk(const QString& relative, qint64 offset, int length,
                                      QString* error) const
{
    const QString path = resolve(relative, error);
    if (path.isEmpty()) {
        return {};
    }
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        if (error != nullptr) {
            *error = QStringLiteral("文件不存在: %1").arg(relative);
        }
        return {};
    }
    if (offset < 0 || offset > file.size()) {
        if (error != nullptr) {
            *error = QStringLiteral("读取偏移越界");
        }
        return {};
    }
    if (!file.seek(offset)) {
        if (error != nullptr) {
            *error = QStringLiteral("定位读取位置失败");
        }
        return {};
    }
    const int want = length <= 0 ? 512 * 1024 : length;
    return file.read(want);
}

bool SharedFileStore::remove(const QString& relative, QString* error) const
{
    const QString path = resolve(relative, error);
    if (path.isEmpty()) {
        return false;
    }
    if (!QFileInfo::exists(path)) {
        if (error != nullptr) {
            *error = QStringLiteral("文件不存在");
        }
        return false;
    }
    return QFile::remove(path);
}

} // namespace syncplayer::manager
