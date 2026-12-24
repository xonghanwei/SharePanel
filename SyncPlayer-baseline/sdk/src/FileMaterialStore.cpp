#include "syncplayer/sdk/FileMaterialStore.h"

#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <string_view>
#include <utility>
#include <vector>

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

namespace syncplayer::sdk {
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

std::uint64_t fileSizeBytes(const std::string& path)
{
#if defined(_WIN32)
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExA(path.c_str(), GetFileExInfoStandard, &data)) {
        return 0;
    }
    ULARGE_INTEGER size;
    size.HighPart = data.nFileSizeHigh;
    size.LowPart = data.nFileSizeLow;
    return size.QuadPart;
#else
    struct stat info;
    if (::stat(path.c_str(), &info) != 0) {
        return 0;
    }
    return static_cast<std::uint64_t>(info.st_size);
#endif
}

void removeFile(const std::string& path)
{
#if defined(_WIN32)
    DeleteFileA(path.c_str());
#else
    ::unlink(path.c_str());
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

bool isSafeMaterialId(const std::string& materialId)
{
    if (materialId.empty() || materialId == "." || materialId == "..") {
        return false;
    }
    for (const char character : materialId) {
        const auto byte = static_cast<unsigned char>(character);
        if (character == '/' || character == '\\' || character == ':' || byte < 0x20u) {
            return false;
        }
    }
    return true;
}

std::string toLowerAscii(std::string value)
{
    for (char& character : value) {
        character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
    }
    return value;
}

std::string uniqueTempSuffix()
{
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    return std::to_string(stamp) + "-" + std::to_string(g_tempCounter.fetch_add(1));
}

bool copyAndVerify(const std::string& source,
                   const std::string& temp,
                   std::string_view expectedHex,
                   std::uint64_t expectedSize)
{
    std::ifstream input(source, std::ios::binary);
    if (!input) {
        return false;
    }
    std::ofstream output(temp, std::ios::binary | std::ios::trunc);
    if (!output) {
        return false;
    }

    Sha256 hash;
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
                return false;
            }
            total += static_cast<std::uint64_t>(read);
        }
    }
    if (!input.eof()) {
        return false;
    }
    output.flush();
    if (!output) {
        return false;
    }
    output.close();

    if (expectedSize != 0 && total != expectedSize) {
        return false;
    }
    return Sha256::equalsHex(hash.finish(), expectedHex);
}

} // namespace

FileMaterialStore::FileMaterialStore(FileMaterialStoreConfig config)
    : config_(std::move(config))
{
    if (!config_.cacheDirectory.empty()) {
        createDirectories(config_.cacheDirectory);
    }
}

void FileMaterialStore::setListener(IMaterialPortListener* listener)
{
    listener_ = listener;
}

void FileMaterialStore::setSourcePath(const std::string& materialId, const std::string& path)
{
    if (!materialId.empty() && !path.empty()) {
        sourceOverrides_[materialId] = path;
    }
}

std::uint64_t FileMaterialStore::sourceSize(const std::string& materialId) const
{
    if (!isSafeMaterialId(materialId)) {
        return 0;
    }
    const auto override = sourceOverrides_.find(materialId);
    std::string source;
    if (override != sourceOverrides_.end()) {
        source = override->second;
    } else if (!config_.sourceDirectory.empty()) {
        source = joinPath(config_.sourceDirectory, materialId);
    }
    if (source.empty() || !isRegularFile(source)) {
        return 0;
    }
    return fileSizeBytes(source);
}

bool FileMaterialStore::lookup(const MaterialSpec& spec, std::string& localPath)
{
    localPath.clear();
    if (!isSha256Hex(spec.sha256) || config_.cacheDirectory.empty()) {
        return false;
    }
    const std::string hash = toLowerAscii(spec.sha256);
    const std::string cached = joinPath(config_.cacheDirectory, hash);
    if (!isRegularFile(cached)) {
        return false;
    }
    // 最终缓存文件只由校验通过的 copyAndVerify/下载原子发布产生；
    // 这里仅做大小检查，避免在界面线程对整文件重复 SHA-256。
    if (spec.sizeBytes != 0 && fileSizeBytes(cached) != spec.sizeBytes) {
        removeFile(cached);
        return false;
    }
    localPath = cached;
    return true;
}

bool FileMaterialStore::acquire(const MaterialSpec& spec, std::string& localPath)
{
    return acquireLocal(spec, localPath);
}

bool FileMaterialStore::acquireAsync(std::uint64_t token, const MaterialSpec& spec)
{
    MaterialAcquireResult result;
    result.token = token;
    result.spec = spec;
    result.ok = acquireLocal(spec, result.localPath);
    if (!result.ok && result.error.empty()) {
        result.error = "material acquire failed for " + spec.materialId;
    }
    if (listener_ != nullptr) {
        listener_->onMaterialAcquired(result);
    }
    return result.ok;
}

void FileMaterialStore::cancel(std::uint64_t token)
{
    // 本地获取同步完成；迟到的取消无需处理。
    (void)token;
}

void FileMaterialStore::invalidate(const std::string& sha256)
{
    if (!isSha256Hex(sha256) || config_.cacheDirectory.empty()) {
        return;
    }
    removeFile(joinPath(config_.cacheDirectory, toLowerAscii(sha256)));
}

bool FileMaterialStore::acquireLocal(const MaterialSpec& spec, std::string& localPath)
{
    localPath.clear();
    if (!isSha256Hex(spec.sha256) || !isSafeMaterialId(spec.materialId)) {
        return false;
    }
    if (config_.cacheDirectory.empty()) {
        return false;
    }

    if (lookup(spec, localPath)) {
        return true;
    }

    std::string source;
    const auto override = sourceOverrides_.find(spec.materialId);
    if (override != sourceOverrides_.end()) {
        source = override->second;
    } else if (!config_.sourceDirectory.empty()) {
        source = joinPath(config_.sourceDirectory, spec.materialId);
    }
    if (source.empty() || !isRegularFile(source)) {
        return false;
    }
    if (!createDirectories(config_.cacheDirectory)) {
        return false;
    }

    const std::string hash = toLowerAscii(spec.sha256);
    const std::string cached = joinPath(config_.cacheDirectory, hash);
    const std::string temp = cached + ".tmp-" + uniqueTempSuffix();
    if (!copyAndVerify(source, temp, hash, spec.sizeBytes)) {
        removeFile(temp);
        return false;
    }

    if (!renameFile(temp, cached)) {
        // 目标可能已被并发发布；只有缓存内容通过校验才算成功。
        removeFile(temp);
        if (!verifyFileSha256(cached, hash, spec.sizeBytes)) {
            return false;
        }
    }

    localPath = cached;
    return true;
}

} // namespace syncplayer::sdk
