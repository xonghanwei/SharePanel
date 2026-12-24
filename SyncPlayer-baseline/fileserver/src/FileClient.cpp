#include "syncplayer/fileserver/FileClient.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <utility>

#if defined(_WIN32)
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#else
#  include <cerrno>
#  include <sys/stat.h>
#endif

#include "syncplayer/sdk/Sha256.h"

namespace syncplayer::fileserver {
namespace {

std::string lowerHash(std::string hash)
{
    for (char& character : hash) {
        if (character >= 'A' && character <= 'F') {
            character = static_cast<char>(character - 'A' + 'a');
        }
    }
    return hash;
}

std::string joinPath(const std::string& directory, const std::string& name)
{
    if (directory.empty()) {
        return name;
    }
    const char last = directory.back();
    if (last == '/' || last == '\\') {
        return directory + name;
    }
    return directory + "/" + name;
}

bool fileMissing(const std::string& path)
{
#if defined(_WIN32)
    if (GetFileAttributesA(path.c_str()) != INVALID_FILE_ATTRIBUTES) {
        return false;
    }
    const DWORD error = GetLastError();
    return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
#else
    struct stat info;
    return ::stat(path.c_str(), &info) != 0 && errno == ENOENT;
#endif
}

sdk::MaterialSpec toSpec(const MaterialEntry& entry)
{
    sdk::MaterialSpec spec;
    spec.materialId = entry.materialId;
    spec.sha256 = entry.sha256;
    spec.sizeBytes = entry.sizeBytes;
    return spec;
}

MaterialEntry toEntry(const protocol::MaterialListEntry& entry)
{
    return MaterialEntry{entry.materialId, lowerHash(entry.materialHash), entry.sizeBytes};
}

bool safeMaterialId(const std::string& id)
{
    if (id.empty() || id == "." || id == "..") {
        return false;
    }
    for (const unsigned char character : id) {
        if (character < 0x20u || character == '/' || character == '\\' || character == ':') {
            return false;
        }
    }
    return true;
}

} // namespace

FileClient::FileClient(std::string cacheDirectory,
                       IManifestStore& manifestStore,
                       std::uint8_t kind,
                       std::string sourceDirectory)
    : cacheDirectory_(std::move(cacheDirectory))
    , manifestStore_(manifestStore)
    , kind_(kind)
    , remote_(cacheDirectory_, [this](const std::string& hash, std::uint64_t offset,
                                      std::uint32_t maxBytes) {
        if (channel_ == nullptr || !channel_->isReady()) {
            return false;
        }
        protocol::MaterialRequest request;
        request.materialHash = hash;
        request.offset = offset;
        request.maxBytes = maxBytes;
        return channel_->send(request);
    })
    // 本地源目录：按 materialId 取同名文件，复制后流式 SHA-256 校验再发布到缓存。
    , local_(sdk::FileMaterialStoreConfig{std::move(sourceDirectory), cacheDirectory_})
{
    remote_.setListener(this);
    local_.setListener(this);
    std::string error;
    if (!manifestStore_.load(manifest_, error)) {
        manifest_ = ManifestData{};
        syncStatus_ = "manifest load failed: " + error;
    }
    retryPendingDeletes();
}

FileClient::~FileClient()
{
    if (activeKind_ == ActiveKind::RemotePrepare) {
        remote_.cancel(activeToken_);
    } else if (activeKind_ == ActiveKind::LocalPrepare) {
        local_.cancel(activeToken_);
    }
    remote_.cancelAll();
    backgroundTransfers_.clear();
    backgroundByHash_.clear();
    resetUpload();
}

void FileClient::attachChannel(IFileChannel& channel)
{
    channel_ = &channel;
}

void FileClient::setListener(sdk::IMaterialPortListener* listener)
{
    listener_ = listener;
}

void FileClient::setOwnerPost(sdk::RemoteMaterialStore::OwnerPost post)
{
    remote_.setOwnerPost(std::move(post));
}

void FileClient::setSourcePath(const std::string& materialId, const std::string& path)
{
    sourcePaths_[materialId] = path;
    local_.setSourcePath(materialId, path);
}

const MaterialEntry* FileClient::findServerEntry(const std::string& hash) const
{
    const std::string normalized = lowerHash(hash);
    const auto found = std::find_if(serverMaterials_.begin(), serverMaterials_.end(),
                                    [&](const MaterialEntry& entry) {
                                        return entry.sha256 == normalized;
                                    });
    return found == serverMaterials_.end() ? nullptr : &*found;
}

bool FileClient::wantsHash(const std::string& sha256) const
{
    const std::string hash = lowerHash(sha256);
    if (hash.empty()) {
        return false;
    }
    if (findServerEntry(hash) != nullptr) {
        return true;
    }
    if (std::any_of(manifest_.materials.begin(), manifest_.materials.end(),
                    [&](const MaterialEntry& entry) {
                        return lowerHash(entry.sha256) == hash;
                    })) {
        return true;
    }
    if (activeKind_ != ActiveKind::None && activeSpec_.sha256 == hash) {
        return true;
    }
    return backgroundByHash_.find(hash) != backgroundByHash_.end();
}

sdk::MaterialSpec FileClient::withLibrarySize(const sdk::MaterialSpec& spec) const
{
    sdk::MaterialSpec result = spec;
    result.sha256 = lowerHash(result.sha256);
    if (const MaterialEntry* entry = findServerEntry(result.sha256)) {
        result.sizeBytes = entry->sizeBytes;
        if (result.materialId.empty()) {
            result.materialId = entry->materialId;
        }
    }
    return result;
}

bool FileClient::lookup(const sdk::MaterialSpec& spec, std::string& localPath)
{
    const sdk::MaterialSpec resolved = withLibrarySize(spec);
    if (remote_.lookup(resolved, localPath)) {
        return true;
    }
    // 缓存未命中时再查本地源目录发布结果（同一缓存目录，只做廉价的大小校验）。
    return local_.lookup(resolved, localPath);
}

bool FileClient::acquireAsync(std::uint64_t token, const sdk::MaterialSpec& requested)
{
    sdk::MaterialSpec spec = withLibrarySize(requested);
    currentHash_ = spec.sha256;

    std::string cached;
    if (remote_.lookup(spec, cached)) {
        if (listener_ != nullptr) {
            sdk::MaterialAcquireResult result;
            result.token = token;
            result.spec = spec;
            result.ok = true;
            result.localPath = cached;
            listener_->onMaterialAcquired(result);
        }
        return true;
    }

    // 本地源目录里已有同名文件（或调用方指定了源路径）时走本地复制校验，不向服务端下载。
    const bool hasLocalSource = sourcePaths_.find(spec.materialId) != sourcePaths_.end() ||
        local_.sourceSize(spec.materialId) != 0;
    bool adoptRemote = false;

    // Prepare 命中同名后台下载时直接接管，避免旧 token 的响应被丢弃后重下。
    auto background = backgroundByHash_.find(spec.sha256);
    if (!hasLocalSource && background != backgroundByHash_.end()) {
        const std::uint64_t backgroundToken = background->second;
        if (remote_.adopt(backgroundToken, token, spec)) {
            backgroundTransfers_.erase(backgroundToken);
            backgroundByHash_.erase(background);
            adoptRemote = true;
        }
    } else if (hasLocalSource && background != backgroundByHash_.end()) {
        cancelBackground(spec.sha256);
    }

    if (activeKind_ == ActiveKind::RemotePrepare) {
        if (activeSpec_.sha256 == spec.sha256) {
            adoptRemote = remote_.adopt(activeToken_, token, spec) || adoptRemote;
        } else {
            remote_.cancel(activeToken_);
        }
    } else if (activeKind_ == ActiveKind::LocalPrepare) {
        local_.cancel(activeToken_);
    }

    activeToken_ = token;
    activeSpec_ = spec;
    activeProgress_ = 0;
    if (const MaterialEntry* entry = findServerEntry(spec.sha256)) {
        activeEntry_ = *entry;
    } else {
        activeEntry_ = MaterialEntry{spec.materialId, spec.sha256, spec.sizeBytes};
    }

    if (adoptRemote) {
        activeKind_ = ActiveKind::RemotePrepare;
        return true;
    }
    if (hasLocalSource) {
        activeKind_ = ActiveKind::LocalPrepare;
        (void)local_.acquireAsync(token, spec);
        return true;
    }

    activeKind_ = ActiveKind::RemotePrepare;
    return remote_.acquireAsync(token, spec);
}

void FileClient::startRemotePrepare()
{
    activeKind_ = ActiveKind::RemotePrepare;
    (void)remote_.acquireAsync(activeToken_, activeSpec_);
}

void FileClient::invalidate(const std::string& sha256)
{
    const std::string hash = lowerHash(sha256);
    if (hash.empty()) {
        return;
    }
    // 素材内容异常：删除本地缓存与清单记录，下一次获取重新向 fileserver 下载。
    local_.invalidate(hash);
    remote_.invalidate(hash);
    const std::size_t before = manifest_.materials.size();
    manifest_.materials.erase(
        std::remove_if(manifest_.materials.begin(), manifest_.materials.end(),
                       [&hash](const MaterialEntry& entry) {
                           return lowerHash(entry.sha256) == hash;
                       }),
        manifest_.materials.end());
    if (manifest_.materials.size() != before) {
        (void)saveManifest();
        notifyLibrary();
    }
}

void FileClient::cancel(std::uint64_t token)
{
    if (activeKind_ == ActiveKind::None || activeToken_ != token) {
        return;
    }
    if (activeKind_ == ActiveKind::RemotePrepare) {
        remote_.cancel(token);
    } else {
        local_.cancel(token);
    }
    activeKind_ = ActiveKind::None;
    activeToken_ = 0;
    startNextBackground();
}

void FileClient::onMaterialAcquired(const sdk::MaterialAcquireResult& result)
{
    const bool foreground = activeKind_ != ActiveKind::None &&
        result.token == activeToken_;
    if (!foreground) {
        const auto background = backgroundTransfers_.find(result.token);
        if (background == backgroundTransfers_.end()) {
            return;
        }
        const MaterialEntry completedEntry = background->second;
        backgroundTransfers_.erase(background);
        backgroundByHash_.erase(completedEntry.sha256);
        if (result.ok) {
            downloadErrors_.erase(completedEntry.sha256);
            if (const MaterialEntry* serverEntry =
                    findServerEntry(completedEntry.sha256)) {
                commitDownload(*serverEntry);
            } else {
                commitDownload(completedEntry);
            }
            (void)saveManifest();
        } else {
            downloadErrors_[completedEntry.sha256] = result.error;
            notifyStatus("download failed: " + completedEntry.materialId + ": " + result.error);
        }
        // 完成/失败只刷新一次列表。
        notifyLibrary();
        startNextBackground();
        return;
    }

    const ActiveKind completedKind = activeKind_;
    const MaterialEntry completedEntry = activeEntry_;

    if (completedKind == ActiveKind::LocalPrepare && !result.ok) {
        startRemotePrepare();
        return;
    }

    activeKind_ = ActiveKind::None;
    activeToken_ = 0;
    activeProgress_ = 0;

    if (result.ok) {
        if (const MaterialEntry* serverEntry = findServerEntry(completedEntry.sha256)) {
            commitDownload(*serverEntry);
            (void)saveManifest();
        }
    }
    if (listener_ != nullptr) {
        listener_->onMaterialAcquired(result);
    }
    notifyLibrary();
    if (activeKind_ == ActiveKind::None) {
        startNextBackground();
    }
}

void FileClient::onMaterialData(const std::string& sha256,
                                std::uint64_t offset,
                                bool last,
                                const std::vector<std::uint8_t>& data)
{
    if (activeKind_ != ActiveKind::None && activeSpec_.sha256 == lowerHash(sha256) &&
        activeSpec_.sizeBytes != 0) {
        const std::uint64_t received = offset + static_cast<std::uint64_t>(data.size());
        const bool finished = last && received >= activeSpec_.sizeBytes;
        const int progress = std::max(
            activeProgress_,
            static_cast<int>(std::min<std::uint64_t>(
                100, received * 100 / activeSpec_.sizeBytes)));
        if (progress != activeProgress_ || finished) {
            activeProgress_ = progress;
            if (libraryListener_ != nullptr) {
                libraryListener_->onDownloadProgress(activeSpec_.materialId, received,
                                                     activeSpec_.sizeBytes, finished);
            }
        }
    }
    // 分块落盘、校验、入队全部在客户端后台完成；这里不刷新素材表，
    // 列表只在下载完成/失败时刷新一次（见 onMaterialAcquired）。
    remote_.onMaterialData(sha256, offset, last, data);
}

void FileClient::onMaterialDataError(const std::string& message)
{
    remote_.onMaterialDataError(message);
}

void FileClient::onClientReady()
{
    if (channel_ == nullptr || !channel_->isReady()) {
        return;
    }
    connected_ = true;
    startList();
}

void FileClient::onClientDisconnected()
{
    connected_ = false;
    collecting_ = false;
    if (materialUploading()) {
        resetUpload();
        notifyStatus("upload interrupted by disconnect");
    }
    const bool hadActive = activeKind_ != ActiveKind::None;
    const ActiveKind kind = activeKind_;
    const std::uint64_t token = activeToken_;
    const sdk::MaterialSpec spec = activeSpec_;
    if (kind == ActiveKind::LocalPrepare) {
        local_.cancel(token);
    }
    remote_.cancelAll();
    // 后台本地复制也要取消，避免断线后旧 token 的完成回调丢结果。
    for (const auto& entry : backgroundTransfers_) {
        local_.cancel(entry.first);
    }
    backgroundTransfers_.clear();
    backgroundByHash_.clear();
    activeKind_ = ActiveKind::None;
    activeToken_ = 0;
    activeProgress_ = 0;
    if (hadActive && listener_ != nullptr) {
        sdk::MaterialAcquireResult result;
        result.token = token;
        result.spec = spec;
        result.error = "connection closed during material download";
        listener_->onMaterialAcquired(result);
    }
    notifyLibrary();
}

bool FileClient::refresh()
{
    if (channel_ == nullptr || !channel_->isReady()) {
        notifyStatus("material sync unavailable: file channel is not ready");
        return false;
    }
    connected_ = true;
    startList();
    return true;
}

void FileClient::startList()
{
    if (channel_ == nullptr || !channel_->isReady()) {
        return;
    }
    collecting_ = true;
    libraryLoaded_ = false;
    collectedPages_.clear();
    listRevision_ = 0;
    nextOffset_ = 0;
    notifyStatus("synchronizing material library");
    protocol::MaterialListRequest request;
    request.offset = 0;
    request.kind = kind_;
    if (!channel_->send(request)) {
        collecting_ = false;
        notifyStatus("cannot request material library");
    }
}

void FileClient::onMaterialListChanged(const protocol::MaterialListChanged& changed)
{
    (void)changed;
    if (channel_ != nullptr && channel_->isReady()) {
        startList();
    }
}

void FileClient::onMaterialList(const protocol::MaterialList& list)
{
    if (!collecting_ || list.kind != kind_) {
        return;
    }
    if (list.offset == 0) {
        collectedPages_.clear();
        listRevision_ = list.revision;
        nextOffset_ = 0;
    } else if (list.revision != listRevision_ || list.offset != nextOffset_) {
        startList();
        return;
    }

    for (const protocol::MaterialListEntry& entry : list.entries) {
        collectedPages_.push_back(toEntry(entry));
    }
    nextOffset_ = list.offset + static_cast<std::uint32_t>(list.entries.size());
    if (list.last) {
        collecting_ = false;
        libraryLoaded_ = true;
        applyLibrary(listRevision_, collectedPages_);
        return;
    }
    protocol::MaterialListRequest request;
    request.offset = nextOffset_;
    request.kind = kind_;
    if (channel_ == nullptr || !channel_->send(request)) {
        collecting_ = false;
        notifyStatus("material list page request failed");
    }
}

void FileClient::applyLibrary(std::uint64_t revision, std::vector<MaterialEntry> entries)
{
    retryPendingDeletes();
    serverMaterials_ = std::move(entries);
    downloadQueue_.clear();
    downloadErrors_.clear();

    // 服务端已删除的素材立即停止后台下载。
    for (auto current = backgroundByHash_.begin(); current != backgroundByHash_.end();) {
        if (findServerEntry(current->first) == nullptr) {
            const std::uint64_t token = current->second;
            current = backgroundByHash_.erase(current);
            backgroundTransfers_.erase(token);
            remote_.cancel(token);
        } else {
            ++current;
        }
    }

    const ManifestData previous = manifest_;
    for (const MaterialEntry& old : previous.materials) {
        const bool stillListed = std::any_of(serverMaterials_.begin(), serverMaterials_.end(),
                                             [&](const MaterialEntry& entry) {
                                                 return sameMaterial(old, entry);
                                             });
        if (!stillListed) {
            const bool hashNeeded = std::any_of(serverMaterials_.begin(), serverMaterials_.end(),
                                                [&](const MaterialEntry& entry) {
                                                    return entry.sha256 == old.sha256;
                                                });
            if (!hashNeeded) {
                (void)deleteCache(old.sha256);
            }
        }
    }

    manifest_.materials.clear();
    sourceAvailable_.clear();
    int missing = 0;
    for (const MaterialEntry& entry : serverMaterials_) {
        std::string cached;
        if (remote_.lookup(toSpec(entry), cached)) {
            manifest_.materials.push_back(entry);
            continue;
        }
        // 本地源目录已有同名同大小文件：也放到启动阶段复制，
        // 不能等到 Prepare/轮间才做文件准备。
        const std::uint64_t sourceBytes = local_.sourceSize(entry.materialId);
        if (sourceBytes != 0 && (entry.sizeBytes == 0 || sourceBytes == entry.sizeBytes)) {
            sourceAvailable_[entry.sha256] = sourceBytes;
        }
        ++missing;
        const bool active = activeKind_ != ActiveKind::None &&
            activeSpec_.sha256 == entry.sha256;
        const bool downloading = backgroundByHash_.find(entry.sha256) != backgroundByHash_.end();
        if (!active && !downloading) {
            downloadQueue_.push_back(entry);
        }
    }
    manifest_.libraryRevision = revision;

    // 本地文件与清单逐项比对：完全一致时不做任何同步动作（不重写清单、不刷新界面）。
    const bool libraryChanged =
        missing > 0 || previous.materials.size() != manifest_.materials.size() ||
        !std::equal(previous.materials.begin(), previous.materials.end(),
                    manifest_.materials.begin(), sameMaterial);
    if (libraryChanged) {
        (void)saveManifest();
        notifyStatus(missing > 0
                         ? "syncing " + std::to_string(missing) + " changed material(s)"
                         : "material library updated");
        notifyLibrary();
    }

    const bool busy = activeKind_ != ActiveKind::None || !backgroundTransfers_.empty() ||
        !downloadQueue_.empty();
    if (!libraryChanged) {
        notifyStatus(busy ? "downloading material library"
                          : "material library unchanged");
    }
    startNextBackground();
}

void FileClient::startNextBackground()
{
    if (!connected_) {
        return;
    }
    // 同时进行的后台下载有上限：每个 RemoteMaterialStore 保持 4 个在途分块，
    // 不设上限时整个素材库会一次性灌入控制通道，触发服务端发送队列溢出断链。
    constexpr std::size_t kMaxConcurrentBackground = 3;
    std::vector<MaterialEntry> adopted;
    while (!downloadQueue_.empty() &&
           backgroundTransfers_.size() < kMaxConcurrentBackground) {
        const MaterialEntry entry = downloadQueue_.front();
        downloadQueue_.pop_front();
        std::string cached;
        if (remote_.lookup(toSpec(entry), cached)) {
            adopted.push_back(entry);
            continue;
        }
        if ((activeKind_ != ActiveKind::None && activeSpec_.sha256 == entry.sha256) ||
            backgroundByHash_.find(entry.sha256) != backgroundByHash_.end()) {
            continue;
        }
        const std::uint64_t sourceBytes = local_.sourceSize(entry.materialId);
        const bool hasSource = sourceBytes != 0 &&
            (entry.sizeBytes == 0 || sourceBytes == entry.sizeBytes);
        // 前台正在做本地复制时先让行，避免两个本地传输互相取消；稍后再启动。
        if (hasSource && activeKind_ == ActiveKind::LocalPrepare) {
            downloadQueue_.push_front(entry);
            break;
        }
        const std::uint64_t token = ++nextBackgroundToken_;
        backgroundTransfers_[token] = entry;
        backgroundByHash_[entry.sha256] = token;
        if (hasSource) {
            (void)local_.acquireAsync(token, toSpec(entry));
        } else {
            (void)remote_.acquireAsync(token, toSpec(entry));
        }
    }
    // 缓存已存在的条目一次性并入清单并落盘，避免逐个写文件占用界面线程。
    if (!adopted.empty()) {
        for (const MaterialEntry& entry : adopted) {
            commitDownload(entry);
        }
        (void)saveManifest();
        notifyLibrary();
    }
    if (downloadQueue_.empty() && backgroundTransfers_.empty() &&
        activeKind_ == ActiveKind::None) {
        notifyStatus("material library synchronized");
        notifyLibrary();
    }
}

void FileClient::cancelBackground(const std::string& materialHash)
{
    const auto found = backgroundByHash_.find(materialHash);
    if (found == backgroundByHash_.end()) {
        return;
    }
    const std::uint64_t token = found->second;
    backgroundByHash_.erase(found);
    backgroundTransfers_.erase(token);
    remote_.cancel(token);
    local_.cancel(token);
}

void FileClient::commitDownload(const MaterialEntry& entry)
{
    const auto found = std::find_if(manifest_.materials.begin(), manifest_.materials.end(),
                                    [&](const MaterialEntry& item) {
                                        return item.materialId == entry.materialId;
                                    });
    if (found == manifest_.materials.end()) {
        manifest_.materials.push_back(entry);
    } else {
        *found = entry;
    }
    std::sort(manifest_.materials.begin(), manifest_.materials.end(),
              [](const MaterialEntry& left, const MaterialEntry& right) {
                  return left.materialId < right.materialId;
              });
    if (findServerEntry(entry.sha256) != nullptr) {
        manifest_.libraryRevision = listRevision_;
    }
    // 清单落盘由调用方在完成通知后统一执行一次，避免逐个素材写文件卡住界面线程。
}

bool FileClient::saveManifest()
{
    std::string error;
    if (!manifestStore_.save(manifest_, error)) {
        notifyStatus("cannot save material manifest: " + error);
        return false;
    }
    return true;
}

bool FileClient::deleteCache(const std::string& requested)
{
    const std::string hash = lowerHash(requested);
    const std::string path = joinPath(cacheDirectory_, hash);
    if (std::remove(path.c_str()) == 0) {
        manifest_.pendingDeletes.erase(
            std::remove(manifest_.pendingDeletes.begin(), manifest_.pendingDeletes.end(), hash),
            manifest_.pendingDeletes.end());
        return true;
    }
    if (fileMissing(path)) {
        manifest_.pendingDeletes.erase(
            std::remove(manifest_.pendingDeletes.begin(), manifest_.pendingDeletes.end(), hash),
            manifest_.pendingDeletes.end());
        return true;
    }
    if (std::find(manifest_.pendingDeletes.begin(), manifest_.pendingDeletes.end(), hash) ==
        manifest_.pendingDeletes.end()) {
        manifest_.pendingDeletes.push_back(hash);
    }
    return false;
}

void FileClient::retryPendingDeletes()
{
    const std::vector<std::string> pending = manifest_.pendingDeletes;
    for (const std::string& hash : pending) {
        (void)deleteCache(hash);
    }
    (void)saveManifest();
}

bool FileClient::deleteMaterial(const std::string& materialHash)
{
    if (channel_ == nullptr || !channel_->isReady()) {
        return false;
    }
    protocol::MaterialDelete message;
    message.materialHash = materialHash;
    return channel_->send(message);
}

bool FileClient::selectMaterial(const std::string& materialHash)
{
    if (channel_ == nullptr || !channel_->isReady()) {
        return false;
    }
    protocol::MaterialSelect message;
    message.materialHash = materialHash;
    // 素材切换以播放列表索引为准：索引随请求上报，hash 只用于定位文件内容。
    const std::vector<MaterialView> views = materials();
    for (std::size_t i = 0; i < views.size(); ++i) {
        if (views[i].entry.sha256 == materialHash) {
            message.playlistIndex = static_cast<std::uint32_t>(i);
            break;
        }
    }
    return channel_->send(message);
}

bool FileClient::startUpload(const std::string& nativePath,
                             const std::string& materialId,
                             std::string& error)
{
    error.clear();
    std::string hash;
    std::uint64_t size = 0;
    if (!sdk::sha256File(nativePath, hash, size) || size == 0) {
        error = "cannot hash material file";
        return false;
    }
    return startUploadWithHash(nativePath, materialId, hash, size, error);
}

bool FileClient::startUploadWithHash(const std::string& nativePath,
                                     const std::string& materialId,
                                     const std::string& sha256,
                                     std::uint64_t sizeBytes,
                                     std::string& error)
{
    error.clear();
    if (channel_ == nullptr || !channel_->isReady() ||
        channel_->role() != protocol::Role::Host) {
        error = "host file channel is not ready";
        return false;
    }
    if (!safeMaterialId(materialId)) {
        error = "invalid material name";
        return false;
    }
    if (sha256.size() != 64 || sizeBytes == 0) {
        error = "invalid material hash or size";
        return false;
    }
    const std::string hash = lowerHash(sha256);
    if (uploads_.find(hash) != uploads_.end()) {
        error = "material upload already in progress";
        return false;
    }
    auto input = std::make_unique<std::ifstream>(nativePath, std::ios::binary);
    if (!*input) {
        error = "cannot open material file";
        return false;
    }

    protocol::MaterialBegin begin;
    begin.materialId = materialId;
    begin.materialHash = hash;
    begin.sizeBytes = sizeBytes;
    if (!channel_->send(begin)) {
        error = "cannot send material upload begin";
        return false;
    }

    UploadState state;
    state.file = std::move(input);
    state.path = nativePath;
    state.materialId = materialId;
    state.sizeBytes = sizeBytes;
    uploads_.emplace(hash, std::move(state));
    setSourcePath(materialId, nativePath);
    if (libraryListener_ != nullptr) {
        libraryListener_->onUploadProgress(hash, 0, sizeBytes);
    }
    return true;
}

bool FileClient::requestUploadPlan(const std::vector<protocol::MaterialBatchItem>& entries)
{
    if (channel_ == nullptr || !channel_->isReady() ||
        channel_->role() != protocol::Role::Host) {
        return false;
    }
    protocol::MaterialBatchManifest manifest;
    manifest.entries = entries;
    return channel_->send(manifest);
}

void FileClient::tick()
{
    if (uploads_.empty()) {
        return;
    }
    // 素材数量不设上限，但每个 tick 的总发送量仍有预算：
    // 否则发送队列会无限膨胀。预算按素材轮转分配，素材越多每轮分得越少。
    constexpr std::size_t kUploadBytesPerTick = 4u * 1024u * 1024u;
    std::size_t budget = kUploadBytesPerTick;

    std::vector<std::string> pending;
    pending.reserve(uploads_.size());
    for (const auto& item : uploads_) {
        if (!item.second.awaitingResult) {
            pending.push_back(item.first);
        }
    }
    if (pending.empty()) {
        return;
    }

    const std::size_t count = pending.size();
    const std::size_t start = uploadRotation_ % count;
    uploadRotation_ = start + 1;

    for (std::size_t index = 0; index < count && budget > 0; ++index) {
        const std::string& hash = pending[(start + index) % count];
        const auto found = uploads_.find(hash);
        if (found == uploads_.end() || found->second.awaitingResult) {
            continue;
        }
        UploadState& upload = found->second;
        const std::size_t chunkBytes = protocol::materialChunkSizeFor(upload.sizeBytes);
        bool aborted = false;
        for (;;) {
            if (budget == 0) {
                break;
            }
            std::vector<std::uint8_t> bytes(chunkBytes);
            upload.file->read(reinterpret_cast<char*>(bytes.data()),
                              static_cast<std::streamsize>(bytes.size()));
            const std::streamsize read = upload.file->gcount();
            if (read > 0) {
                bytes.resize(static_cast<std::size_t>(read));
                protocol::MaterialChunk chunk;
                chunk.materialHash = hash;
                chunk.offset = upload.offset;
                chunk.data = std::move(bytes);
                if (channel_ == nullptr || !channel_->send(chunk)) {
                    aborted = true;
                    break;
                }
                upload.offset += static_cast<std::uint64_t>(read);
                budget -= std::min<std::size_t>(budget, static_cast<std::size_t>(read));
                if (libraryListener_ != nullptr) {
                    libraryListener_->onUploadProgress(hash, upload.offset, upload.sizeBytes);
                }
            } else if (upload.offset != upload.sizeBytes) {
                aborted = true;
                break;
            }

            if (upload.offset == upload.sizeBytes) {
                protocol::MaterialEnd end;
                end.materialHash = hash;
                end.sizeBytes = upload.sizeBytes;
                if (channel_ == nullptr || !channel_->send(end)) {
                    aborted = true;
                    break;
                }
                upload.file.reset();
                upload.awaitingResult = true;
                notifyStatus("waiting for server to commit uploaded material");
                break;
            }
        }
        if (aborted) {
            const std::string message = "material upload send failed";
            uploads_.erase(found);
            notifyStatus(message);
            if (libraryListener_ != nullptr) {
                libraryListener_->onUploadAborted(hash, message);
            }
        }
    }
}

bool FileClient::cancelUpload()
{
    if (uploads_.empty()) {
        return false;
    }
    bool sent = false;
    if (channel_ != nullptr) {
        for (const auto& item : uploads_) {
            protocol::MaterialCancel message;
            message.materialHash = item.first;
            sent = channel_->send(message) || sent;
        }
    }
    resetUpload();
    notifyStatus("upload canceled");
    return sent;
}

void FileClient::resetUpload()
{
    uploads_.clear();
}

void FileClient::onMaterialOperationResult(const protocol::MaterialOperationResult& result)
{
    if (result.operation == protocol::MaterialOperation::Refresh) {
        collecting_ = false;
        if (!result.success) {
            notifyStatus(result.message);
        }
        return;
    }
    if (result.operation == protocol::MaterialOperation::Upload) {
        const auto found = uploads_.find(lowerHash(result.materialHash));
        if (found != uploads_.end()) {
            uploads_.erase(found);
        }
    }
    if (result.operation == protocol::MaterialOperation::Select && result.success) {
        currentHash_ = lowerHash(result.materialHash);
        notifyLibrary();
    }
    if (libraryListener_ != nullptr) {
        libraryListener_->onMaterialOperationResult(result);
    }
}

std::vector<MaterialView> FileClient::materials() const
{
    std::vector<MaterialView> views;
    views.reserve(serverMaterials_.size());
    for (const MaterialEntry& entry : serverMaterials_) {
        MaterialView view;
        view.entry = entry;
        view.current = entry.sha256 == currentHash_;
        const bool ready = std::any_of(manifest_.materials.begin(), manifest_.materials.end(),
                                       [&](const MaterialEntry& item) {
                                           return sameMaterial(item, entry);
                                       });
        if (ready) {
            view.cacheState = CacheState::Ready;
            view.downloadProgress = 100;
        } else if (backgroundByHash_.find(entry.sha256) != backgroundByHash_.end()) {
            std::uint64_t received = 0;
            std::uint64_t sizeBytes = 0;
            view.cacheState = CacheState::Downloading;
            if (remote_.progress(entry.sha256, received, sizeBytes) && sizeBytes != 0) {
                view.downloadProgress = static_cast<int>(
                    std::min<std::uint64_t>(99, received * 100 / sizeBytes));
            }
        } else if (downloadErrors_.find(entry.sha256) != downloadErrors_.end()) {
            view.cacheState = CacheState::Error;
        } else if (sourceAvailable_.find(entry.sha256) != sourceAvailable_.end()) {
            // 本地源目录已有文件但还没复制进缓存：启动阶段排队复制中。
            view.cacheState = CacheState::Downloading;
            view.downloadProgress = 0;
        }
        views.push_back(std::move(view));
    }
    return views;
}

void FileClient::notifyLibrary()
{
    if (libraryListener_ != nullptr) {
        libraryListener_->onLibraryChanged();
    }
}

void FileClient::notifyStatus(const std::string& message)
{
    syncStatus_ = message;
    if (libraryListener_ != nullptr) {
        libraryListener_->onLibraryStatus(message);
    }
}

} // namespace syncplayer::fileserver
