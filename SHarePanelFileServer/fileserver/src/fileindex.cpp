#include "fileindex.h"

#include <QDir>
#include <QDirIterator>
#include <QFileInfo>
#include <QMutexLocker>

#include <utility>

namespace {

bool isTempName(const QString &name)
{
    return name.endsWith(QLatin1String(".part")) || name.endsWith(QLatin1String(".part.meta"));
}

/** 跨进程锁文件所在的 <store-dir>/.locks 目录不参与索引与清单 */
bool isLockArtifact(const QString &path)
{
    return QDir::fromNativeSeparators(path).contains(QLatin1String("/.locks/"));
}

} // namespace

FileIndex::FileIndex(QString rootDir)
    : m_rootDir(std::move(rootDir))
{
}

QString FileIndex::rootDir() const
{
    return m_rootDir;
}

QString FileIndex::normalize(const QString &path)
{
    QString key = QDir::cleanPath(QFileInfo(path).absoluteFilePath());
#ifdef Q_OS_WIN
    key = key.toLower();
#endif
    return key;
}

int FileIndex::scan()
{
    QSet<QString> found;
    qint64 total = 0;
    QDirIterator it(m_rootDir, QDir::Files | QDir::Hidden | QDir::System,
                    QDirIterator::Subdirectories);
    while (it.hasNext()) {
        it.next();
        if (isTempName(it.fileName()) || isLockArtifact(it.filePath()))
            continue;
        found.insert(normalize(it.filePath()));
        total += it.fileInfo().size();
    }

    QMutexLocker locker(&m_mutex);
    m_paths = found;
    m_totalBytes = total;
    return m_paths.size();
}

int FileIndex::size() const
{
    QMutexLocker locker(&m_mutex);
    return m_paths.size();
}

qint64 FileIndex::totalBytes() const
{
    QMutexLocker locker(&m_mutex);
    return m_totalBytes;
}

bool FileIndex::containsFile(const QString &path) const
{
    const QString key = normalize(path);
    {
        QMutexLocker locker(&m_mutex);
        if (!m_paths.contains(key))
            return false;
    }
    if (QFileInfo::exists(key))
        return true;

    // 文件已被外部删除：清理过期条目，让本次拉取走正常流程。
    QMutexLocker locker(&m_mutex);
    m_paths.remove(key);
    return false;
}

void FileIndex::add(const QString &path)
{
    const QString key = normalize(path);
    QMutexLocker locker(&m_mutex);
    m_paths.insert(key);
}

void FileIndex::remove(const QString &path)
{
    const QString key = normalize(path);
    QMutexLocker locker(&m_mutex);
    m_paths.remove(key);
}
