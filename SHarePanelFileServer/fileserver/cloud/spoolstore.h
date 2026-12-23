#pragma once

#include <QByteArray>
#include <QString>
#include <QVector>

#include "cloudconfig.h"
#include "metadb.h"

/**
 * 离线暂存（spool）落盘层：
 *   - 一个对象 = 一个 <objectId>.part 分片文件 + MetaDb 中的元数据（含块位图）
 *   - 支持断点续传：同一 (target, from, path, size, sha256) 幂等返回原对象与位图
 *   - commit 时整文件 SHA-256 校验，通过后才对目标节点可见
 *   - TTL 到期或主动删除时同时清理文件与元数据
 */
class SpoolStore
{
public:
    SpoolStore(const CloudConfig &config, MetaDb *db);

    bool open(QString *error);
    QString dir() const { return m_dir; }

    /**
     * 申请上传：命中可续传对象时直接返回它（resumable=true）。
     * 失败原因可能是配额不足（no_space）。
     */
    SpoolObject beginUpload(const QString &fromSn, const QString &targetSn, const QString &path,
                            qint64 size, const QString &sha256, qint64 blockSize,
                            bool *resumable, QString *error);

    bool writeBlock(const QString &objectId, int block, qint64 offset, const QByteArray &data,
                    const QString &crcHex, QString *error);

    /** 校验业务：所有块到齐 + 整文件 SHA-256 匹配 */
    bool commit(const QString &objectId, QString *error);

    bool remove(const QString &objectId, QString *error);

    /** 读取一个块；失败时返回空并写 error */
    QByteArray readBlock(const QString &objectId, int block, QString *error);

    /** 清理过期对象，返回清理数量 */
    int purgeExpired();

    int objectCount() const;
    qint64 totalBytes() const;
    qint64 bytesFor(const QString &targetSn) const;

    QString objectFilePath(const QString &objectId) const;

private:
    bool checkQuota(const SpoolObject &object, QString *error) const;
    QString sha256OfFile(const QString &path, QString *error) const;

    CloudConfig m_config;
    MetaDb *m_db = nullptr;
    QString m_dir;
};
