#include "metadb.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QMutexLocker>
#include <QRandomGenerator>
#include <QSaveFile>

namespace {

QString randomToken()
{
    QByteArray bytes(24, Qt::Uninitialized);
    for (int i = 0; i < bytes.size(); ++i)
        bytes[i] = static_cast<char>(QRandomGenerator::global()->bounded(256));
    return QStringLiteral("fst_") + QString::fromLatin1(bytes.toHex());
}

QString randomTokenId()
{
    QByteArray bytes(6, Qt::Uninitialized);
    for (int i = 0; i < bytes.size(); ++i)
        bytes[i] = static_cast<char>(QRandomGenerator::global()->bounded(256));
    return QStringLiteral("tk_") + QString::fromLatin1(bytes.toHex());
}

bool matchPattern(const QString &pattern, const QString &value)
{
    return pattern == QLatin1String("*") || pattern == value;
}

} // namespace

QJsonObject SpoolObject::toJson() const
{
    QJsonObject object;
    object.insert(QStringLiteral("objectId"), objectId);
    object.insert(QStringLiteral("targetSn"), targetSn);
    object.insert(QStringLiteral("fromSn"), fromSn);
    object.insert(QStringLiteral("path"), path);
    object.insert(QStringLiteral("size"), static_cast<double>(size));
    object.insert(QStringLiteral("sha256"), sha256);
    object.insert(QStringLiteral("blockSize"), static_cast<double>(blockSize));
    object.insert(QStringLiteral("blocks"), blocks);
    object.insert(QStringLiteral("createdAt"), static_cast<double>(createdAt));
    object.insert(QStringLiteral("expiresAt"), static_cast<double>(expiresAt));
    object.insert(QStringLiteral("committed"), committed);
    return object;
}

SpoolObject SpoolObject::fromJson(const QJsonObject &object)
{
    SpoolObject result;
    result.objectId = object.value(QStringLiteral("objectId")).toString();
    result.targetSn = object.value(QStringLiteral("targetSn")).toString();
    result.fromSn = object.value(QStringLiteral("fromSn")).toString();
    result.path = object.value(QStringLiteral("path")).toString();
    result.size = static_cast<qint64>(object.value(QStringLiteral("size")).toDouble());
    result.sha256 = object.value(QStringLiteral("sha256")).toString();
    result.blockSize = static_cast<qint64>(object.value(QStringLiteral("blockSize")).toDouble());
    result.blocks = object.value(QStringLiteral("blocks")).toString();
    result.createdAt = static_cast<qint64>(object.value(QStringLiteral("createdAt")).toDouble());
    result.expiresAt = static_cast<qint64>(object.value(QStringLiteral("expiresAt")).toDouble());
    result.committed = object.value(QStringLiteral("committed")).toBool(false);
    return result;
}

bool MetaDb::open(const QString &dataDir, QString *error)
{
    QDir dir(dataDir);
    if (!dir.exists() && !dir.mkpath(QStringLiteral("."))) {
        if (error)
            *error = QStringLiteral("无法创建数据目录：%1").arg(dataDir);
        return false;
    }
    m_path = dir.filePath(QStringLiteral("cloud-meta.json"));
    QMutexLocker locker(&m_mutex);
    if (!QFile::exists(m_path)) {
        m_salt = randomTokenId();
        return saveLocked(error);
    }
    return load(error);
}

