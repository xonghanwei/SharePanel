#pragma once

#include <QMutex>
#include <QJsonObject>
#include <QString>
#include <QStringList>
#include <QVector>

class QDateTime;

/** Web 控制台可访问的一个根目录 */
struct WebRoot {
    QString path;
    QString label;
};

/**
 * 节点配置（线程安全）：
 *   - SN：节点唯一身份标识，创建时自动生成（FS-yyyyMMdd-XXXXXX），生成后不可修改；
 *   - 节点 ID / 名称：用于广播发现与在线列表，名称可在网页上实时修改；
 *   - roots：Web 控制台可浏览/读写的多个根目录，可切换当前目录；
 *   - seeds：跨网段发现用的种子节点（host 或 host:discoveryPort）。
 *
 * 持久化在 <storeDir>/.fileserver/node.json，随进程重启保留。
 */
class NodeConfig
{
public:
    NodeConfig();

    bool load(const QString &storeDir, const QString &defaultName, QString *error = nullptr);
    bool save() const;

    /** 节点唯一标识：FS-YYYYMMDD-XXXXXX；缺失或格式非法时 load() 会自动补全并落盘 */
    QString sn() const;
    static QString generateSn(const QDateTime &now);
    static bool isValidSn(const QString &sn);

    QString nodeId() const;
    QString nodeName() const;
    /** 过滤名称里的非法字符（路径分隔符、控制字符等）并压缩连续空白 */
    static QString sanitizeNodeName(const QString &raw);
    /**
     * 修改节点名称：清洗 -> 校验（非空、≤32 字符、与其它节点不重名）-> 立即落盘。
     * takenNames 为其它节点正在使用的名称（重复校验用，大小写不敏感）。
     */
    bool setNodeName(const QString &raw, const QStringList &takenNames, QString *error,
                     QString *normalized = nullptr);
    QVector<WebRoot> roots() const;
    int activeRoot() const;
    QStringList seeds() const;
    QString configPath() const;

    /** 首次加入集群的时间（毫秒时间戳）；缺失时 load() 自动补全，用于种子替换的接替顺序 */
    qint64 joinedAt() const;
    /** 种子列表版本号：每次替换 +1，集群内同步时版本大者生效（避免脑裂） */
    qint64 seedVersion() const;
    /** 最近一次写入种子列表的节点 SN；版本相同时按 SN 字典序仲裁 */
    QString seedUpdatedBy() const;
    /**
     * 原子替换种子列表（先落盘再返回，落盘失败不改内存）：
     *   - 只有 version 大于当前版本（overwriteEqual 时允许等于）才生效，防止并发覆盖；
     *   - bySn 记录发起本次替换的节点 SN，便于追溯与版本相同的仲裁。
     */
    bool setSeeds(const QStringList &seeds, qint64 version, const QString &bySn, QString *error,
                  bool overwriteEqual = false);

    /** 云服务器连接配置（tcp/mqtt 两套独立配置的 JSON 快照） */
    QJsonObject cloudSettings() const;
    /**
     * 保存云服务器连接配置：先读盘合并再原子写回，避免与其它字段的并发写互相覆盖。
     * 数据非法（非对象/写入失败）时返回 false 且不改内存。
     */
    bool setCloudSettings(const QJsonObject &cloud, QString *error);

    bool setActiveRoot(int index, QString *error);
    bool addRoot(const QString &path, const QString &label, QString *error);
    bool removeRoot(int index, QString *error);
    bool addSeed(const QString &spec);
    bool removeSeed(const QString &spec);

    /** 把「根索引 + 相对路径」解析成绝对路径；越界或不存在时返回 false */
    bool resolve(int rootIndex, const QString &relative, QString *absolute, QString *error) const;
    /** 与 resolve 相同，但允许目标尚不存在（用于新建/上传） */
    bool resolveForWrite(int rootIndex, const QString &relative, QString *absolute,
                         QString *error) const;

private:
    void ensureDefaults(const QString &storeDir, const QString &defaultName);
    /** save() 的实现体：调用方必须已持有 m_mutex（load 内部复用，避免重入死锁） */
    bool saveLocked() const;
    bool resolveLocked(int rootIndex, const QString &relative, bool allowMissing, QString *absolute,
                       QString *error) const;

    mutable QMutex m_mutex;
    QString m_storeDir;
    QString m_configPath;
    QString m_sn;
    QString m_id;
    QString m_name;
    QVector<WebRoot> m_roots;
    int m_active = 0;
    QStringList m_seeds;
    qint64 m_joinedAt = 0;
    qint64 m_seedVersion = 0;
    QString m_seedUpdatedBy;
    QJsonObject m_cloud; ///< node.json 的 cloud 子对象（TCP/MQTT 连接配置）
};
