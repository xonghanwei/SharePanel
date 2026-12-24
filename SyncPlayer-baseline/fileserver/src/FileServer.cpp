#include "syncplayer/fileserver/FileServer.h"

#include <algorithm>
#include <chrono>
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
#  include <dirent.h>
#  include <sys/stat.h>
#  include <unistd.h>
#endif

#include "syncplayer/sdk/Sha256.h"

namespace syncplayer::fileserver {
namespace {

std::string joinPath(const std::string& directory, const std::string& name);

bool isDirectory(const std::string& path)
{
#if defined(_WIN32)
    const DWORD attributes = GetFileAttributesA(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES &&
        (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
#else
    struct stat info;
    return ::stat(path.c_str(), &info) == 0 && S_ISDIR(info.st_mode);
#endif
}

bool createDirectory(const std::string& path)
{
#if defined(_WIN32)
    return CreateDirectoryA(path.c_str(), nullptr) != 0 ||
        GetLastError() == ERROR_ALREADY_EXISTS;
#else
    return ::mkdir(path.c_str(), 0755) == 0 || errno == EEXIST;
#endif
}

bool createDirectories(const std::string& path)
{
    if (path.empty()) {
        return false;
    }
    if (isDirectory(path)) {
        return true;
    }
    const std::size_t slash = path.find_last_of("/\\");
    if (slash != std::string::npos && slash > 0) {
        const std::string parent = path.substr(0, slash);
        const bool driveRoot = parent.size() == 2 && parent[1] == ':';
        if (!driveRoot && !createDirectories(parent)) {
            return false;
        }
    }
    return createDirectory(path);
}

#if defined(_WIN32)
std::wstring widen(const std::string& value, UINT codePage)
{
    if (value.empty()) {
        return {};
    }
    const int size = MultiByteToWideChar(codePage, 0, value.data(),
                                         static_cast<int>(value.size()), nullptr, 0);
    if (size <= 0) {
        return {};
    }
    std::wstring result(static_cast<std::size_t>(size), L'\0');
    MultiByteToWideChar(codePage, 0, value.data(), static_cast<int>(value.size()),
                        result.data(), size);
    return result;
}

std::string narrow(const std::wstring& value, UINT codePage)
{
    if (value.empty()) {
        return {};
    }
    const int size = WideCharToMultiByte(codePage, 0, value.data(),
                                         static_cast<int>(value.size()), nullptr, 0,
                                         nullptr, nullptr);
    if (size <= 0) {
        return {};
    }
    std::string result(static_cast<std::size_t>(size), '\0');
    WideCharToMultiByte(codePage, 0, value.data(), static_cast<int>(value.size()),
                        result.data(), size, nullptr, nullptr);
    return result;
}
#endif

std::string nativeToUtf8(const std::string& value)
{
#if defined(_WIN32)
    return narrow(widen(value, CP_ACP), CP_UTF8);
#else
    return value;
#endif
}

std::string utf8ToNative(const std::string& value)
{
#if defined(_WIN32)
    return narrow(widen(value, CP_UTF8), CP_ACP);
#else
    return value;
#endif
}

struct ListedFile {
    std::string nativePath;
    std::string fileName;
    // 最后写入时间：大小相同的覆盖写也能被识别，避免漏同步。
    std::uint64_t mtime = 0;
};

bool listRegularFiles(const std::string& directory,
                      std::vector<ListedFile>& files,
                      std::string& error)
{
    files.clear();
    error.clear();
#if defined(_WIN32)
    WIN32_FIND_DATAA data{};
    HANDLE handle = FindFirstFileA(joinPath(directory, "*").c_str(), &data);
    if (handle == INVALID_HANDLE_VALUE) {
        if (GetLastError() == ERROR_FILE_NOT_FOUND) {
            return true;
        }
        error = "cannot enumerate material directory";
        return false;
    }
    do {
        if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            const std::string nativeName = data.cFileName;
            ULARGE_INTEGER stamp;
            stamp.LowPart = data.ftLastWriteTime.dwLowDateTime;
            stamp.HighPart = data.ftLastWriteTime.dwHighDateTime;
            files.push_back(ListedFile{joinPath(directory, nativeName),
                                       nativeToUtf8(nativeName), stamp.QuadPart});
        }
    } while (FindNextFileA(handle, &data));
    const DWORD enumerationError = GetLastError();
    FindClose(handle);
    if (enumerationError != ERROR_NO_MORE_FILES) {
        error = "cannot enumerate material directory";
        return false;
    }
    return true;
#else
    DIR* stream = opendir(directory.c_str());
    if (stream == nullptr) {
        error = "cannot enumerate material directory";
        return false;
    }
    while (dirent* item = readdir(stream)) {
        const std::string name = item->d_name;
        const std::string path = joinPath(directory, name);
        struct stat info;
        if (::stat(path.c_str(), &info) == 0 && S_ISREG(info.st_mode)) {
            files.push_back(ListedFile{path, name,
                                       static_cast<std::uint64_t>(info.st_mtime)});
        }
    }
    closedir(stream);
    return true;
#endif
}

bool copyNativeFile(const std::string& source, const std::string& target)
{
#if defined(_WIN32)
    return CopyFileA(source.c_str(), target.c_str(), FALSE) != 0;
#else
    std::ifstream input(source, std::ios::binary);
    std::ofstream output(target, std::ios::binary | std::ios::trunc);
    if (!input || !output) {
        return false;
    }
    output << input.rdbuf();
    output.flush();
    return static_cast<bool>(output);
#endif
}

bool removeNativeFile(const std::string& path)
{
#if defined(_WIN32)
    return DeleteFileA(path.c_str()) != 0 || GetLastError() == ERROR_FILE_NOT_FOUND;
#else
    return ::unlink(path.c_str()) == 0 || errno == ENOENT;
#endif
}

std::uint64_t fileSizeBytes(const std::string& path)
{
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    if (!input) {
        return 0;
    }
    const std::streamoff size = input.tellg();
    return size <= 0 ? 0 : static_cast<std::uint64_t>(size);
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

std::string filesPath(const std::string& root)
{
    return joinPath(root, "files");
}

std::string objectsPath(const std::string& root)
{
    return joinPath(root, "objects");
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

std::string lowerHash(std::string hash)
{
    for (char& character : hash) {
        if (character >= 'A' && character <= 'F') {
            character = static_cast<char>(character - 'A' + 'a');
        }
    }
    return hash;
}

// 默认灯光 id：文件名去掉最后一个扩展名（例如 foo.artrec -> foo）。
// 实际项目以服务端灯光注册表为准时，通过 setLightingIdResolver 替换。
std::string defaultLightingId(const std::string& fileName)
{
    const std::size_t dot = fileName.find_last_of('.');
    if (dot == std::string::npos || dot == 0) {
        return fileName;
    }
    return fileName.substr(0, dot);
}

} // namespace

FileServer::FileServer(std::string rootDirectory, IManifestStore& manifestStore)
    : rootDirectory_(std::move(rootDirectory))
    , objects_(objectsPath(rootDirectory_))
    , lightingIdResolver_(&defaultLightingId)
{
    material_.rootDirectory = rootDirectory_;
    material_.store = &manifestStore;
    lighting_.rootDirectory = joinPath(rootDirectory_, "lighting");
    lighting_.store = nullptr;
}

FileServer::FileServer(std::string rootDirectory,
                       IManifestStore& manifestStore,
                       IManifestStore& lightingManifestStore)
    : rootDirectory_(std::move(rootDirectory))
    , objects_(objectsPath(rootDirectory_))
    , lightingIdResolver_(&defaultLightingId)
{
    material_.rootDirectory = rootDirectory_;
    material_.store = &manifestStore;
    lighting_.rootDirectory = joinPath(rootDirectory_, "lighting");
    lighting_.store = &lightingManifestStore;
}

FileServer::~FileServer()
{
    alive_->store(false);
    {
        std::lock_guard<std::mutex> lock(downloadMutex_);
        downloadStop_ = true;
    }
    downloadCv_.notify_all();
    if (downloadThread_.joinable()) {
        downloadThread_.join();
    }
}

void FileServer::setPost(PostFn post)
{
    post_ = std::move(post);
    if (post_ && !downloadThread_.joinable()) {
        downloadStop_ = false;
        downloadThread_ = std::thread([this] { downloadWorkerLoop(); });
    }
}

void FileServer::setLightingIdResolver(LightingIdResolver resolver)
{
    lightingIdResolver_ = resolver ? std::move(resolver) : &defaultLightingId;
}

std::string FileServer::resolveLightingId(const std::string& fileName) const
{
    if (!lightingIdResolver_) {
        return defaultLightingId(fileName);
    }
    std::string id = lightingIdResolver_(fileName);
    if (id.empty()) {
        id = defaultLightingId(fileName);
    }
    return id;
}

bool FileServer::importMaterialFile(const std::string& nativePath,
                                    const std::string& materialId,
                                    MaterialEntry& entry,
                                    std::string& error)
{
    error.clear();
    if (!safeMaterialId(materialId)) {
        error = "unsafe material name: " + materialId;
        return false;
    }
    const std::uint64_t sourceSize = fileSizeBytes(nativePath);
    if (sourceSize == 0) {
        error = materialId + ": material file is empty or unreadable";
        return false;
    }
    const std::string filesDirectory = filesPath(material_.rootDirectory);
    if (!createDirectories(filesDirectory)) {
        error = "cannot create material folder";
        return false;
    }
    const std::string target = joinPath(filesDirectory, utf8ToNative(materialId));
    if (target != nativePath) {
        const std::uint64_t targetSize = fileSizeBytes(target);
        if (targetSize != 0) {
            if (targetSize != sourceSize) {
                error = "material name already exists: " + materialId;
                return false;
            }
        } else if (!copyNativeFile(nativePath, target)) {
            error = "cannot copy material into library folder";
            return false;
        }
    }
    return prepareMaterial(target, materialId, entry, error);
}

bool FileServer::prepareMaterial(const std::string& nativePath,
                                 const std::string& materialId,
                                 MaterialEntry& entry,
                                 std::string& error)
{
    error.clear();
    if (!safeMaterialId(materialId)) {
        error = "unsafe material name: " + materialId;
        return false;
    }
    material::StoredMaterial stored;
    if (!objects_.importFile(nativePath, materialId, stored, error)) {
        return false;
    }
    if (stored.sizeBytes == 0) {
        error = materialId + ": empty material is not supported";
        return false;
    }
    entry = MaterialEntry{stored.materialId, lowerHash(stored.sha256), stored.sizeBytes};
    return true;
}

bool FileServer::commitMaterials(std::vector<MaterialEntry> entries, std::string& error)
{
    error.clear();
    std::vector<MaterialEntry> next = material_.manifest.materials;
    bool changed = false;
    for (MaterialEntry& entry : entries) {
        entry.sha256 = lowerHash(entry.sha256);
        if (std::any_of(next.begin(), next.end(), [&](const MaterialEntry& item) {
                return item.sha256 == entry.sha256;
            })) {
            continue; // 同一内容已存在，直接跳过
        }
        if (std::any_of(next.begin(), next.end(), [&](const MaterialEntry& item) {
                return item.materialId == entry.materialId;
            })) {
            error = "material name already exists: " + entry.materialId;
            return false;
        }
        next.push_back(std::move(entry));
        changed = true;
    }
    if (!changed) {
        return true;
    }
    std::sort(next.begin(), next.end(), [](const MaterialEntry& left, const MaterialEntry& right) {
        return left.materialId < right.materialId;
    });
    if (!publishManifest(material_, std::move(next), error)) {
        return false;
    }
    // 服务端导入/提交素材后立即通知所有已连接客户端，与播放状态无关。
    notifyChanged();
    return true;
}

void FileServer::enqueueDownload(DownloadJob job)
{
    {
        std::lock_guard<std::mutex> lock(downloadMutex_);
        downloadJobs_.push_back(std::move(job));
    }
    downloadCv_.notify_one();
}

void FileServer::downloadWorkerLoop()
{
    for (;;) {
        DownloadJob job;
        {
            std::unique_lock<std::mutex> lock(downloadMutex_);
            downloadCv_.wait(lock, [this] { return downloadStop_ || !downloadJobs_.empty(); });
            if (downloadStop_ && downloadJobs_.empty()) {
                return;
            }
            job = std::move(downloadJobs_.front());
            downloadJobs_.pop_front();
        }

        protocol::MaterialData data;
        data.auth = job.auth;
        data.materialHash = job.hash;
        data.offset = job.offset;
        std::string error;
        const bool ok = objects_.read(job.hash, job.offset, job.maxBytes,
                                      data.data, data.last, error);
        const auto alive = alive_;
        const PostFn post = post_;
        if (!alive->load() || !post) {
            return;
        }
        post([this, alive, post, job = std::move(job), data = std::move(data), ok,
              error = std::move(error)]() mutable {
            if (!alive->load()) {
                return;
            }
            if (!ok) {
                sendError(job.roomId, job.role, job.sessionId,
                          protocol::ErrorCode::NotFound, error);
                return;
            }
            const DownloadKey key{job.roomId, job.sessionId};
            if (data.last) {
                const auto active = activeDownloads_.find(key);
                if (active != activeDownloads_.end()) {
                    active->second.erase(job.hash);
                    if (active->second.empty()) {
                        activeDownloads_.erase(active);
                    }
                }
            } else {
                activeDownloads_[key].insert(job.hash);
            }
            if (send_) {
                (void)send_(job.roomId, job.role, job.sessionId, data);
            }
        });
    }
}

void FileServer::setCallbacks(SendFn send, BroadcastFn broadcast, InUseFn inUse)
{
    send_ = std::move(send);
    broadcast_ = std::move(broadcast);
    inUse_ = std::move(inUse);
}

void FileServer::setListRefreshGuard(ListRefreshGuard guard)
{
    listRefreshGuard_ = std::move(guard);
}

bool FileServer::start(std::string& error)
{
    std::string loadError;
    material_.manifest = ManifestData{};
    if (!material_.store->load(material_.manifest, loadError)) {
        lastError_ = "catalog load failed: " + loadError;
        material_.manifest = ManifestData{};
    }
    if (lighting_.store != nullptr) {
        std::string lightingError;
        lighting_.manifest = ManifestData{};
        if (!lighting_.store->load(lighting_.manifest, lightingError)) {
            lastError_ = "lighting catalog load failed: " + lightingError;
            lighting_.manifest = ManifestData{};
        }
    }
    if (!rescan(error)) {
        return false;
    }
    if (lighting_.store != nullptr) {
        std::string lightingScanError;
        if (!rescanLighting(lightingScanError) && error.empty()) {
            error = lightingScanError;
            return false;
        }
    }
    return true;
}

const MaterialEntry* FileServer::findIn(const Dataset& dataset, const std::string& hash) const
{
    const std::string normalized = lowerHash(hash);
    const auto found = std::find_if(dataset.manifest.materials.begin(),
                                    dataset.manifest.materials.end(),
                                    [&](const MaterialEntry& entry) {
                                        return entry.sha256 == normalized;
                                    });
    return found == dataset.manifest.materials.end() ? nullptr : &*found;
}

const MaterialEntry* FileServer::find(const std::string& materialHash) const
{
    return findIn(material_, materialHash);
}

const MaterialEntry* FileServer::findLighting(const std::string& materialHash) const
{
    return findIn(lighting_, materialHash);
}

const MaterialEntry* FileServer::findAny(const std::string& materialHash) const
{
    if (const MaterialEntry* entry = find(materialHash)) {
        return entry;
    }
    return findLighting(materialHash);
}

bool FileServer::rescan(std::string& error)
{
    return rescanDataset(material_, false, error);
}

bool FileServer::rescanLighting(std::string& error)
{
    if (lighting_.store == nullptr) {
        error.clear();
        return true;
    }
    return rescanDataset(lighting_, true, error);
}

bool FileServer::rescanDataset(Dataset& dataset, bool lighting, std::string& error)
{
    error.clear();
    lastError_.clear();
    const std::string filesDirectory = filesPath(dataset.rootDirectory);
    if (!createDirectories(filesDirectory) || !createDirectories(objectsPath(rootDirectory_))) {
        error = "cannot create material library directories";
        lastError_ = error;
        return false;
    }

    std::vector<MaterialEntry> scanned;
    std::vector<std::string> problems;
    std::vector<ListedFile> files;
    std::string listError;
    if (!listRegularFiles(filesDirectory, files, listError)) {
        problems.push_back(listError);
    }
    for (const ListedFile& file : files) {
        const std::string& fileName = file.fileName;
        if (!safeMaterialId(fileName)) {
            problems.push_back("unsafe material name: " + fileName);
            continue;
        }
        const std::string entryId = lighting ? resolveLightingId(fileName) : fileName;
        if (!safeMaterialId(entryId)) {
            problems.push_back("unsafe lighting id: " + entryId);
            continue;
        }
        // 清单里已有同名同大小且对象仍在：直接复用，避免启动时整库重新复制与哈希。
        const auto known = std::find_if(dataset.manifest.materials.begin(),
                                        dataset.manifest.materials.end(),
                                        [&](const MaterialEntry& item) {
                                            return item.materialId == entryId;
                                        });
        if (known != dataset.manifest.materials.end() &&
            known->sizeBytes == fileSizeBytes(file.nativePath) && objects_.has(known->sha256)) {
            dataset.folderMtimes[fileName] = file.mtime;
            scanned.push_back(*known);
            continue;
        }
        material::StoredMaterial stored;
        std::string importError;
        if (!objects_.importFile(file.nativePath, entryId, stored, importError)) {
            problems.push_back(entryId + ": " + importError);
            continue;
        }
        if (stored.sizeBytes == 0) {
            problems.push_back(entryId + ": empty material is not supported");
            continue;
        }
        dataset.folderMtimes[fileName] = file.mtime;
        MaterialEntry entry{entryId, lowerHash(stored.sha256), stored.sizeBytes};
        if (std::any_of(scanned.begin(), scanned.end(), [&](const MaterialEntry& item) {
                return item.materialId == entry.materialId;
            })) {
            problems.push_back("duplicate material name: " + entryId);
            continue;
        }
        scanned.push_back(std::move(entry));
    }

    std::vector<MaterialEntry> next;
    for (MaterialEntry& entry : scanned) {
        const auto previous = std::find_if(dataset.manifest.materials.begin(),
                                           dataset.manifest.materials.end(),
                                           [&](const MaterialEntry& item) {
                                               return item.materialId == entry.materialId;
                                            });
        if (previous != dataset.manifest.materials.end() && previous->sha256 != entry.sha256 &&
            ((inUse_ && inUse_(previous->sha256)) ||
             objects_.hasActiveUpload(previous->sha256) || downloadInUse(previous->sha256))) {
            next.push_back(*previous);
            problems.push_back("material changed while in use: " + entry.materialId);
            continue;
        }
        next.push_back(std::move(entry));
    }
    for (const MaterialEntry& previous : dataset.manifest.materials) {
        const auto found = std::find_if(next.begin(), next.end(), [&](const MaterialEntry& item) {
            return item.materialId == previous.materialId;
        });
        if (found == next.end() &&
            ((inUse_ && inUse_(previous.sha256)) ||
             objects_.hasActiveUpload(previous.sha256) || downloadInUse(previous.sha256))) {
            next.push_back(previous);
            problems.push_back("material missing while in use: " + previous.materialId);
        }
    }

    std::sort(next.begin(), next.end(), [](const MaterialEntry& left, const MaterialEntry& right) {
        return left.materialId < right.materialId;
    });
    bool changed = dataset.manifest.libraryRevision == 0 ||
        next.size() != dataset.manifest.materials.size();
    if (!changed) {
        for (std::size_t index = 0; index < next.size(); ++index) {
            if (!sameMaterial(next[index], dataset.manifest.materials[index])) {
                changed = true;
                break;
            }
        }
    }
    if (changed) {
        std::string saveError;
        if (!publishManifest(dataset, next, saveError)) {
            problems.push_back(saveError);
        } else {
            notifyChanged();
        }
    }

    if (!problems.empty()) {
        error = problems.front();
        lastError_ = error;
        return false;
    }
    return true;
}

bool FileServer::syncFromFolder(std::string& error)
{
    return syncDataset(material_, false, error);
}

bool FileServer::syncLightingFromFolder(std::string& error)
{
    if (lighting_.store == nullptr) {
        error.clear();
        return true;
    }
    return syncDataset(lighting_, true, error);
}

bool FileServer::syncDataset(Dataset& dataset, bool lighting, std::string& error)
{
    error.clear();
    lastError_.clear();
    const std::string filesDirectory = filesPath(dataset.rootDirectory);
    if (!createDirectories(filesDirectory) || !createDirectories(objectsPath(rootDirectory_))) {
        error = "cannot create material library directories";
        lastError_ = error;
        return false;
    }

    std::vector<ListedFile> files;
    std::string listError;
    if (!listRegularFiles(filesDirectory, files, listError)) {
        error = listError;
        lastError_ = error;
        return false;
    }

    const std::vector<MaterialEntry> previousEntries = dataset.manifest.materials;
    std::vector<MaterialEntry> next;
    std::vector<std::string> problems;
    for (const ListedFile& file : files) {
        const std::string& fileName = file.fileName;
        if (!safeMaterialId(fileName)) {
            problems.push_back("unsafe material name: " + fileName);
            continue;
        }
        const std::string entryId = lighting ? resolveLightingId(fileName) : fileName;
        if (!safeMaterialId(entryId)) {
            problems.push_back("unsafe lighting id: " + entryId);
            continue;
        }
        const std::uint64_t sizeBytes = fileSizeBytes(file.nativePath);
        const auto existing =
            std::find_if(previousEntries.begin(), previousEntries.end(),
                         [&](const MaterialEntry& item) { return item.materialId == entryId; });
        // 名称、大小、修改时间都没变：直接复用原条目，不做多余哈希。
        // 修改时间未知（例如刚重启还没有基线）时退回“名称 + 大小”判断。
        const auto knownMtime = dataset.folderMtimes.find(fileName);
        const bool mtimeUnchanged = file.mtime == 0 ||
            knownMtime == dataset.folderMtimes.end() || knownMtime->second == file.mtime;
        if (existing != previousEntries.end() && existing->sizeBytes == sizeBytes &&
            mtimeUnchanged) {
            dataset.folderMtimes[fileName] = file.mtime;
            next.push_back(*existing);
            continue;
        }
        material::StoredMaterial stored;
        std::string importError;
        if (!objects_.importFile(file.nativePath, entryId, stored, importError)) {
            problems.push_back(entryId + ": " + importError);
            continue;
        }
        if (stored.sizeBytes == 0) {
            problems.push_back(entryId + ": empty material is not supported");
            continue;
        }
        dataset.folderMtimes[fileName] = file.mtime;
        next.push_back(
            MaterialEntry{entryId, lowerHash(stored.sha256), stored.sizeBytes});
    }

    // 目录里已不存在的素材自动下架；正在使用或正在上传的先保留（仅素材数据集）。
    for (const MaterialEntry& previous : previousEntries) {
        const auto found = std::find_if(next.begin(), next.end(), [&](const MaterialEntry& item) {
            return item.materialId == previous.materialId;
        });
        if (found != next.end()) {
            continue;
        }
        if (!lighting &&
            ((inUse_ && inUse_(previous.sha256)) || objects_.hasActiveUpload(previous.sha256) ||
             downloadInUse(previous.sha256))) {
            next.push_back(previous);
            problems.push_back("material missing while in use: " + previous.materialId);
        }
    }

    // 清理已不在目录里的修改时间基线，避免重启前的旧记录误判。
    for (auto it = dataset.folderMtimes.begin(); it != dataset.folderMtimes.end();) {
        const bool stillListed =
            std::any_of(files.begin(), files.end(), [&](const ListedFile& file) {
                return file.fileName == it->first;
            });
        if (stillListed) {
            ++it;
        } else {
            it = dataset.folderMtimes.erase(it);
        }
    }

    std::sort(next.begin(), next.end(), [](const MaterialEntry& left, const MaterialEntry& right) {
        return left.materialId < right.materialId;
    });

    bool changed = dataset.manifest.libraryRevision == 0 ||
        next.size() != dataset.manifest.materials.size();
    if (!changed) {
        for (std::size_t index = 0; index < next.size(); ++index) {
            if (!sameMaterial(next[index], dataset.manifest.materials[index])) {
                changed = true;
                break;
            }
        }
    }
    if (changed) {
        std::string saveError;
        if (!publishManifest(dataset, next, saveError)) {
            problems.push_back(saveError);
        } else {
            // 清掉已下架且不再被引用的对象文件。
            for (const MaterialEntry& previous : previousEntries) {
                const bool stillUsed =
                    std::any_of(dataset.manifest.materials.begin(),
                                dataset.manifest.materials.end(),
                                [&](const MaterialEntry& item) {
                                    return item.sha256 == previous.sha256;
                                });
                if (!stillUsed) {
                    std::string removeError;
                    (void)removeObjectIfUnreferenced(previous.sha256, removeError);
                }
            }
            notifyChanged();
        }
    }

    if (!problems.empty()) {
        error = problems.front();
        lastError_ = error;
        return false;
    }
    return true;
}

bool FileServer::publishManifest(Dataset& dataset, std::vector<MaterialEntry> entries,
                                 std::string& error)
{
    if (dataset.store == nullptr) {
        return true;
    }
    ManifestData next = dataset.manifest;
    next.schemaVersion = 1;
    next.materials = std::move(entries);
    ++next.libraryRevision;
    if (!dataset.store->save(next, error)) {
        return false;
    }
    dataset.manifest = std::move(next);
    return true;
}

void FileServer::notifyChanged()
{
    if (broadcast_) {
        protocol::MaterialListChanged changed;
        // ListChanged 不带 kind，两个数据集各自刷新时都以此触发重新拉取。
        changed.revision = material_.manifest.libraryRevision;
        broadcast_(changed);
    }
}

void FileServer::sendOperation(protocol::RoomId roomId,
                               protocol::Role role,
                               protocol::Guid sessionId,
                               protocol::MaterialOperation operation,
                               const std::string& hash,
                               bool success,
                               const std::string& message)
{
    if (!send_) {
        return;
    }
    protocol::MaterialOperationResult result;
    result.operation = operation;
    result.materialHash = hash;
    result.success = success;
    result.message = message;
    (void)send_(roomId, role, sessionId, result);
}

void FileServer::sendError(protocol::RoomId roomId,
                           protocol::Role role,
                           protocol::Guid sessionId,
                           protocol::ErrorCode code,
                           const std::string& message)
{
    if (!send_) {
        return;
    }
    protocol::ErrorReply error;
    error.code = code;
    error.message = message;
    (void)send_(roomId, role, sessionId, error);
}

bool FileServer::downloadInUse(const std::string& hash) const
{
    return std::any_of(activeDownloads_.begin(), activeDownloads_.end(), [&](const auto& item) {
        return item.second.count(hash) != 0;
    });
}

bool FileServer::removeObjectIfUnreferenced(const std::string& hash, std::string& error)
{
    const auto referencedIn = [&](const Dataset& dataset) {
        return std::any_of(dataset.manifest.materials.begin(),
                           dataset.manifest.materials.end(),
                           [&](const MaterialEntry& entry) { return entry.sha256 == hash; });
    };
    const bool referenced = referencedIn(material_) || referencedIn(lighting_);
    return referenced || objects_.remove(hash, error);
}

bool FileServer::deleteMaterial(const std::string& sha256, std::string& error)
{
    const std::string hash = lowerHash(sha256);
    const auto found = std::find_if(material_.manifest.materials.begin(),
                                    material_.manifest.materials.end(),
                                    [&](const MaterialEntry& entry) {
                                        return entry.sha256 == hash;
                                    });
    if (found == material_.manifest.materials.end()) {
        error = "material not found";
        return false;
    }
    if ((inUse_ && inUse_(hash)) || objects_.hasActiveUpload(hash) || downloadInUse(hash)) {
        error = "material is in use";
        return false;
    }

    const std::string original =
        joinPath(filesPath(material_.rootDirectory), utf8ToNative(found->materialId));
    if (!removeNativeFile(original)) {
        error = "cannot remove original material file";
        return false;
    }
    std::vector<MaterialEntry> next = material_.manifest.materials;
    next.erase(std::remove_if(next.begin(), next.end(), [&](const MaterialEntry& entry) {
        return entry.sha256 == hash;
    }), next.end());
    if (!publishManifest(material_, next, error)) {
        return false;
    }
    (void)removeObjectIfUnreferenced(hash, error);
    notifyChanged();
    return true;
}

bool FileServer::deleteEntry(const std::string& materialId, std::string& error)
{
    error.clear();
    if (materialId.empty()) {
        error = "entry id is empty";
        return false;
    }
    // 素材数据集优先：条目 id 即素材文件名。
    const auto materialIt =
        std::find_if(material_.manifest.materials.begin(), material_.manifest.materials.end(),
                     [&](const MaterialEntry& entry) {
                         return entry.materialId == materialId;
                     });
    if (materialIt != material_.manifest.materials.end()) {
        const std::string hash = materialIt->sha256;
        if ((inUse_ && inUse_(hash)) || objects_.hasActiveUpload(hash) || downloadInUse(hash)) {
            error = "material is in use";
            return false;
        }
        const std::string original =
            joinPath(filesPath(material_.rootDirectory), utf8ToNative(materialId));
        if (!removeNativeFile(original)) {
            error = "cannot remove original material file";
            return false;
        }
        std::vector<MaterialEntry> next = material_.manifest.materials;
        next.erase(std::remove_if(next.begin(), next.end(), [&](const MaterialEntry& entry) {
            return entry.materialId == materialId;
        }), next.end());
        if (!publishManifest(material_, next, error)) {
            return false;
        }
        (void)removeObjectIfUnreferenced(hash, error);
        notifyChanged();
        return true;
    }
    if (lighting_.store != nullptr) {
        const auto lightingIt =
            std::find_if(lighting_.manifest.materials.begin(),
                         lighting_.manifest.materials.end(),
                         [&](const MaterialEntry& entry) {
                             return entry.materialId == materialId;
                         });
        if (lightingIt != lighting_.manifest.materials.end()) {
            // 只删 catalog 条目；物理文件与素材/灯光关联由灯光注册表负责。
            const std::string hash = lightingIt->sha256;
            std::vector<MaterialEntry> next = lighting_.manifest.materials;
            next.erase(std::remove_if(next.begin(), next.end(),
                                      [&](const MaterialEntry& entry) {
                                          return entry.materialId == materialId;
                                      }),
                       next.end());
            if (!publishManifest(lighting_, next, error)) {
                return false;
            }
            // 仅当两个库都不再引用该 SHA 时才回收对象文件。
            (void)removeObjectIfUnreferenced(hash, error);
            notifyChanged();
            return true;
        }
    }
    error = "material not found";
    return false;
}

bool FileServer::deleteLightingEntry(const std::string& entryId, std::string& error)
{
    error.clear();
    if (lighting_.store == nullptr) {
        error = "lighting library is unavailable";
        return false;
    }
    const auto it =
        std::find_if(lighting_.manifest.materials.begin(), lighting_.manifest.materials.end(),
                     [&](const MaterialEntry& entry) {
                         return entry.materialId == entryId;
                     });
    if (it == lighting_.manifest.materials.end()) {
        error = "lighting entry not found";
        return false;
    }
    const std::string hash = it->sha256;
    std::vector<MaterialEntry> next = lighting_.manifest.materials;
    next.erase(std::remove_if(next.begin(), next.end(), [&](const MaterialEntry& entry) {
        return entry.materialId == entryId;
    }), next.end());
    if (!publishManifest(lighting_, next, error)) {
        return false;
    }
    (void)removeObjectIfUnreferenced(hash, error);
    notifyChanged();
    return true;
}

bool FileServer::handleMessage(protocol::RoomId roomId,
                               protocol::Role role,
                               protocol::Guid sessionId,
                               const protocol::Message& message)
{
    if (const auto* request = std::get_if<protocol::MaterialListRequest>(&message)) {
        // 刷新入口：offset==0 视为一次刷新/列表重拉；播放/暂停中直接拒绝并回明确原因。
        // R-11/R-20：刷新入口一律拦截（kind=1 灯光清单、分页 offset>0 同样不得绕过）。
        // roomId==0 是进房前的全局素材同步会话，不属于任何房间，不受房内刷新节流限制。
        if (roomId != 0 && listRefreshGuard_) {
            std::string reason;
            if (!listRefreshGuard_(reason)) {
                protocol::MaterialOperationResult result;
                result.operation = protocol::MaterialOperation::Refresh;
                result.success = false;
                result.message = reason;
                if (send_) {
                    (void)send_(roomId, role, sessionId, result);
                }
                return true;
            }
        }
        const bool lighting = request->kind == protocol::kFileKindLighting;
        Dataset& dataset = lighting ? lighting_ : material_;
        protocol::MaterialList response;
        response.revision = dataset.manifest.libraryRevision;
        response.offset = request->offset;
        response.kind = request->kind;
        const bool enabled = !lighting || lighting_.store != nullptr;
        if (enabled && request->offset < dataset.manifest.materials.size()) {
            const std::size_t begin = request->offset;
            const std::size_t count = std::min<std::size_t>(
                protocol::kMaterialListPageSize, dataset.manifest.materials.size() - begin);
            response.entries.reserve(count);
            for (std::size_t index = 0; index < count; ++index) {
                const MaterialEntry& entry = dataset.manifest.materials[begin + index];
                response.entries.push_back(
                    protocol::MaterialListEntry{entry.materialId, entry.sha256, entry.sizeBytes});
            }
        }
        const std::size_t total = enabled ? dataset.manifest.materials.size() : 0;
        response.last = response.offset + response.entries.size() >= total;
        if (send_) {
            (void)send_(roomId, role, sessionId, response);
        }
        return true;
    }

    if (const auto* batch = std::get_if<protocol::MaterialBatchManifest>(&message)) {
        if (role != protocol::Role::Host) {
            return true;
        }
        // 一次性回执整批缺失项：已入库或对象库已有同一内容的不再传输。
        protocol::MaterialBatchPlan plan;
        plan.total = static_cast<std::uint32_t>(batch->entries.size());
        std::set<std::string> reported;
        for (const protocol::MaterialBatchItem& item : batch->entries) {
            const std::string hash = lowerHash(item.materialHash);
            if (!sdk::isSha256Hex(hash)) {
                continue;
            }
            if (find(hash) != nullptr || objects_.has(hash)) {
                continue;
            }
            if (reported.insert(hash).second) {
                plan.missingHashes.push_back(hash);
            }
        }
        if (send_) {
            (void)send_(roomId, role, sessionId, plan);
        }
        return true;
    }

    if (const auto* begin = std::get_if<protocol::MaterialBegin>(&message)) {
        if (role != protocol::Role::Host) {
            sendOperation(roomId, role, sessionId, protocol::MaterialOperation::Upload,
                          begin->materialHash, false, "host role required");
            return true;
        }
        if (!safeMaterialId(begin->materialId)) {
            sendOperation(roomId, role, sessionId, protocol::MaterialOperation::Upload,
                          begin->materialHash, false, "invalid material name");
            return true;
        }
        const auto sameName = std::find_if(material_.manifest.materials.begin(),
                                           material_.manifest.materials.end(),
                                           [&](const MaterialEntry& entry) {
                                               return entry.materialId == begin->materialId;
                                           });
        if (sameName != material_.manifest.materials.end() &&
            sameName->sha256 != lowerHash(begin->materialHash)) {
            sendOperation(roomId, role, sessionId, protocol::MaterialOperation::Upload,
                          begin->materialHash, false,
                          "material name exists with different content; delete it first");
            return true;
        }
        std::string error;
        if (!objects_.beginUpload(roomId, begin->materialHash, begin->sizeBytes, error)) {
            sendOperation(roomId, role, sessionId, protocol::MaterialOperation::Upload,
                          begin->materialHash, false, error);
            return true;
        }
        pendingUploadIds_[UploadKey{roomId, sessionId, lowerHash(begin->materialHash)}] =
            begin->materialId;
        return true;
    }

    if (const auto* chunk = std::get_if<protocol::MaterialChunk>(&message)) {
        if (role != protocol::Role::Host) {
            return true;
        }
        std::string error;
        if (!objects_.appendUpload(roomId, chunk->materialHash, chunk->offset,
                                   protocol::ByteView(chunk->data), error)) {
            std::string cancelError;
            (void)objects_.cancelUpload(roomId, chunk->materialHash, cancelError);
            pendingUploadIds_.erase(
                UploadKey{roomId, sessionId, lowerHash(chunk->materialHash)});
            sendOperation(roomId, role, sessionId, protocol::MaterialOperation::Upload,
                          chunk->materialHash, false, error);
        }
        return true;
    }

    if (const auto* end = std::get_if<protocol::MaterialEnd>(&message)) {
        if (role != protocol::Role::Host) {
            return true;
        }
        const std::string hash = lowerHash(end->materialHash);
        const UploadKey key{roomId, sessionId, hash};
        std::string error;
        if (!objects_.finishUpload(roomId, end->materialHash, end->sizeBytes, error)) {
            pendingUploadIds_.erase(key);
            sendOperation(roomId, role, sessionId, protocol::MaterialOperation::Upload,
                          end->materialHash, false, error);
            return true;
        }
        const auto id = pendingUploadIds_.find(key);
        if (id == pendingUploadIds_.end() || !safeMaterialId(id->second)) {
            pendingUploadIds_.erase(key);
            sendOperation(roomId, role, sessionId, protocol::MaterialOperation::Upload,
                          end->materialHash, false, "missing upload material name");
            return true;
        }
        const std::string materialId = id->second;
        pendingUploadIds_.erase(id);
        const std::string source = joinPath(objectsPath(rootDirectory_), hash);
        const std::string target =
            joinPath(filesPath(material_.rootDirectory), utf8ToNative(materialId));
        if (!copyNativeFile(source, target)) {
            sendOperation(roomId, role, sessionId, protocol::MaterialOperation::Upload,
                          hash, false, "cannot publish original material file");
            return true;
        }

        std::vector<MaterialEntry> next = material_.manifest.materials;
        const auto existing = std::find_if(next.begin(), next.end(), [&](const MaterialEntry& entry) {
            return entry.materialId == materialId;
        });
        const MaterialEntry uploaded{materialId, hash, end->sizeBytes};
        if (existing == next.end()) {
            next.push_back(uploaded);
        } else {
            *existing = uploaded;
        }
        std::sort(next.begin(), next.end(), [](const MaterialEntry& left, const MaterialEntry& right) {
            return left.materialId < right.materialId;
        });
        if (!publishManifest(material_, next, error)) {
            sendOperation(roomId, role, sessionId, protocol::MaterialOperation::Upload,
                          hash, false, error);
            return true;
        }
        sendOperation(roomId, role, sessionId, protocol::MaterialOperation::Upload,
                      hash, true, "uploaded");
        notifyChanged();
        return true;
    }

    if (const auto* request = std::get_if<protocol::MaterialRequest>(&message)) {
        const DownloadKey key{roomId, sessionId};
        const std::string hash = lowerHash(request->materialHash);
        // 下载按内容哈希，对象库在两个数据集间共用。
        if (findAny(hash) == nullptr) {
            sendError(roomId, role, sessionId, protocol::ErrorCode::NotFound,
                      "material is not in library");
            return true;
        }
        if (post_) {
            // 读文件放到独立分发线程，避免大素材传输卡住服务端界面。
            enqueueDownload(DownloadJob{roomId, role, sessionId, request->auth, hash,
                                        request->offset, request->maxBytes});
            return true;
        }
        protocol::MaterialData data;
        data.auth = request->auth;
        data.materialHash = hash;
        data.offset = request->offset;
        std::string error;
        if (!objects_.read(hash, request->offset, request->maxBytes,
                           data.data, data.last, error)) {
            sendError(roomId, role, sessionId, protocol::ErrorCode::NotFound, error);
            return true;
        }
        if (data.last) {
            const auto active = activeDownloads_.find(key);
            if (active != activeDownloads_.end()) {
                active->second.erase(hash);
                if (active->second.empty()) {
                    activeDownloads_.erase(active);
                }
            }
        } else {
            activeDownloads_[key].insert(hash);
        }
        if (send_) {
            (void)send_(roomId, role, sessionId, data);
        }
        return true;
    }

    if (const auto* cancel = std::get_if<protocol::MaterialCancel>(&message)) {
        if (role != protocol::Role::Host) {
            return true;
        }
        std::string error;
        const bool ok = objects_.cancelUpload(roomId, cancel->materialHash, error);
        pendingUploadIds_.erase(
            UploadKey{roomId, sessionId, lowerHash(cancel->materialHash)});
        sendOperation(roomId, role, sessionId, protocol::MaterialOperation::Upload,
                      cancel->materialHash, ok, ok ? "upload canceled" : error);
        return true;
    }

    if (const auto* request = std::get_if<protocol::MaterialDelete>(&message)) {
        if (role != protocol::Role::Host) {
            sendOperation(roomId, role, sessionId, protocol::MaterialOperation::Delete,
                          request->materialHash, false, "host role required");
            return true;
        }
        std::string error;
        const bool ok = deleteMaterial(request->materialHash, error);
        sendOperation(roomId, role, sessionId, protocol::MaterialOperation::Delete,
                      request->materialHash, ok, ok ? "deleted" : error);
        return true;
    }

    return false;
}

void FileServer::onSessionClosed(protocol::RoomId roomId, protocol::Guid sessionId)
{
    // 只取消该会话自己的在途上传；分播断线不影响主播并发上传中的素材。
    for (auto it = pendingUploadIds_.begin(); it != pendingUploadIds_.end();) {
        if (it->first.roomId == roomId && it->first.sessionId == sessionId) {
            std::string error;
            (void)objects_.cancelUpload(roomId, it->first.sha256, error);
            it = pendingUploadIds_.erase(it);
        } else {
            ++it;
        }
    }
    activeDownloads_.erase(DownloadKey{roomId, sessionId});
}

} // namespace syncplayer::fileserver