bool MetaDb::load(QString *error)
{
    QFile file(m_path);
    if (!file.open(QIODevice::ReadOnly)) {
        if (error)
            *error = QStringLiteral("无法读取元数据 %1：%2").arg(m_path, file.errorString());
        return false;
    }
    const QByteArray bytes = file.readAll();
    file.close();

    QJsonParseError parseError{};
    const QJsonDocument document = QJsonDocument::fromJson(bytes, &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
        if (error)
            *error = QStringLiteral("元数据不是合法 JSON：%1").arg(parseError.errorString());
        return false;
    }

    const QJsonObject root = document.object();
    m_salt = root.value(QStringLiteral("salt")).toString();
    m_allowAll = root.value(QStringLiteral("allowAll")).toBool(false);
    m_nodes.clear();
    for (const QJsonValue &value : root.value(QStringLiteral("nodes")).toArray()) {
        const QJsonObject node = value.toObject();
        CloudNode item;
        item.sn = node.value(QStringLiteral("sn")).toString();
        item.name = node.value(QStringLiteral("name")).toString();
        item.tokenId = node.value(QStringLiteral("tokenId")).toString();
        item.token = node.value(QStringLiteral("token")).toString();
        item.enabled = node.value(QStringLiteral("enabled")).toBool(true);
        item.createdAt = static_cast<qint64>(node.value(QStringLiteral("createdAt")).toDouble());
        item.lastEpoch = static_cast<qint64>(node.value(QStringLiteral("lastEpoch")).toDouble());
        if (!item.sn.isEmpty())
            m_nodes.append(item);
    }
    m_objects.clear();
    for (const QJsonValue &value : root.value(QStringLiteral("objects")).toArray())
        m_objects.append(SpoolObject::fromJson(value.toObject()));
    m_acl.clear();
    for (const QJsonValue &value : root.value(QStringLiteral("acl")).toArray())
        m_acl.append(value.toObject());
    return true;
}

