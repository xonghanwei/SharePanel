#include "filelockregistry.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFileInfo>
#include <QLockFile>
#include <QMutexLocker>

#include <utility>

FileLockRegistry::FileLockRegistry(const QString &lockDir, int staleSecs)
    : m_lockDir(QDir::cleanPath(lockDir)), m_staleSecs(qBound(0, staleSecs, 3600))
{
    if (m_lockDir.isEmpty())
        return;

    QDir dir;
    if (!dir.mkpath(m_lockDir)) {
        m_error = QStringLiteral("无法创建锁目录：%1").arg(m_lockDir);
        return;
    }
    m_ipc = true;
}

FileLockRegistry::Guard::Guard(FileLockRegistry *owner, const QString &key,
                               std::unique_ptr<QLockFile> fileLock)
    : m_owner(owner), m_key(key), m_fileLock(std::move(fileLock))
{
}

FileLockRegistry::Guard::~Guard()
{
    release();
}

FileLockRegistry::Guard::Guard(Guard &&other) noexcept
    : m_owner(other.m_owner),
      m_key(std::move(other.m_key)),
      m_fileLock(std::move(other.m_fileLock))
{
    other.m_owner = nullptr;
}

FileLockRegistry::Guard &FileLockRegistry::Guard::operator=(Guard &&other) noexcept
{
    if (this != &other) {
        release();
        m_owner = other.m_owner;
        m_key = std::move(other.m_key);
        m_fileLock = std::move(other.m_fileLock);
        other.m_owner = nullptr;
    }
    return *this;
}

void FileLockRegistry::Guard::release()
{
    if (!m_owner)
        return;
    // QLockFile 析构不会解锁，必须显式 unlock 才会删除锁文件。
    if (m_fileLock) {
        m_fileLock->unlock();
        m_fileLock.reset();
    }
    m_owner->unlock(m_key);
    m_owner = nullptr;
    m_key.clear();
}

FileLockRegistry::Guard FileLockRegistry::tryLock(const QString &path)
{
    const QString key = normalize(path);

    {
        QMutexLocker locker(&m_mutex);
        if (m_locked.contains(key))
            return Guard();
        m_locked.insert(key);
    }

    std::unique_ptr<QLockFile> fileLock;
    if (m_ipc) {
        fileLock.reset(new QLockFile(lockPathFor(key)));
        fileLock->setStaleLockTime(m_staleSecs * 1000);
        if (!fileLock->tryLock(0)) {
            fileLock.reset();
            QMutexLocker locker(&m_mutex);
            m_locked.remove(key);
            return Guard();
        }
    }

    return Guard(this, key, std::move(fileLock));
}

void FileLockRegistry::unlock(const QString &key)
{
    QMutexLocker locker(&m_mutex);
    m_locked.remove(key);
}

QString FileLockRegistry::normalize(const QString &path)
{
    QString key = QDir::cleanPath(QFileInfo(path).absoluteFilePath());
#ifdef Q_OS_WIN
    key = key.toLower();
#endif
    return key;
}

QString FileLockRegistry::lockPathFor(const QString &key) const
{
    // 路径可能很长或含非法文件名字符，用摘要做文件名最稳妥。
    const QByteArray digest =
        QCryptographicHash::hash(key.toUtf8(), QCryptographicHash::Sha256).toHex();
    return m_lockDir + QLatin1Char('/') + QString::fromLatin1(digest)
           + QStringLiteral(".lock");
}
