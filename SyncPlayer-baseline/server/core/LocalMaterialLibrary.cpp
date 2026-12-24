#include "LocalMaterialLibrary.h"

#include <QDir>
#include <QFileInfo>

#include <algorithm>

namespace syncplayer::servercore {

namespace {

std::string lowerHash(const std::string& hash)
{
    std::string value = hash;
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return value;
}

} // namespace

LocalMaterialLibrary::LocalMaterialLibrary(QString root, QObject* parent)
    : QObject(parent)
    , root_(std::move(root))
    , materialStore_(QDir(root_).filePath(QStringLiteral("catalog.json")))
    , lightingStore_(QDir(root_).filePath(QStringLiteral("lighting/catalog.json")))
{
    connect(&watcher_, &QFileSystemWatcher::fileChanged, this,
            &LocalMaterialLibrary::onCatalogFileChanged);
    connect(&watcher_, &QFileSystemWatcher::directoryChanged, this,
            [this](const QString&) {
                watchFiles();
                for (const QString& path : watcher_.files()) {
                    onCatalogFileChanged(path);
                }
            });
}

bool LocalMaterialLibrary::load(QString* error)
{
    fileserver::ManifestData materials;
    std::string loadError;
    if (materialStore_.load(materials, loadError)) {
        materials_ = std::move(materials.materials);
        revision_ = materials.libraryRevision;
    } else {
        materials_.clear();
        revision_ = 0;
        if (error != nullptr) {
            *error = QString::fromStdString(loadError);
        }
    }
    fileserver::ManifestData lighting;
    if (lightingStore_.load(lighting, loadError)) {
        lightingMaterials_ = std::move(lighting.materials);
        lightingRevision_ = lighting.libraryRevision;
    } else {
        lightingMaterials_.clear();
        lightingRevision_ = 0;
    }
    watchFiles();
    return error == nullptr || error->isEmpty();
}

void LocalMaterialLibrary::watchFiles()
{
    const QString materialCatalog = materialStore_.path();
    const QString lightingCatalog = lightingStore_.path();
    QStringList wanted{materialCatalog, lightingCatalog};
    for (const QString& path : wanted) {
        if (QFileInfo::exists(path) && !watcher_.files().contains(path)) {
            watcher_.addPath(path);
        }
    }
    for (const QString& path : watcher_.files()) {
        if (!wanted.contains(path)) {
            watcher_.removePath(path);
        }
    }
    const QString materialDir = QDir(root_).filePath(QStringLiteral("lighting"));
    if (QFileInfo::exists(materialDir) && !watcher_.directories().contains(materialDir)) {
        watcher_.addPath(materialDir);
    }
}

void LocalMaterialLibrary::onCatalogFileChanged(const QString& path)
{
    (void)path;
    QString error;
    const std::uint64_t previousRevision = revision_;
    const std::uint64_t previousLighting = lightingRevision_;
    load(&error);
    if (revision_ != previousRevision || lightingRevision_ != previousLighting) {
        emit libraryChanged();
    }
}

const fileserver::MaterialEntry* LocalMaterialLibrary::find(
    const std::string& materialHash) const
{
    const std::string hash = lowerHash(materialHash);
    const auto found = std::find_if(materials_.begin(), materials_.end(),
                                    [&](const fileserver::MaterialEntry& entry) {
                                        return lowerHash(entry.sha256) == hash;
                                    });
    return found == materials_.end() ? nullptr : &*found;
}

const fileserver::MaterialEntry* LocalMaterialLibrary::findLighting(
    const std::string& materialHash) const
{
    const std::string hash = lowerHash(materialHash);
    const auto found = std::find_if(lightingMaterials_.begin(), lightingMaterials_.end(),
                                    [&](const fileserver::MaterialEntry& entry) {
                                        return lowerHash(entry.sha256) == hash;
                                    });
    return found == lightingMaterials_.end() ? nullptr : &*found;
}

const fileserver::MaterialEntry* LocalMaterialLibrary::findAny(
    const std::string& materialHash) const
{
    if (const auto* entry = find(materialHash)) {
        return entry;
    }
    return findLighting(materialHash);
}

} // namespace syncplayer::servercore