bool MetaDb::saveLocked(QString *error)
{
    QJsonObject root;
    root.insert(QStringLiteral("version"), 1);
    root.insert(QStringLiteral("salt"), m_salt);
    root.insert(QStringLiteral("allowAll"), m_allowAll);

    QJsonArray nodes;
    for (const CloudNode &node : m_nodes) {
        QJsonObject item;
        item.insert(QStringLiteral("sn"), node.sn);
        item.insert(QStringLiteral("name"), node.name);
        item.insert(QStringLiteral("tokenId"), node.tokenId);
        item.insert(QStringLiteral("token"), node.token);
        item.insert(QStringLiteral("enabled"), node.enabled);
        item.insert(QStringLiteral("createdAt"), static_cast<double>(node.createdAt));
        item.insert(QStringLiteral("lastEpoch"), static_cast<double>(node.lastEpoch));
        nodes.append(item);
    }
    root.insert(QStringLiteral("nodes"), nodes);

    QJsonArray objects;
    for (const SpoolObject &object : m_objects)
        objects.append(object.toJson());
    root.insert(QStringLiteral("objects"), objects);

    QJsonArray acl;
    for (const QJsonObject &rule : m_acl)
        acl.append(rule);
    root.insert(QStringLiteral("acl"), acl);

    QSaveFile file(m_path);
    if (!file.open(QIODevice::WriteOnly)) {
        if (error)
            *error = QStringLiteral("无法写入元数据 %1：%2").arg(m_path, file.errorString());
        return false;
    }
    file.write(QJsonDocument(root).toJson(QJsonDocument::Compact));
    if (!file.commit()) {
        if (error)
            *error = QStringLiteral("元数据落盘失败：%1").arg(file.errorString());
        return false;
    }
#ifndef Q_OS_WIN
    // QSaveFile 在 commit() 之后 fileName 已失效，改用 QFile 直接对落地路径设权限。
    QFile::setPermissions(m_path, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
#endif
    return true;
}

bool MetaDb::addNode(const QString &sn, const QString &name, QString *token, QString *tokenId,
                     QString *error)
{
    QMutexLocker locker(&m_mutex);
    for (const CloudNode &node : m_nodes) {
        if (node.sn == sn) {
            if (error)
                *error = QStringLiteral("节点已登记：%1").arg(sn);
            return false;
        }
    }
    CloudNode node;
    node.sn = sn;
    node.name = name.isEmpty() ? sn : name;
    node.tokenId = randomTokenId();
    node.token = randomToken();
    node.enabled = true;
    node.createdAt = QDateTime::currentMSecsSinceEpoch();
    m_nodes.append(node);
    if (!saveLocked(error))
        return false;
    if (token)
        *token = node.token;
    if (tokenId)
        *tokenId = node.tokenId;
    return true;
}

bool MetaDb::rotateToken(const QString &sn, QString *token, QString *tokenId, QString *error)
{
    QMutexLocker locker(&m_mutex);
    for (CloudNode &node : m_nodes) {
        if (node.sn != sn)
            continue;
        node.tokenId = randomTokenId();
        node.token = randomToken();
        if (!saveLocked(error))
            return false;
        if (token)
            *token = node.token;
        if (tokenId)
            *tokenId = node.tokenId;
        return true;
    }
    if (error)
        *error = QStringLiteral("节点不存在：%1").arg(sn);
    return false;
}

bool MetaDb::removeNode(const QString &sn)
{
    QMutexLocker locker(&m_mutex);
    for (int i = 0; i < m_nodes.size(); ++i) {
        if (m_nodes.at(i).sn != sn)
            continue;
        m_nodes.removeAt(i);
        for (int j = m_objects.size() - 1; j >= 0; --j) {
            if (m_objects.at(j).targetSn == sn || m_objects.at(j).fromSn == sn)
                m_objects.removeAt(j);
        }
        saveLocked(nullptr);
        return true;
    }
    return false;
}

bool MetaDb::setEnabled(const QString &sn, bool enabled)
{
    QMutexLocker locker(&m_mutex);
    for (CloudNode &node : m_nodes) {
        if (node.sn != sn)
            continue;
        node.enabled = enabled;
        saveLocked(nullptr);
        return true;
    }
    return false;
}

bool MetaDb::hasNode(const QString &sn) const
{
    return !node(sn).sn.isEmpty();
}

CloudNode MetaDb::node(const QString &sn) const
{
    QMutexLocker locker(&m_mutex);
    for (const CloudNode &node : m_nodes) {
        if (node.sn == sn)
            return node;
    }
    return CloudNode();
}

bool MetaDb::verifyToken(const QString &sn, const QString &tokenId, const QString &token) const
{
    const CloudNode item = node(sn);
    if (item.sn.isEmpty() || !item.enabled)
        return false;
    if (!tokenId.isEmpty() && item.tokenId != tokenId)
        return false;
    return item.token == token;
}

QJsonArray MetaDb::nodeList() const
{
    QMutexLocker locker(&m_mutex);
    QJsonArray array;
    for (const CloudNode &node : m_nodes) {
        QJsonObject item;
        item.insert(QStringLiteral("sn"), node.sn);
        item.insert(QStringLiteral("name"), node.name);
        item.insert(QStringLiteral("enabled"), node.enabled);
        item.insert(QStringLiteral("tokenId"), node.tokenId);
        item.insert(QStringLiteral("createdAt"), static_cast<double>(node.createdAt));
        array.append(item);
    }
    return array;
}

qint64 MetaDb::nodeEpoch(const QString &sn) const
{
    return node(sn).lastEpoch;
}

void MetaDb::setNodeEpoch(const QString &sn, qint64 epoch)
{
    QMutexLocker locker(&m_mutex);
    for (CloudNode &node : m_nodes) {
        if (node.sn == sn) {
            node.lastEpoch = epoch;
            saveLocked(nullptr);
            return;
        }
    }
}

bool MetaDb::setAcl(const QString &from, const QString &to, const QStringList &ops)
{
    QMutexLocker locker(&m_mutex);
    for (int i = 0; i < m_acl.size(); ++i) {
        const QJsonObject rule = m_acl.at(i);
        if (rule.value(QStringLiteral("from")).toString() != from
            || rule.value(QStringLiteral("to")).toString() != to)
            continue;
        if (ops.isEmpty()) {
            m_acl.removeAt(i);
        } else {
            QJsonArray array;
            for (const QString &op : ops)
                array.append(op);
            QJsonObject updated = rule;
            updated.insert(QStringLiteral("ops"), array);
            m_acl[i] = updated;
        }
        return saveLocked(nullptr);
    }
    if (ops.isEmpty())
        return true;
    QJsonObject rule;
    rule.insert(QStringLiteral("from"), from);
    rule.insert(QStringLiteral("to"), to);
    QJsonArray array;
    for (const QString &op : ops)
        array.append(op);
    rule.insert(QStringLiteral("ops"), array);
    m_acl.append(rule);
    return saveLocked(nullptr);
}

bool MetaDb::aclAllows(const QString &from, const QString &to, const QString &op) const
{
    QMutexLocker locker(&m_mutex);
    if (m_allowAll)
        return true;
    for (const QJsonObject &rule : m_acl) {
        if (!matchPattern(rule.value(QStringLiteral("from")).toString(), from))
            continue;
        if (!matchPattern(rule.value(QStringLiteral("to")).toString(), to))
            continue;
        for (const QJsonValue &value : rule.value(QStringLiteral("ops")).toArray()) {
            const QString allowed = value.toString();
            if (allowed == QLatin1String("mixed") || op == QLatin1String("mixed")
                || allowed == op)
                return true;
        }
    }
    return false;
}

QJsonArray MetaDb::aclList() const
{
    QMutexLocker locker(&m_mutex);
    QJsonArray array;
    for (const QJsonObject &rule : m_acl)
        array.append(rule);
    return array;
}

bool MetaDb::upsertObject(const SpoolObject &object, QString *error)
{
    QMutexLocker locker(&m_mutex);
    for (SpoolObject &item : m_objects) {
        if (item.objectId != object.objectId)
            continue;
        item = object;
        return saveLocked(error);
    }
    m_objects.append(object);
    return saveLocked(error);
}

bool MetaDb::removeObject(const QString &objectId, QString *error)
{
    QMutexLocker locker(&m_mutex);
    for (int i = 0; i < m_objects.size(); ++i) {
        if (m_objects.at(i).objectId != objectId)
            continue;
        m_objects.removeAt(i);
        return saveLocked(error);
    }
    return true;
}

SpoolObject MetaDb::object(const QString &objectId) const
{
    QMutexLocker locker(&m_mutex);
    for (const SpoolObject &item : m_objects) {
        if (item.objectId == objectId)
            return item;
    }
    return SpoolObject();
}

QVector<SpoolObject> MetaDb::objectsFor(const QString &targetSn) const
{
    QMutexLocker locker(&m_mutex);
    QVector<SpoolObject> result;
    for (const SpoolObject &item : m_objects) {
        if (item.targetSn == targetSn)
            result.append(item);
    }
    return result;
}

QVector<SpoolObject> MetaDb::allObjects() const
{
    QMutexLocker locker(&m_mutex);
    return m_objects;
}

QVector<SpoolObject> MetaDb::expiredObjects(qint64 nowMs) const
{
    QMutexLocker locker(&m_mutex);
    QVector<SpoolObject> result;
    for (const SpoolObject &item : m_objects) {
        if (item.expiresAt > 0 && item.expiresAt <= nowMs)
            result.append(item);
    }
    return result;
}

qint64 MetaDb::bytesFor(const QString &targetSn) const
{
    QMutexLocker locker(&m_mutex);
    qint64 total = 0;
    for (const SpoolObject &item : m_objects) {
        if (item.targetSn == targetSn)
            total += item.size;
    }
    return total;
}

int MetaDb::objectCountFor(const QString &targetSn) const
{
    QMutexLocker locker(&m_mutex);
    int count = 0;
    for (const SpoolObject &item : m_objects) {
        if (item.targetSn == targetSn)
            ++count;
    }
    return count;
}
