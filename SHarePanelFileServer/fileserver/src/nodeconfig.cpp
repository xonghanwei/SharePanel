#include "nodeconfig.h"

#include "fileservice.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QSaveFile>
#include <QUuid>

namespace {

/** SN 允许的字符集：去掉易混淆的 0/O/1/I，降低人工抄写错误 */
const char kSnAlphabet[] = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";
constexpr int kSnRandomLen = 6;
constexpr int kNameMaxLen = 32;

QString normalizedPath(const QString &raw)
{
    QString path = raw.trimmed();
    if (path.isEmpty())
        return path;
    QFileInfo info(path);
    const QString canonical = info.canonicalFilePath();
    if (!canonical.isEmpty())
        return QDir::fromNativeSeparators(canonical);
    return QDir::fromNativeSeparators(QDir::cleanPath(path));
}

} // namespace

NodeConfig::NodeConfig() = default;

QString NodeConfig::generateSn(const QDateTime &now)
{
    QString random;
    random.reserve(kSnRandomLen);
    for (int i = 0; i < kSnRandomLen; ++i) {
        const int index = static_cast<int>(QRandomGenerator::global()->bounded(
            static_cast<int>(sizeof(kSnAlphabet) - 1)));
        random.append(QLatin1Char(kSnAlphabet[index]));
    }
    const QDateTime stamp = now.isValid() ? now : QDateTime::currentDateTime();
    return QStringLiteral("FS-%1-%2")
        .arg(stamp.toString(QStringLiteral("yyyyMMdd")), random);
}

bool NodeConfig::isValidSn(const QString &sn)
{
    static const QRegularExpression pattern(
        QStringLiteral("^FS-\\d{8}-[A-Z0-9]{6}$"));
    return pattern.match(sn.trimmed()).hasMatch();
}

QString NodeConfig::sanitizeNodeName(const QString &raw)
{
    QString name = raw;
    // 去控制字符与文件系统非法字符
    name.remove(QRegularExpression(QStringLiteral("[\\x00-\\x1F\\x7F\\\\/:*?\"<>|]")));
    // 压缩连续空白并去首尾空白
    name = name.simplified();
    if (name.size() > kNameMaxLen)
        name = name.left(kNameMaxLen);
    return name;
}

bool NodeConfig::setNodeName(const QString &raw, const QStringList &takenNames, QString *error,
                             QString *normalized)
{
    const QString name = sanitizeNodeName(raw);
    if (normalized)
        *normalized = name;
    if (name.isEmpty()) {
        if (error)
            *error = QStringLiteral("节点名称不能为空（非法字符会被自动过滤）");
        return false;
    }
    for (const QString &taken : takenNames) {
        if (!taken.isEmpty() && taken.compare(name, Qt::CaseInsensitive) == 0) {
            if (error)
                *error = QStringLiteral("节点名称「%1」已被其它终端占用").arg(name);
            return false;
        }
    }

    {
        QMutexLocker locker(&m_mutex);
        m_name = name;
    }
    return save();
}

void NodeConfig::ensureDefaults(const QString &storeDir, const QString &defaultName)
{
    if (m_id.isEmpty())
        m_id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    if (m_sn.isEmpty() || !isValidSn(m_sn)) {
        // 新建节点，或历史 node.json 没有 SN：自动生成并补全（生成后不再改变）
        m_sn = generateSn(QDateTime::currentDateTime());
    }
    if (m_name.isEmpty()) {
        const QString fallback =
            defaultName.isEmpty() ? QStringLiteral("FileServer") : defaultName;
        m_name = sanitizeNodeName(fallback);
        if (m_name.isEmpty())
            m_name = QStringLiteral("FileServer");
    }
    if (m_roots.isEmpty())
        m_roots.append(WebRoot{QDir::fromNativeSeparators(storeDir), QStringLiteral("工作目录")});
    if (m_active < 0 || m_active >= m_roots.size())
        m_active = 0;
    if (m_joinedAt <= 0)
        m_joinedAt = QDateTime::currentMSecsSinceEpoch();
}

