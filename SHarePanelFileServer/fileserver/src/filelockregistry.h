#pragma once

#include <QLockFile>
#include <QMutex>
#include <QSet>
#include <QString>

#include <memory>

/**
 * 目标文件写锁：同一最终路径同一时刻只允许一个会话写入。
 *
 * 两层互斥：
 * 1) 进程内 QSet 去重，同进程不同线程竞争时快速失败；
 * 2) 传入 lockDir 时叠加 QLockFile，实现跨进程互斥（多实例共享 store-dir）。
 *
 * 读操作不参与加锁（最终文件只在提交瞬间被原子替换）。
 */
class FileLockRegistry
{
public:
    class Guard
    {
    public:
        Guard() = default;
        ~Guard();

        Guard(const Guard &) = delete;
        Guard &operator=(const Guard &) = delete;
        Guard(Guard &&other) noexcept;
        Guard &operator=(Guard &&other) noexcept;

        bool isLocked() const { return m_owner != nullptr; }
        void release();

    private:
        friend class FileLockRegistry;
        Guard(FileLockRegistry *owner, const QString &key, std::unique_ptr<QLockFile> fileLock);

        FileLockRegistry *m_owner = nullptr;
        QString m_key;
        std::unique_ptr<QLockFile> m_fileLock;
    };

    /**
     * @param lockDir     跨进程锁目录；为空表示只做进程内互斥
     * @param staleSecs   锁过期判定秒数（0 表示不自动接管）；仅影响 QLockFile
     */
    explicit FileLockRegistry(const QString &lockDir = QString(), int staleSecs = 30);

    Guard tryLock(const QString &path);

    /** 规范化：绝对路径 + cleanPath；Windows 下统一小写 */
    static QString normalize(const QString &path);

    bool ipcEnabled() const { return m_ipc; }
    QString lockDir() const { return m_lockDir; }
    QString errorText() const { return m_error; }
    int staleSecs() const { return m_staleSecs; }

private:
    friend class Guard;
    void unlock(const QString &key);
    QString lockPathFor(const QString &key) const;

    QMutex m_mutex;
    QSet<QString> m_locked;

    QString m_lockDir;
    QString m_error;
    int m_staleSecs = 30;
    bool m_ipc = false;
};
