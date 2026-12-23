#include "quotastate.h"

#include <QDir>
#include <QDirIterator>
#include <QFileInfo>
#include <QMutexLocker>
#include <QStringList>

namespace {

bool isTempName(const QString &name)
{
    return name.endsWith(QLatin1String(".part")) || name.endsWith(QLatin1String(".part.meta"));
}

/** 跨进程锁文件不属于业务数据，不计入配额占用 */
bool isLockArtifact(const QString &path)
{
    return QDir::fromNativeSeparators(path).contains(QLatin1String("/.locks/"));
}

bool matches(const QString &relDir, const QString &relPath)
{
    if (relDir == QLatin1String("."))
        return true;
    return relPath == relDir || relPath.startsWith(relDir + QLatin1Char('/'));
}

QString formatBytes(qint64 bytes)
{
    if (bytes < 1024)
        return QStringLiteral("%1 B").arg(bytes);
    if (bytes < 1024LL * 1024)
        return QStringLiteral("%1 KB").arg(QString::number(bytes / 1024.0, 'f', 1));
    if (bytes < 1024LL * 1024 * 1024)
        return QStringLiteral("%1 MB").arg(QString::number(bytes / 1048576.0, 'f', 1));
    return QStringLiteral("%1 GB").arg(QString::number(bytes / 1073741824.0, 'f', 1));
}

} // namespace

QString normalizeRelPath(QString path)
{
    path.replace(QLatin1Char('\\'), QLatin1Char('/'));
    while (path.startsWith(QLatin1String("./")))
        path.remove(0, 2);
    while (path.endsWith(QLatin1Char('/')))
        path.chop(1);
    if (path.isEmpty())
        return QStringLiteral(".");
    return path;
}

bool parseQuotaDirSpec(const QString &spec, QuotaRule *rule, QString *error)
{
    const int eq = spec.lastIndexOf(QLatin1Char('='));
    if (eq <= 0 || eq == spec.size() - 1) {
        if (error)
            *error = QStringLiteral("--quota-dir 需要 <dir>=<bytes> 形式：%1").arg(spec);
        return false;
    }

    const QString dir = normalizeRelPath(spec.left(eq).trimmed());
    if (dir != QLatin1String(".")
        && (QDir::isAbsolutePath(dir) || dir == QLatin1String("..")
            || dir.startsWith(QLatin1String("../")) || dir.contains(QLatin1String("/../"))
            || dir.endsWith(QLatin1String("/..")))) {
        if (error)
            *error = QStringLiteral("--quota-dir 必须是 store-dir 内的相对目录：%1").arg(spec);
        return false;
    }

    bool ok = false;
    const qint64 bytes = spec.mid(eq + 1).trimmed().toLongLong(&ok);
    if (!ok || bytes <= 0) {
        if (error)
            *error = QStringLiteral("--quota-dir 的字节上限必须为正整数：%1").arg(spec);
        return false;
    }

    rule->relDir = dir;
    rule->bytes = bytes;
    return true;
}

QuotaState::QuotaState(const QString &storeDir, qint64 globalLimit, const QVector<QuotaRule> &rules)
    : m_storeDir(QDir(storeDir).absolutePath()),
      m_globalLimit(globalLimit > 0 ? globalLimit : 0),
      m_rules(rules)
{
    m_used.fill(0, m_rules.size());
    if (enabled())
        recalibrate();
}

bool QuotaState::enabled() const
{
    return m_globalLimit > 0 || !m_rules.isEmpty();
}

void QuotaState::recalibrate()
{
    if (!enabled())
        return;

    qint64 total = 0;
    QVector<qint64> used;
    used.fill(0, m_rules.size());

    QDirIterator it(m_storeDir, QDir::Files | QDir::Hidden | QDir::System,
                    QDirIterator::Subdirectories);
    while (it.hasNext()) {
        it.next();
        if (isTempName(it.fileName()) || isLockArtifact(it.filePath()))
            continue;
        const qint64 size = it.fileInfo().size();
        total += size;
        const QString rel = normalizeRelPath(QDir(m_storeDir).relativeFilePath(it.filePath()));
        for (int i = 0; i < m_rules.size(); ++i) {
            if (matches(m_rules[i].relDir, rel))
                used[i] += size;
        }
    }

    QMutexLocker locker(&m_mutex);
    m_usedTotal = total;
    m_used = used;
}

bool QuotaState::check(const QString &relPath, qint64 expectedSize, qint64 replacedBytes,
                       QString *scope, QString *message) const
{
    if (!enabled())
        return true;

    const QString rel = normalizeRelPath(relPath);
    QMutexLocker locker(&m_mutex);

    if (m_globalLimit > 0) {
        const qint64 projected = m_usedTotal - replacedBytes + expectedSize;
        if (projected > m_globalLimit) {
            if (scope)
                *scope = QStringLiteral("global");
            if (message) {
                *message = QStringLiteral("配额不足：本次需要 %1，已占用 %2，全局上限 %3")
                               .arg(formatBytes(expectedSize),
                                    formatBytes(m_usedTotal - replacedBytes),
                                    formatBytes(m_globalLimit));
            }
            return false;
        }
    }

    for (int i = 0; i < m_rules.size(); ++i) {
        if (!matches(m_rules[i].relDir, rel))
            continue;
        const qint64 projected = m_used[i] - replacedBytes + expectedSize;
        if (projected > m_rules[i].bytes) {
            if (scope)
                *scope = m_rules[i].relDir;
            if (message) {
                *message = QStringLiteral("目录配额不足：%1 本次需要 %2，已占用 %3，上限 %4")
                               .arg(m_rules[i].relDir == QLatin1String(".")
                                        ? QStringLiteral("(根目录)")
                                        : m_rules[i].relDir,
                                    formatBytes(expectedSize),
                                    formatBytes(m_used[i] - replacedBytes),
                                    formatBytes(m_rules[i].bytes));
            }
            return false;
        }
    }

    return true;
}

void QuotaState::commit(const QString &relPath, qint64 expectedSize, qint64 replacedBytes)
{
    if (!enabled())
        return;

    const QString rel = normalizeRelPath(relPath);
    const qint64 delta = expectedSize - replacedBytes;
    QMutexLocker locker(&m_mutex);
    m_usedTotal += delta;
    for (int i = 0; i < m_rules.size(); ++i) {
        if (matches(m_rules[i].relDir, rel))
            m_used[i] += delta;
    }
}

qint64 QuotaState::usedTotal() const
{
    QMutexLocker locker(&m_mutex);
    return m_usedTotal;
}

QString QuotaState::describeRules() const
{
    QStringList parts;
    for (const QuotaRule &rule : m_rules) {
        parts << QStringLiteral("%1 ≤ %2")
                     .arg(rule.relDir == QLatin1String(".") ? QStringLiteral("(根目录)")
                                                            : rule.relDir,
                          formatBytes(rule.bytes));
    }
    return parts.join(QStringLiteral("；"));
}
