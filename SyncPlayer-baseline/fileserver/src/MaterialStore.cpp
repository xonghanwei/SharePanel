#include "syncplayer/material/MaterialStore.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <string_view>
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
#  include <sys/types.h>
#  include <unistd.h>
#endif

#include "syncplayer/sdk/Sha256.h"

namespace syncplayer::material {
namespace {

std::atomic<std::uint64_t> g_tempCounter{0};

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

bool isRegularFile(const std::string& path)
{
#if defined(_WIN32)
    const DWORD attributes = GetFileAttributesA(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES &&
        (attributes & FILE_ATTRIBUTE_DIRECTORY) == 0;
#else
    struct stat info;
    return ::stat(path.c_str(), &info) == 0 && S_ISREG(info.st_mode);
#endif
}

bool removeFile(const std::string& path)
{
#if defined(_WIN32)
    return DeleteFileA(path.c_str()) != 0 || GetLastError() == ERROR_FILE_NOT_FOUND;
#else
    return ::unlink(path.c_str()) == 0 || errno == ENOENT;
#endif
}

bool renameFile(const std::string& from, const std::string& to)
{
#if defined(_WIN32)
    return MoveFileExA(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
#else
    return ::rename(from.c_str(), to.c_str()) == 0;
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

std::string toLowerAscii(std::string value)
{
    for (char& character : value) {
        if (character >= 'A' && character <= 'F') {
            character = static_cast<char>(character - 'A' + 'a');
        }
    }
    return value;
}

std::uint64_t fileSize(const std::string& path)
{
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    if (!input) {
        return 0;
    }
    const std::streamoff size = input.tellg();
    return size < 0 ? 0 : static_cast<std::uint64_t>(size);
}

std::string uniqueTempName()
{
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    return ".import-" + std::to_string(stamp) + "-" +
        std::to_string(g_tempCounter.fetch_add(1));
}

} // namespace

MaterialStore::MaterialStore(std::string directory)
    : directory_(std::move(directory))
{
    if (!directory_.empty()) {
        createDirectories(directory_);
    }
}

std::string MaterialStore::normalizeHash(const std::string& sha256) const
{
    return toLowerAscii(sha256);
}

std::string MaterialStore::pathFor(const std::string& sha256) const
{
    return joinPath(directory_, sha256);
}

std::string MaterialStore::tempFor(protocol::RoomId roomId, const std::string& sha256) const
{
    return joinPath(directory_, sha256 + ".part-" + std::to_string(roomId));
}

bool MaterialStore::importFile(const std::string& path,
                               const std::string& materialId,
                               StoredMaterial& out,
                               std::string& error)
{
    error.clear();
    if (!isRegularFile(path)) {
        error = "material file does not exist";
        return false;
    }
    if (directory_.empty() || !createDirectories(directory_)) {
        error = "material directory is not writable";
        return false;
    }

    const std::string temp = joinPath(directory_, uniqueTempName());
    std::ifstream input(path, std::ios::binary);
    std::ofstream output(temp, std::ios::binary | std::ios::trunc);
    if (!input || !output) {
        error = "cannot open material for import";
        removeFile(temp);
        return false;
    }

    sdk::Sha256 hash;
    std::vector<char> buffer(64 * 1024);
    std::uint64_t total = 0;
    while (input) {
        input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const std::streamsize read = input.gcount();
        if (read > 0) {
            hash.update(reinterpret_cast<const std::uint8_t*>(buffer.data()),
                        static_cast<std::size_t>(read));
            output.write(buffer.data(), read);
            if (!output) {
                error = "cannot write material copy";
                output.close();
                removeFile(temp);
                return false;
            }
            total += static_cast<std::uint64_t>(read);
        }
    }
    if (!input.eof()) {
        error = "cannot read material file";
        output.close();
        removeFile(temp);
        return false;
    }
    output.flush();
    output.close();
    if (!output) {
        error = "cannot flush material copy";
        removeFile(temp);
        return false;
    }

    const std::string digest = hash.hexDigest();
    const std::string target = pathFor(digest);
    if (isRegularFile(target) && !sdk::verifyFileSha256(target, digest, total)) {
        removeFile(target);
    }
    if (!isRegularFile(target) && !renameFile(temp, target)) {
        error = "cannot publish material into store";
        removeFile(temp);
        return false;
    }
    removeFile(temp);

    out.materialId = materialId;
    out.sha256 = digest;
    out.sizeBytes = total;
    out.path = target;
    return true;
}

bool MaterialStore::beginUpload(protocol::RoomId roomId,
                                const std::string& sha256,
                                std::uint64_t sizeBytes,
                                std::string& error)
{
    error.clear();
    if (!sdk::isSha256Hex(sha256) || sizeBytes == 0) {
        error = "invalid material metadata";
        return false;
    }
    if (directory_.empty() || !createDirectories(directory_)) {
        error = "material directory is not writable";
        return false;
    }

    const std::string hash = normalizeHash(sha256);
    const UploadKey key{roomId, hash};
    // 同一素材重传时只清理它自己的临时文件，不影响同房间其它并发上传。
    const auto previous = uploads_.find(key);
    if (previous != uploads_.end()) {
        removeFile(previous->second->tempPath);
        uploads_.erase(previous);
    }

    const std::string temp = tempFor(roomId, hash);
    std::ofstream output(temp, std::ios::binary | std::ios::trunc);
    if (!output) {
        error = "cannot create upload temp file";
        return false;
    }
    output.close();

    auto upload = std::make_unique<Upload>();
    upload->sha256 = hash;
    upload->sizeBytes = sizeBytes;
    upload->tempPath = temp;
    uploads_[key] = std::move(upload);
    return true;
}

bool MaterialStore::appendUpload(protocol::RoomId roomId,
                                 const std::string& sha256,
                                 std::uint64_t offset,
                                 protocol::ByteView data,
                                 std::string& error)
{
    error.clear();
    const auto found = uploads_.find(UploadKey{roomId, normalizeHash(sha256)});
    if (found == uploads_.end()) {
        error = "no active material upload";
        return false;
    }
    Upload& upload = *found->second;
    if (offset != upload.received) {
        error = "material chunk offset is not contiguous";
        return false;
    }
    if (data.size == 0 || upload.received + data.size > upload.sizeBytes) {
        error = "material chunk exceeds declared size";
        return false;
    }

    std::ofstream output(upload.tempPath, std::ios::binary | std::ios::app);
    if (!output) {
        error = "cannot open upload temp file";
        return false;
    }
    output.write(reinterpret_cast<const char*>(data.data),
                 static_cast<std::streamsize>(data.size));
    output.flush();
    if (!output) {
        error = "cannot write material chunk";
        return false;
    }
    upload.received += static_cast<std::uint64_t>(data.size);
    return true;
}

bool MaterialStore::finishUpload(protocol::RoomId roomId,
                                 const std::string& sha256,
                                 std::uint64_t sizeBytes,
                                 std::string& error)
{
    error.clear();
    const auto found = uploads_.find(UploadKey{roomId, normalizeHash(sha256)});
    if (found == uploads_.end()) {
        error = "no active material upload";
        return false;
    }
    std::unique_ptr<Upload> upload = std::move(found->second);
    uploads_.erase(found);

    if (upload->sha256 != normalizeHash(sha256) || upload->sizeBytes != sizeBytes) {
        removeFile(upload->tempPath);
        error = "material metadata does not match upload";
        return false;
    }
    if (upload->received != sizeBytes) {
        removeFile(upload->tempPath);
        error = "material upload is incomplete";
        return false;
    }
    if (!sdk::verifyFileSha256(upload->tempPath, upload->sha256, sizeBytes)) {
        removeFile(upload->tempPath);
        error = "material hash verification failed";
        return false;
    }

    const std::string target = pathFor(upload->sha256);
    if (!renameFile(upload->tempPath, target)) {
        removeFile(upload->tempPath);
        error = "cannot publish material file";
        return false;
    }
    return true;
}

bool MaterialStore::cancelUpload(protocol::RoomId roomId,
                                 const std::string& sha256,
                                 std::string& error)
{
    error.clear();
    if (sha256.empty()) {
        // 空哈希表示取消该房间全部在途上传（断线清理）。
        const std::size_t removed = cancelRoomUploads(roomId);
        if (removed == 0) {
            error = "no active material upload";
            return false;
        }
        return true;
    }
    const auto found = uploads_.find(UploadKey{roomId, normalizeHash(sha256)});
    if (found == uploads_.end()) {
        error = "no active material upload";
        return false;
    }
    removeFile(found->second->tempPath);
    uploads_.erase(found);
    return true;
}

std::size_t MaterialStore::cancelRoomUploads(protocol::RoomId roomId)
{
    std::size_t removed = 0;
    for (auto it = uploads_.begin(); it != uploads_.end();) {
        if (it->first.roomId == roomId) {
            removeFile(it->second->tempPath);
            it = uploads_.erase(it);
            ++removed;
        } else {
            ++it;
        }
    }
    return removed;
}

bool MaterialStore::hasActiveUpload(const std::string& sha256) const
{
    const std::string hash = normalizeHash(sha256);
    for (const auto& item : uploads_) {
        if (item.second->sha256 == hash) {
            return true;
        }
    }
    return false;
}

bool MaterialStore::has(const std::string& sha256) const
{
    if (!sdk::isSha256Hex(sha256)) {
        return false;
    }
    return isRegularFile(pathFor(normalizeHash(sha256)));
}

std::uint64_t MaterialStore::size(const std::string& sha256) const
{
    if (!has(sha256)) {
        return 0;
    }
    return fileSize(pathFor(normalizeHash(sha256)));
}

bool MaterialStore::remove(const std::string& sha256, std::string& error)
{
    error.clear();
    if (!sdk::isSha256Hex(sha256)) {
        error = "invalid material hash";
        return false;
    }
    if (hasActiveUpload(sha256)) {
        error = "material upload is active";
        return false;
    }
    const std::string path = pathFor(normalizeHash(sha256));
    if (!isRegularFile(path)) {
        return true;
    }
    if (!removeFile(path)) {
        error = "cannot remove stored material";
        return false;
    }
    return true;
}

bool MaterialStore::read(const std::string& sha256,
                         std::uint64_t offset,
                         std::uint32_t maxBytes,
                         std::vector<std::uint8_t>& out,
                         bool& last,
                         std::string& error) const
{
    out.clear();
    last = false;
    error.clear();
    if (!has(sha256)) {
        error = "material is not stored";
        return false;
    }
    if (maxBytes == 0) {
        error = "material read size must not be 0";
        return false;
    }

    const std::string path = pathFor(normalizeHash(sha256));
    const std::uint64_t total = fileSize(path);
    if (offset > total) {
        error = "material read offset is out of range";
        return false;
    }
    if (offset == total) {
        last = true;
        return true;
    }

    std::ifstream input(path, std::ios::binary);
    if (!input) {
        error = "cannot open stored material";
        return false;
    }
    input.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
    if (!input) {
        error = "cannot seek stored material";
        return false;
    }

    const std::uint64_t remaining = total - offset;
    const auto wanted = static_cast<std::size_t>(std::min<std::uint64_t>(remaining, maxBytes));
    out.resize(wanted);
    input.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(wanted));
    const std::streamsize read = input.gcount();
    if (read < 0) {
        out.clear();
        error = "cannot read stored material";
        return false;
    }
    out.resize(static_cast<std::size_t>(read));
    last = offset + static_cast<std::uint64_t>(read) >= total;
    return true;
}

} // namespace syncplayer::material