bool NodeConfig::load(const QString &storeDir, const QString &defaultName, QString *error)
{
    QMutexLocker locker(&m_mutex);
    m_storeDir = QDir::fromNativeSeparators(storeDir);
    const QString dir = m_storeDir + QStringLiteral("/.fileserver");
    if (!QDir().mkpath(dir)) {
        if (error)
            *error = QStringLiteral("无法创建配置目录：%1").arg(dir);
        return false;
    }
    m_configPath = dir + QStringLiteral("/node.json");

    QFile file(m_configPath);
    if (file.open(QIODevice::ReadOnly)) {
        const QJsonObject object = QJsonDocument::fromJson(file.readAll()).object();
        file.close();
        m_id = object.value(QStringLiteral("id")).toString();
        m_sn = object.value(QStringLiteral("sn")).toString().trimmed();
        m_name = object.value(QStringLiteral("name")).toString();
        m_active = object.value(QStringLiteral("activeRoot")).toInt(0);
        m_joinedAt = static_cast<qint64>(object.value(QStringLiteral("joinedAt")).toDouble());
        m_seedVersion = static_cast<qint64>(object.value(QStringLiteral("seedVersion")).toDouble());
        m_seedUpdatedBy = object.value(QStringLiteral("seedUpdatedBy")).toString();
        m_seeds.clear();
        const QJsonArray seeds = object.value(QStringLiteral("seeds")).toArray();
        for (const QJsonValue &value : seeds) {
            const QString seed = value.toString().trimmed();
            if (!seed.isEmpty() && !m_seeds.contains(seed))
                m_seeds.append(seed);
        }
        m_roots.clear();
        const QJsonArray roots = object.value(QStringLiteral("roots")).toArray();
        for (const QJsonValue &value : roots) {
            const QJsonObject entry = value.toObject();
            const QString path = normalizedPath(entry.value(QStringLiteral("path")).toString());
            if (path.isEmpty())
                continue;
            m_roots.append(WebRoot{path, entry.value(QStringLiteral("label")).toString()});
        }
        m_cloud = object.value(QStringLiteral("cloud")).toObject();
    }

    ensureDefaults(m_storeDir, defaultName);
    return saveLocked();
}

bool NodeConfig::save() const
{
    QMutexLocker locker(&m_mutex);
    return saveLocked();
}

bool NodeConfig::saveLocked() const
{
    if (m_configPath.isEmpty())
        return false;

    QJsonArray roots;
    for (const WebRoot &root : m_roots) {
        QJsonObject entry;
        entry.insert(QStringLiteral("path"), root.path);
        entry.insert(QStringLiteral("label"), root.label);
        roots.append(entry);
    }
    QJsonArray seeds;
    for (const QString &seed : m_seeds)
        seeds.append(seed);

    QJsonObject object;
    object.insert(QStringLiteral("sn"), m_sn);
    object.insert(QStringLiteral("id"), m_id);
    object.insert(QStringLiteral("name"), m_name);
    object.insert(QStringLiteral("activeRoot"), m_active);
    object.insert(QStringLiteral("roots"), roots);
    object.insert(QStringLiteral("seeds"), seeds);
    object.insert(QStringLiteral("joinedAt"), static_cast<double>(m_joinedAt));
    object.insert(QStringLiteral("seedVersion"), static_cast<double>(m_seedVersion));
    if (!m_seedUpdatedBy.isEmpty())
        object.insert(QStringLiteral("seedUpdatedBy"), m_seedUpdatedBy);
    if (!m_cloud.isEmpty())
        object.insert(QStringLiteral("cloud"), m_cloud);

    QSaveFile file(m_configPath);
    if (!file.open(QIODevice::WriteOnly))
        return false;
    file.write(QJsonDocument(object).toJson(QJsonDocument::Indented));
    return file.commit();
}

QString NodeConfig::sn() const
{
    QMutexLocker locker(&m_mutex);
    return m_sn;
}

QString NodeConfig::nodeId() const
{
    QMutexLocker locker(&m_mutex);
    return m_id;
}

QString NodeConfig::nodeName() const
{
    QMutexLocker locker(&m_mutex);
    return m_name;
}

QVector<WebRoot> NodeConfig::roots() const
{
    QMutexLocker locker(&m_mutex);
    return m_roots;
}

int NodeConfig::activeRoot() const
{
    QMutexLocker locker(&m_mutex);
    return m_active;
}

QStringList NodeConfig::seeds() const
{
    QMutexLocker locker(&m_mutex);
    return m_seeds;
}

QString NodeConfig::configPath() const
{
    QMutexLocker locker(&m_mutex);
    return m_configPath;
}

qint64 NodeConfig::joinedAt() const
{
    QMutexLocker locker(&m_mutex);
    return m_joinedAt;
}

qint64 NodeConfig::seedVersion() const
{
    QMutexLocker locker(&m_mutex);
    return m_seedVersion;
}

QString NodeConfig::seedUpdatedBy() const
{
    QMutexLocker locker(&m_mutex);
    return m_seedUpdatedBy;
}

bool NodeConfig::setSeeds(const QStringList &seeds, qint64 version, const QString &bySn,
                          QString *error, bool overwriteEqual)
{
    QStringList normalized;
    for (const QString &seed : seeds) {
        const QString trimmed = seed.trimmed();
        if (!trimmed.isEmpty() && !normalized.contains(trimmed))
            normalized.append(trimmed);
    }

    QMutexLocker locker(&m_mutex);
    if (version < m_seedVersion || (version == m_seedVersion && !overwriteEqual)) {
        if (error)
            *error = QStringLiteral("种子版本过旧：%1（当前 %2）").arg(version).arg(m_seedVersion);
        return false;
    }
    // 先落盘成功再改内存：QSaveFile 删除/重命名是原子的，避免留下半个种子列表
    const QStringList previous = m_seeds;
    const qint64 previousVersion = m_seedVersion;
    const QString previousBy = m_seedUpdatedBy;
    m_seeds = normalized;
    m_seedVersion = version;
    m_seedUpdatedBy = bySn;
    if (!saveLocked()) {
        m_seeds = previous;
        m_seedVersion = previousVersion;
        m_seedUpdatedBy = previousBy;
        if (error)
            *error = QStringLiteral("种子列表写入配置文件失败");
        return false;
    }
    return true;
}

