#include "syncplayer/player/LocalMaterialLibrary.h"

#include <QDir>
#include <QFileInfo>

#include <algorithm>
#include <cctype>

namespace syncplayer::player {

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

LocalMaterialLibrary::LocalMaterialLibrary(QString root)
    : root_(std::move(root))
    , store_(QDir(root_).filePath(QStringLiteral("fileserver-manifest.json")))
{
    refresh();
}

std::string LocalMaterialLibrary::filePath(const std::string& hash) const
{
    return QDir(root_).filePath(QString::fromStdString(lowerHash(hash))).toStdString();
}

bool LocalMaterialLibrary::refresh()
{
    fileserver::ManifestData manifest;
    std::string error;
    const bool ok = store_.load(manifest, error);
    loaded_ = ok;
    if (ok) {
        manifest_ = std::move(manifest);
    }
    rebuildViews();
    return ok;
}

void LocalMaterialLibrary::rebuildViews()
{
    views_.clear();
    views_.reserve(manifest_.materials.size());
    for (const fileserver::MaterialEntry& entry : manifest_.materials) {
        fileserver::MaterialView view;
        view.entry = entry;
        const QFileInfo info(QString::fromStdString(filePath(entry.sha256)));
        if (info.isFile() &&
            (entry.sizeBytes == 0 ||
             static_cast<std::uint64_t>(info.size()) == entry.sizeBytes)) {
            view.cacheState = fileserver::CacheState::Ready;
            view.downloadProgress = 100;
        } else {
            view.cacheState = fileserver::CacheState::Missing;
        }
        views_.push_back(std::move(view));
    }
    if (libraryListener_ != nullptr) {
        libraryListener_->onLibraryChanged();
    }
}

void LocalMaterialLibrary::setListener(sdk::IMaterialPortListener* listener)
{
    listener_ = listener;
}

bool LocalMaterialLibrary::lookup(const sdk::MaterialSpec& spec, std::string& localPath)
{
    const std::string path = filePath(spec.sha256);
    const QFileInfo info(QString::fromStdString(path));
    if (!info.isFile()) {
        return false;
    }
    if (spec.sizeBytes != 0 &&
        static_cast<std::uint64_t>(info.size()) != spec.sizeBytes) {
        return false;
    }
    localPath = path;
    return true;
}

bool LocalMaterialLibrary::acquireAsync(std::uint64_t token, const sdk::MaterialSpec& spec)
{
    sdk::MaterialAcquireResult result;
    result.token = token;
    result.spec = spec;
    std::string path;
    result.ok = lookup(spec, path);
    if (result.ok) {
        result.localPath = path;
    } else {
        result.error = "本地素材尚未同步完成";
    }
    if (listener_ != nullptr) {
        listener_->onMaterialAcquired(result);
    }
    return true;
}

void LocalMaterialLibrary::cancel(std::uint64_t token)
{
    (void)token;
}

bool LocalMaterialLibrary::deleteMaterial(const std::string& materialHash)
{
    (void)materialHash;
    return false;
}

bool LocalMaterialLibrary::selectMaterial(const std::string& materialHash)
{
    (void)materialHash;
    return false;
}

std::string LocalMaterialLibrary::syncStatus() const
{
    if (!loaded_) {
        return "等待客户端 fileserver 同步清单";
    }
    std::size_t missing = 0;
    for (const fileserver::MaterialView& view : views_) {
        if (view.cacheState != fileserver::CacheState::Ready) {
            ++missing;
        }
    }
    if (missing == 0) {
        return "本地素材已同步";
    }
    return "本地素材同步中：" + std::to_string(views_.size() - missing) + "/" +
        std::to_string(views_.size());
}

} // namespace syncplayer::player
