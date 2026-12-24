#include "syncplayer/fileserver/QtJsonManifestStore.h"

#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QSaveFile>

#include <utility>

#include "syncplayer/sdk/Sha256.h"

namespace syncplayer::fileserver {
namespace {

QString decimal(std::uint64_t value)
{
    return QString::number(static_cast<qulonglong>(value));
}

bool parseUint64(const QJsonValue& value, std::uint64_t& output)
{
    bool ok = false;
    const qulonglong parsed = value.toString().toULongLong(&ok);
    if (!ok) {
        return false;
    }
    output = static_cast<std::uint64_t>(parsed);
    return true;
}

} // namespace

QtJsonManifestStore::QtJsonManifestStore(QString path)
    : path_(std::move(path))
{
}

bool QtJsonManifestStore::load(ManifestData& data, std::string& error)
{
    data = ManifestData{};
    error.clear();
    QFile file(path_);
    if (!file.exists()) {
        return true;
    }
    if (!file.open(QIODevice::ReadOnly)) {
        error = file.errorString().toStdString();
        return false;
    }

    QJsonParseError parseError{};
    const QJsonDocument document = QJsonDocument::fromJson(file.readAll(), &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
        error = parseError.errorString().toStdString();
        return false;
    }

    const QJsonObject root = document.object();
    if (root.value(QStringLiteral("schemaVersion")).toInt() != 1 ||
        !parseUint64(root.value(QStringLiteral("libraryRevision")), data.libraryRevision)) {
        error = "invalid manifest schema or revision";
        return false;
    }

    const QJsonArray materials = root.value(QStringLiteral("materials")).toArray();
    for (const QJsonValue& value : materials) {
        const QJsonObject object = value.toObject();
        MaterialEntry entry;
        entry.materialId = object.value(QStringLiteral("materialId")).toString().toUtf8().toStdString();
        entry.sha256 = object.value(QStringLiteral("sha256")).toString().toStdString();
        if (entry.materialId.empty() || !sdk::isSha256Hex(entry.sha256) ||
            !parseUint64(object.value(QStringLiteral("sizeBytes")), entry.sizeBytes)) {
            error = "invalid material entry in manifest";
            data = ManifestData{};
            return false;
        }
        data.materials.push_back(std::move(entry));
    }

    const QJsonArray pending = root.value(QStringLiteral("pendingDeletes")).toArray();
    for (const QJsonValue& value : pending) {
        const std::string hash = value.toString().toStdString();
        if (sdk::isSha256Hex(hash)) {
            data.pendingDeletes.push_back(hash);
        }
    }
    return true;
}

bool QtJsonManifestStore::save(const ManifestData& data, std::string& error)
{
    error.clear();
    QJsonArray materials;
    for (const MaterialEntry& entry : data.materials) {
        QJsonObject object;
        object.insert(QStringLiteral("materialId"),
                      QString::fromUtf8(entry.materialId.data(),
                                        static_cast<int>(entry.materialId.size())));
        object.insert(QStringLiteral("sha256"), QString::fromStdString(entry.sha256));
        object.insert(QStringLiteral("sizeBytes"), decimal(entry.sizeBytes));
        materials.append(object);
    }

    QJsonArray pending;
    for (const std::string& hash : data.pendingDeletes) {
        pending.append(QString::fromStdString(hash));
    }

    QJsonObject root;
    root.insert(QStringLiteral("schemaVersion"), 1);
    root.insert(QStringLiteral("libraryRevision"), decimal(data.libraryRevision));
    root.insert(QStringLiteral("materials"), materials);
    root.insert(QStringLiteral("pendingDeletes"), pending);

    QSaveFile file(path_);
    if (!file.open(QIODevice::WriteOnly)) {
        error = file.errorString().toStdString();
        return false;
    }
    const QByteArray encoded = QJsonDocument(root).toJson(QJsonDocument::Indented);
    if (file.write(encoded) != encoded.size() || !file.commit()) {
        error = file.errorString().toStdString();
        return false;
    }
    return true;
}

} // namespace syncplayer::fileserver