QJsonObject NodeConfig::cloudSettings() const
{
    QMutexLocker locker(&m_mutex);
    return m_cloud;
}

bool NodeConfig::setCloudSettings(const QJsonObject &cloud, QString *error)
{
    QMutexLocker locker(&m_mutex);
    if (m_configPath.isEmpty()) {
        if (error)
            *error = QStringLiteral("节点配置尚未初始化");
        return false;
    }

    // 先读盘再合并，只替换 cloud 键，避免把其它字段的并发修改写丢。
    QJsonObject object;
    QFile file(m_configPath);
    if (file.open(QIODevice::ReadOnly)) {
        object = QJsonDocument::fromJson(file.readAll()).object();
        file.close();
    }
    object.insert(QStringLiteral("cloud"), cloud);

    QSaveFile output(m_configPath);
    if (!output.open(QIODevice::WriteOnly)) {
        if (error)
            *error = QStringLiteral("无法写入节点配置：%1").arg(output.errorString());
        return false;
    }
    output.write(QJsonDocument(object).toJson(QJsonDocument::Indented));
    if (!output.commit()) {
        if (error)
            *error = QStringLiteral("节点配置保存失败：%1").arg(output.errorString());
        return false;
    }
    m_cloud = cloud;
    return true;
}

bool NodeConfig::setActiveRoot(int index, QString *error)
{
    {
        QMutexLocker locker(&m_mutex);
        if (index < 0 || index >= m_roots.size()) {
            if (error)
                *error = QStringLiteral("目录索引不合法：%1").arg(index);
            return false;
        }
        m_active = index;
    }
    save();
    return true;
}

bool NodeConfig::addRoot(const QString &path, const QString &label, QString *error)
{
    const QString normalized = normalizedPath(path);
    if (normalized.isEmpty() || !QFileInfo(normalized).isDir()) {
        if (error)
            *error = QStringLiteral("目录不存在：%1").arg(path);
        return false;
    }
    {
        QMutexLocker locker(&m_mutex);
        for (const WebRoot &root : m_roots) {
            if (root.path == normalized) {
                if (error)
                    *error = QStringLiteral("目录已在列表中：%1").arg(normalized);
                return false;
            }
        }
        m_roots.append(WebRoot{normalized, label.trimmed()});
    }
    save();
    return true;
}

bool NodeConfig::removeRoot(int index, QString *error)
{
    {
        QMutexLocker locker(&m_mutex);
        if (index < 0 || index >= m_roots.size()) {
            if (error)
                *error = QStringLiteral("目录索引不合法：%1").arg(index);
            return false;
        }
        if (m_roots.size() <= 1) {
            if (error)
                *error = QStringLiteral("至少保留一个根目录");
            return false;
        }
        m_roots.removeAt(index);
        if (m_active >= m_roots.size())
            m_active = m_roots.size() - 1;
    }
    save();
    return true;
}

bool NodeConfig::addSeed(const QString &spec)
{
    const QString seed = spec.trimmed();
    if (seed.isEmpty())
        return false;
    {
        QMutexLocker locker(&m_mutex);
        if (m_seeds.contains(seed))
            return false;
        m_seeds.append(seed);
    }
    save();
    return true;
}

bool NodeConfig::removeSeed(const QString &spec)
{
    const QString seed = spec.trimmed();
    bool removed = false;
    {
        QMutexLocker locker(&m_mutex);
        removed = m_seeds.removeAll(seed) > 0;
    }
    if (removed)
        save();
    return removed;
}

bool NodeConfig::resolve(int rootIndex, const QString &relative, QString *absolute,
                         QString *error) const
{
    return resolveLocked(rootIndex, relative, false, absolute, error);
}

bool NodeConfig::resolveForWrite(int rootIndex, const QString &relative, QString *absolute,
                                 QString *error) const
{
    return resolveLocked(rootIndex, relative, true, absolute, error);
}

bool NodeConfig::resolveLocked(int rootIndex, const QString &relative, bool allowMissing,
                               QString *absolute, QString *error) const
{
    QMutexLocker locker(&m_mutex);
    if (rootIndex < 0 || rootIndex >= m_roots.size()) {
        if (error)
            *error = QStringLiteral("目录索引不合法：%1").arg(rootIndex);
        return false;
    }
    const QString &base = m_roots.at(rootIndex).path;
    QString rel = relative.trimmed();
    if (rel == QLatin1String(".") || rel == QLatin1String("./"))
        rel.clear();
    if (rel.isEmpty()) {
        *absolute = base;
        return true;
    }

    // 复用协议层的路径沙箱：相对根目录、禁止越界。
    if (!FileService::resolveRemotePath(base, rel, false, absolute, error))
        return false;
    if (!allowMissing && !QFileInfo::exists(*absolute)) {
        if (error)
            *error = QStringLiteral("路径不存在：%1").arg(rel);
        return false;
    }
    return true;
}
