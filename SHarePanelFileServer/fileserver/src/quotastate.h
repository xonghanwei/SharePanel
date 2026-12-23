#pragma once

#include <QMutex>
#include <QString>
#include <QVector>

/** 单条目录配额规则：relDir 相对 store-dir，"." 表示根目录 */
struct QuotaRule {
    QString relDir;
    qint64 bytes = 0;
};

/**
 * 配额状态（线程安全）：
 *   全局上限（--quota）与按目录上限（--quota-dir）共用一份占用统计；
 *   启动时扫描 store-dir 初始化，运行期间由入站提交即时更新，
 *   也可由 --quota-refresh 周期重扫校准（覆盖外部进程写入/删除）。
 */
class QuotaState
{
public:
    QuotaState(const QString &storeDir, qint64 globalLimit, const QVector<QuotaRule> &rules);

    bool enabled() const;
    /** 重扫 store-dir，按磁盘实际占用覆盖内存计数 */
    void recalibrate();

    /**
     * 写入预检：projected = 已占用 - 被覆盖字节 + 本次完整大小。
     * 返回 false 时 scope/message 描述第一个触发的上限。
     */
    bool check(const QString &relPath, qint64 expectedSize, qint64 replacedBytes,
               QString *scope, QString *message) const;

    /** 提交成功后更新占用（expectedSize - replacedBytes） */
    void commit(const QString &relPath, qint64 expectedSize, qint64 replacedBytes);

    qint64 usedTotal() const;
    qint64 globalLimit() const { return m_globalLimit; }
    const QVector<QuotaRule> &rules() const { return m_rules; }
    QString describeRules() const;

private:
    mutable QMutex m_mutex;
    QString m_storeDir;
    qint64 m_globalLimit = 0;
    QVector<QuotaRule> m_rules;
    qint64 m_usedTotal = 0;
    QVector<qint64> m_used;
};

/** 规范化相对目录：统一 '/'、去掉 "./" 与前导/尾随 '/'；空串视为 "." */
QString normalizeRelPath(QString path);

/** 解析 --quota-dir <dir>=<bytes>；非法时返回 false 并给出 error */
bool parseQuotaDirSpec(const QString &spec, QuotaRule *rule, QString *error);
