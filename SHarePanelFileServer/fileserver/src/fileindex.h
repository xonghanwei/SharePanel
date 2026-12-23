#pragma once

#include <QMutex>
#include <QSet>
#include <QString>

/**
 * 进程内文件索引。
 *
 * 启动时扫描 store-dir 下的全部文件建立列表；之后每完成一次拉取就追加目标路径。
 * 拉取任务在传输前先查询索引：命中且文件仍存在则直接跳过，避免重复下载。
 * 所有读写都加锁，可被出站线程与入站线程并发访问。
 */
class FileIndex
{
public:
    explicit FileIndex(QString rootDir);

    QString rootDir() const;

    /** 全量扫描并重建索引，返回收录的文件数（跳过 .part / .part.meta） */
    int scan();

    int size() const;

    /** 最近一次 scan() 统计的已收录文件总字节数（跳过 .part） */
    qint64 totalBytes() const;

    /** 规范化后的绝对路径键（Windows 下小写） */
    static QString normalize(const QString &path);

    /** 索引命中且磁盘上仍存在；已删除的过期条目会被清理 */
    bool containsFile(const QString &path) const;

    void add(const QString &path);
    void remove(const QString &path);

private:
    const QString m_rootDir;
    mutable QMutex m_mutex;
    mutable QSet<QString> m_paths; // containsFile() 会顺手清理过期条目
    qint64 m_totalBytes = 0;
};
