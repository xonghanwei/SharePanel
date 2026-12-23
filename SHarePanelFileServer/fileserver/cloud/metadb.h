#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QMutex>
#include <QString>
#include <QStringList>
#include <QVector>

/** 云端节点登记信息 */
struct CloudNode {
    QString sn;
    QString name;
    QString tokenId;
    QString token; // 挑战应答需要明文令牌，文件权限 0600
    bool enabled = true;
    qint64 createdAt = 0;
    qint64 lastEpoch = 0;
};

/** 暂存对象元数据（分片文件与元数据分开存） */
struct SpoolObject {
    QString objectId;
    QString targetSn;
    QString fromSn;
    QString path;
    qint64 size = 0;
    QString sha256;
    qint64 blockSize = 0;
    QString blocks; // 位图十六进制，长度 = ceil(size/blockSize) 个字符（'0'/'1'）
    qint64 createdAt = 0;
    qint64 expiresAt = 0;
    bool committed = false;

    bool hasBlock(int index) const
    {
        return index >= 0 && index < blocks.size() && blocks.at(index) == QLatin1Char('1');
    }
    int blockCount() const
    {
        if (blockSize <= 0)
            return 0;
        return static_cast<int>((size + blockSize - 1) / blockSize);
    }
    QJsonObject toJson() const;
    static SpoolObject fromJson(const QJsonObject &object);
};

/**
 * 云端元数据存储：单个 JSON 文件 + QSaveFile 原子落盘。
 * 规模预期为数百节点、数千暂存对象，单进程访问，无需数据库。
 */
class MetaDb
{
public:
    bool open(const QString &dataDir, QString *error);
    QString path() const { return m_path; }

    /* ---- 节点与令牌 ---- */
    bool addNode(const QString &sn, const QString &name, QString *token, QString *tokenId,
                 QString *error);
    bool rotateToken(const QString &sn, QString *token, QString *tokenId, QString *error);
    bool removeNode(const QString &sn);
    bool setEnabled(const QString &sn, bool enabled);
    bool hasNode(const QString &sn) const;
    CloudNode node(const QString &sn) const;
    /** 校验令牌（tokenId 可空，为空时只按 sn 校验令牌本体） */
    bool verifyToken(const QString &sn, const QString &tokenId, const QString &token) const;
    QJsonArray nodeList() const;
    qint64 nodeEpoch(const QString &sn) const;
    void setNodeEpoch(const QString &sn, qint64 epoch);

    /* ---- 访问控制 ---- */
    bool setAcl(const QString &from, const QString &to, const QStringList &ops);
    bool aclAllows(const QString &from, const QString &to, const QString &op) const;
    QJsonArray aclList() const;
    void setAllowAll(bool allow) { m_allowAll = allow; }
    bool allowAll() const { return m_allowAll; }

    /* ---- 暂存对象 ---- */
    bool upsertObject(const SpoolObject &object, QString *error);
    bool removeObject(const QString &objectId, QString *error);
    SpoolObject object(const QString &objectId) const;
    QVector<SpoolObject> objectsFor(const QString &targetSn) const;
    QVector<SpoolObject> allObjects() const;
    QVector<SpoolObject> expiredObjects(qint64 nowMs) const;
    qint64 bytesFor(const QString &targetSn) const;
    int objectCountFor(const QString &targetSn) const;

private:
    bool load(QString *error);
    bool saveLocked(QString *error);

    mutable QMutex m_mutex;
    QString m_path;
    QVector<CloudNode> m_nodes;
    QVector<SpoolObject> m_objects;
    QVector<QJsonObject> m_acl; // {from,to,ops[]}
    bool m_allowAll = false;
    QString m_salt; // 令牌派生用（仅用于日志脱敏，不参与校验）
};
