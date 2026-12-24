#include "syncplayer/sdk/RemoteMaterialStore.h"

#include <atomic>
#include <chrono>
#include <cstdint>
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

#include "syncplayer/protocol/WireTypes.h"

namespace syncplayer::sdk {
namespace {

// 单个素材同时保持在途分块数；服务端按请求顺序回包，客户端仍按偏移重排。
constexpr int kChunkWindow = 4;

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

void removeFile(const std::string& path)
{
#if defined(_WIN32)
    DeleteFileA(path.c_str());
#else
    ::unlink(path.c_str());
#endif
}

std::uint64_t fileSizeBytes(const std::string& path)
{
#if defined(_WIN32)
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (GetFileAttributesExA(path.c_str(), GetFileExInfoStandard, &data) == 0) {
        return 0;
    }
    return (static_cast<std::uint64_t>(data.nFileSizeHigh) << 32) |
        static_cast<std::uint64_t>(data.nFileSizeLow);
#else
    struct stat info;
    if (::stat(path.c_str(), &info) != 0) {
        return 0;
    }
    return static_cast<std::uint64_t>(info.st_size);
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

// 把文件截断到指定长度：断点续传时丢弃块内残缺字节。
bool truncateFile(const std::string& path, std::uint64_t size)
{
#if defined(_WIN32)
    HANDLE handle = CreateFileA(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        return size == 0 && !isRegularFile(path) ? true : false;
    }
    LARGE_INTEGER distance{};
    distance.QuadPart = static_cast<LONGLONG>(size);
    const bool ok = SetFilePointerEx(handle, distance, nullptr, FILE_BEGIN) != 0 &&
        SetEndOfFile(handle) != 0;
    CloseHandle(handle);
    return ok;
#else
    if (::truncate(path.c_str(), static_cast<off_t>(size)) == 0) {
        return true;
    }
    return size == 0 && errno == ENOENT;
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

} // namespace

RemoteMaterialStore::RemoteMaterialStore(std::string cacheDirectory, MaterialRequestFn request)
    : cacheDirectory_(std::move(cacheDirectory))
    , request_(std::move(request))
{
    if (!cacheDirectory_.empty()) {
        createDirectories(cacheDirectory_);
    }
    startWriter();
}

RemoteMaterialStore::~RemoteMaterialStore()
{
    // 先停写盘线程（关闭句柄、丢弃排队任务），再丢弃传输状态；
    // .part 分片保留在缓存目录，供下次启动断点续传。
    alive_->store(false, std::memory_order_release);
    stopWriter();
    cancelAll();
}

void RemoteMaterialStore::setOwnerPost(OwnerPost post)
{
    ownerPost_ = std::move(post);
}

void RemoteMaterialStore::startWriter()
{
    if (writer_ != nullptr) {
        return;
    }
    writer_ = std::make_shared<WriterState>();
    writer_->thread = std::thread([this, state = writer_] { writerLoop(state); });
}

void RemoteMaterialStore::stopWriter()
{
    if (writer_ == nullptr) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(writer_->mutex);
        writer_->stop = true;
        writer_->queue.clear();
    }
    writer_->cv.notify_all();
    if (writer_->thread.joinable()) {
        writer_->thread.join();
    }
    writer_.reset();
}

void RemoteMaterialStore::enqueueWrite(WriteTask task)
{
    // 没有宿主事件循环时（单测/工具）保持同步语义：写盘完成后再返回。
    if (ownerPost_ == nullptr) {
        writeTaskInline(task);
        return;
    }
    if (writer_ == nullptr) {
        if (task.discard || task.finalize) {
            removeFile(task.tempPath);
        }
        return;
    }
    {
        std::lock_guard<std::mutex> lock(writer_->mutex);
        if (writer_->stop) {
            if (task.discard || task.finalize) {
                removeFile(task.tempPath);
            }
            return;
        }
        writer_->queue.push_back(std::move(task));
    }
    writer_->cv.notify_one();
}

void RemoteMaterialStore::writeTaskInline(const WriteTask& task)
{
    if (task.discard) {
        removeFile(task.tempPath);
        return;
    }
    if (task.closeOnly) {
        return;
    }
    if (task.sync) {
        beginTransferAfterSync(task.hash, fileSizeBytes(task.tempPath));
        return;
    }
    if (!task.data.empty()) {
        std::ofstream output(task.tempPath, std::ios::binary | std::ios::app);
        if (!output) {
            failTransfer(task.hash, "cannot open download temp file");
            return;
        }
        output.write(reinterpret_cast<const char*>(task.data.data()),
                     static_cast<std::streamsize>(task.data.size()));
        output.flush();
        if (!output) {
            failTransfer(task.hash, "cannot write material chunk");
        }
        return;
    }
    if (task.finalize) {
        const std::string target = joinPath(cacheDirectory_, task.hash);
        if (!renameFile(task.tempPath, target)) {
            failTransfer(task.hash, "cannot publish downloaded material");
            return;
        }
        completeTransfer(task.hash);
    }
}

void RemoteMaterialStore::writerLoop(const std::shared_ptr<WriterState>& state)
{
    std::map<std::string, std::ofstream> handles;
    auto closeHandle = [&handles](const std::string& hash) {
        const auto found = handles.find(hash);
        if (found != handles.end()) {
            found->second.close();
            handles.erase(found);
        }
    };
    for (;;) {
        WriteTask task;
        {
            std::unique_lock<std::mutex> lock(state->mutex);
            state->cv.wait(lock, [&state] { return state->stop || !state->queue.empty(); });
            if (state->stop) {
                break;
            }
            task = std::move(state->queue.front());
            state->queue.pop_front();
        }
        if (task.discard) {
            closeHandle(task.hash);
            removeFile(task.tempPath);
            continue;
        }
        if (task.closeOnly) {
            closeHandle(task.hash);
            continue;
        }
        if (task.sync) {
            // 旧队列已按序落盘，这里拿到的是可续传的真实大小。
            closeHandle(task.hash);
            const std::uint64_t persisted = fileSizeBytes(task.tempPath);
            auto callback = [this, alive = alive_, hash = task.hash, persisted] {
                if (!alive->load(std::memory_order_acquire)) {
                    return;
                }
                beginTransferAfterSync(hash, persisted);
            };
            if (ownerPost_) {
                ownerPost_(std::move(callback));
            } else {
                callback();
            }
            continue;
        }
        if (!task.data.empty()) {
            std::ofstream& output = handles[task.hash];
            if (!output.is_open()) {
                output.open(task.tempPath, std::ios::binary | std::ios::app);
            }
            if (!output) {
                closeHandle(task.hash);
                finishWriteOnOwner(task.hash, false, "cannot open download temp file");
                continue;
            }
            output.write(reinterpret_cast<const char*>(task.data.data()),
                         static_cast<std::streamsize>(task.data.size()));
            if (!output) {
                closeHandle(task.hash);
                finishWriteOnOwner(task.hash, false, "cannot write material chunk");
            }
            continue;
        }
        if (task.finalize) {
            closeHandle(task.hash);
            const std::string target = joinPath(cacheDirectory_, task.hash);
            const bool ok = renameFile(task.tempPath, target);
            finishWriteOnOwner(task.hash, ok,
                               ok ? std::string() : "cannot publish downloaded material");
        }
    }
    for (auto& entry : handles) {
        entry.second.close();
    }
}

void RemoteMaterialStore::finishWriteOnOwner(const std::string& hash, bool ok,
                                             const std::string& error)
{
    auto callback = [this, alive = alive_, hash, ok, error] {
        if (!alive->load(std::memory_order_acquire)) {
            return;
        }
        if (!ok) {
            failTransfer(hash, error);
            return;
        }
        completeTransfer(hash);
    };
    if (ownerPost_) {
        ownerPost_(std::move(callback));
    } else {
        callback();
    }
}

void RemoteMaterialStore::setListener(IMaterialPortListener* listener)
{
    listener_ = listener;
}

bool RemoteMaterialStore::lookup(const MaterialSpec& spec, std::string& localPath)
{
    localPath.clear();
    if (!isSha256Hex(spec.sha256) || cacheDirectory_.empty()) {
        return false;
    }
    const std::string hash = toLowerAscii(spec.sha256);
    const std::string cached = joinPath(cacheDirectory_, hash);
    if (!isRegularFile(cached)) {
        return false;
    }
    // 先用文件大小做廉价校验：尺寸不符说明缓存已失效，无需读取整个大文件。
    if (spec.sizeBytes != 0 && fileSizeBytes(cached) != spec.sizeBytes) {
        removeFile(cached);
        return false;
    }
    // 客户端不做整文件哈希：缓存由 fileserver 下载后原子发布，仅用大小判断可用性。
    localPath = cached;
    return true;
}

void RemoteMaterialStore::invalidate(const std::string& sha256)
{
    if (!isSha256Hex(sha256) || cacheDirectory_.empty()) {
        return;
    }
    const std::string hash = toLowerAscii(sha256);
    removeFile(joinPath(cacheDirectory_, hash));
    const auto found = transfers_.find(hash);
    if (found != transfers_.end()) {
        WriteTask discard;
        discard.hash = hash;
        discard.tempPath = found->second->tempPath;
        discard.discard = true;
        enqueueWrite(std::move(discard));
        transfers_.erase(found);
        return;
    }
    removeFile(joinPath(cacheDirectory_, hash + ".part"));
}

bool RemoteMaterialStore::acquireAsync(std::uint64_t token, const MaterialSpec& spec)
{
    std::string cached;
    if (lookup(spec, cached)) {
        MaterialAcquireResult result;
        result.token = token;
        result.spec = spec;
        result.ok = true;
        result.localPath = cached;
        if (listener_ != nullptr) {
            listener_->onMaterialAcquired(result);
        }
        return true;
    }

    const std::string hash = toLowerAscii(spec.sha256);
    const auto existing = transfers_.find(hash);
    if (existing != transfers_.end()) {
        Transfer& transfer = *existing->second;
        if (transfer.size != 0 && spec.sizeBytes != 0 &&
            transfer.size != spec.sizeBytes) {
            // 同一 hash 的尺寸声明变化说明分片不可信：丢弃后从头下载。
            WriteTask discard;
            discard.hash = hash;
            discard.tempPath = transfer.tempPath;
            discard.discard = true;
            enqueueWrite(std::move(discard));
            transfers_.erase(existing);
        } else {
            transfer.token = token;
            transfer.spec = spec;
            if (transfer.size == 0 && spec.sizeBytes != 0) {
                transfer.size = spec.sizeBytes;
                transfer.chunkSize = protocol::materialChunkSizeFor(transfer.size);
            }
            return true;
        }
    }
    return startTransfer(token, spec);
}

bool RemoteMaterialStore::adopt(std::uint64_t fromToken,
                                std::uint64_t toToken,
                                const MaterialSpec& spec)
{
    const auto found = transfers_.find(toLowerAscii(spec.sha256));
    if (found == transfers_.end()) {
        return false;
    }
    Transfer& transfer = *found->second;
    if (fromToken != 0 && transfer.token != fromToken) {
        return false;
    }
    if (transfer.size != 0 && spec.sizeBytes != 0 &&
        transfer.size != spec.sizeBytes) {
        return false;
    }
    transfer.token = toToken;
    transfer.spec = spec;
    if (transfer.size == 0 && spec.sizeBytes != 0) {
        transfer.size = spec.sizeBytes;
        if (transfer.requested == 0 && transfer.received == 0) {
            transfer.chunkSize = protocol::materialChunkSizeFor(transfer.size);
        }
    }
    return true;
}

bool RemoteMaterialStore::startTransfer(std::uint64_t token, const MaterialSpec& spec)
{
    if (!isSha256Hex(spec.sha256) || cacheDirectory_.empty()) {
        MaterialAcquireResult result;
        result.token = token;
        result.spec = spec;
        result.error = "invalid material spec or cache directory";
        if (listener_ != nullptr) {
            listener_->onMaterialAcquired(result);
        }
        return false;
    }
    if (!createDirectories(cacheDirectory_)) {
        MaterialAcquireResult result;
        result.token = token;
        result.spec = spec;
        result.error = "cannot create cache directory";
        if (listener_ != nullptr) {
            listener_->onMaterialAcquired(result);
        }
        return false;
    }

    auto transfer = std::make_unique<Transfer>();
    transfer->token = token;
    transfer->spec = spec;
    transfer->hash = toLowerAscii(spec.sha256);
    transfer->size = spec.sizeBytes;
    transfer->chunkSize = protocol::materialChunkSizeFor(spec.sizeBytes);
    // 固定分片文件路径：断线/切轮/进程重启后都能在原文件上续传。
    transfer->tempPath = joinPath(cacheDirectory_, transfer->hash + ".part");

    const std::string hash = transfer->hash;
    // 理论上 acquireAsync 已处理同 hash 的在途传输；这里防御性清理旧状态。
    const auto existing = transfers_.find(hash);
    if (existing != transfers_.end()) {
        WriteTask close;
        close.hash = hash;
        close.tempPath = existing->second->tempPath;
        close.closeOnly = true;
        enqueueWrite(std::move(close));
        transfers_.erase(existing);
    }
    transfers_[hash] = std::move(transfer);

    // 先让写盘线程把旧队列落盘并关闭句柄，再按真实文件大小决定续传偏移。
    WriteTask sync;
    sync.hash = hash;
    sync.tempPath = transfers_[hash]->tempPath;
    sync.sync = true;
    enqueueWrite(std::move(sync));
    return true;
}

void RemoteMaterialStore::beginTransferAfterSync(const std::string& hash,
                                                 std::uint64_t persistedSize)
{
    const auto found = transfers_.find(hash);
    if (found == transfers_.end()) {
        return;
    }
    Transfer& transfer = *found->second;
    if (transfer.started || transfer.finishing) {
        return;
    }
    if (transfer.chunkSize == 0) {
        transfer.chunkSize = protocol::materialChunkSizeFor(transfer.size);
    }
    if (transfer.chunkSize == 0) {
        failTransfer(hash, "invalid material chunk size");
        return;
    }

    std::uint64_t resume = persistedSize;
    if (transfer.size != 0) {
        if (resume == transfer.size) {
            // 上次已写满但未改名：直接发布，无需重新下载。
            transfer.started = true;
            WriteTask finalize;
            finalize.hash = hash;
            finalize.tempPath = transfer.tempPath;
            finalize.finalize = true;
            enqueueWrite(std::move(finalize));
            return;
        }
        if (resume > transfer.size) {
            // 比声明尺寸还大，内容不可信：清空重下。
            if (!truncateFile(transfer.tempPath, 0)) {
                failTransfer(hash, "cannot reset download temp file", true);
                return;
            }
            resume = 0;
        }
    }
    // 只保留整块边界：写盘中断留下的块内残缺字节截掉，从不完整块处重下。
    const std::uint64_t aligned = resume - (resume % transfer.chunkSize);
    if (aligned != resume && !truncateFile(transfer.tempPath, aligned)) {
        failTransfer(hash, "cannot truncate partial download", true);
        return;
    }
    transfer.received = aligned;
    transfer.requested = aligned;
    transfer.started = true;
    if (!fillWindow(transfer)) {
        failTransfer(hash, "cannot send material request");
    }
}

bool RemoteMaterialStore::fillWindow(Transfer& transfer)
{
    if (transfer.chunkSize == 0) {
        return false;
    }
    while (transfer.requestedChunks.size() < static_cast<std::size_t>(kChunkWindow)) {
        if (transfer.size != 0) {
            if (transfer.requested >= transfer.size) {
                break;
            }
        } else if (transfer.endSeen) {
            break;
        }
        std::uint32_t bytes = static_cast<std::uint32_t>(transfer.chunkSize);
        if (transfer.size != 0) {
            const std::uint64_t remaining = transfer.size - transfer.requested;
            if (remaining < bytes) {
                bytes = static_cast<std::uint32_t>(remaining);
            }
        }
        if (!request_(transfer.hash, transfer.requested, bytes)) {
            return false;
        }
        transfer.requestedChunks.emplace(transfer.requested, bytes);
        transfer.requested += bytes;
    }
    return true;
}

void RemoteMaterialStore::cancel(std::uint64_t token)
{
    for (auto entry = transfers_.begin(); entry != transfers_.end(); ++entry) {
        if (entry->second->token == token) {
            // 只关闭句柄，保留 .part：下次获取同一素材时断点续传。
            WriteTask close;
            close.hash = entry->first;
            close.tempPath = entry->second->tempPath;
            close.closeOnly = true;
            enqueueWrite(std::move(close));
            transfers_.erase(entry);
            return;
        }
    }
}

void RemoteMaterialStore::cancelAll()
{
    for (auto& entry : transfers_) {
        WriteTask close;
        close.hash = entry.first;
        close.tempPath = entry.second->tempPath;
        close.closeOnly = true;
        enqueueWrite(std::move(close));
    }
    transfers_.clear();
}

bool RemoteMaterialStore::progress(const std::string& sha256,
                                   std::uint64_t& received,
                                   std::uint64_t& sizeBytes) const
{
    const auto found = transfers_.find(toLowerAscii(sha256));
    if (found == transfers_.end()) {
        return false;
    }
    received = found->second->received;
    sizeBytes = found->second->size;
    return true;
}

void RemoteMaterialStore::onMaterialData(const std::string& sha256,
                                         std::uint64_t offset,
                                         bool last,
                                         const std::vector<std::uint8_t>& data)
{
    const std::string hash = toLowerAscii(sha256);
    const auto found = transfers_.find(hash);
    if (found == transfers_.end()) {
        return;
    }
    Transfer& transfer = *found->second;

    // 数据已全部入写盘队列，最后一块的重复响应直接忽略。
    if (transfer.finishing) {
        return;
    }

    const auto requested = transfer.requestedChunks.find(offset);
    if (requested == transfer.requestedChunks.end()) {
        // 会话/轮次切换后，旧传输的在途分块可能迟到；重复块同理。
        // 这些分块不属于当前窗口，直接忽略，不能因此清空已下载的分片。
        return;
    }
    const std::uint32_t expected = requested->second;
    transfer.requestedChunks.erase(requested);

    if (transfer.size != 0 &&
        (offset > transfer.size || offset + data.size() > transfer.size)) {
        failTransfer(hash, "material chunk exceeds declared size", true);
        return;
    }
    if (data.size() > expected) {
        failTransfer(hash, "material chunk exceeds requested length", true);
        return;
    }
    if (data.size() < expected && !last && transfer.size != 0) {
        failTransfer(hash, "short material chunk without end marker", true);
        return;
    }
    if (data.empty() && !last) {
        failTransfer(hash, "empty material chunk without end marker", true);
        return;
    }

    if (last) {
        transfer.endSeen = true;
    }
    transfer.pending.emplace(offset, PendingChunk{data, last});

    std::string error;
    if (!appendContiguous(transfer, error)) {
        failTransfer(hash, error);
        return;
    }

    if (transfer.size != 0) {
        if (transfer.received > transfer.size) {
            failTransfer(hash, "material size verification failed", true);
            return;
        }
        if (transfer.received == transfer.size) {
            transfer.finishing = true;
            WriteTask finalize;
            finalize.hash = hash;
            finalize.tempPath = transfer.tempPath;
            finalize.finalize = true;
            enqueueWrite(std::move(finalize));
            return;
        }
    } else if (transfer.lastAppended) {
        transfer.finishing = true;
        WriteTask finalize;
        finalize.hash = hash;
        finalize.tempPath = transfer.tempPath;
        finalize.finalize = true;
        enqueueWrite(std::move(finalize));
        return;
    }

    if (!fillWindow(transfer)) {
        failTransfer(hash, "cannot request next material chunk");
    }
}

bool RemoteMaterialStore::appendContiguous(Transfer& transfer, std::string& error)
{
    (void)error;
    for (;;) {
        auto pending = transfer.pending.find(transfer.received);
        if (pending == transfer.pending.end()) {
            break;
        }
        PendingChunk chunk = std::move(pending->second);
        transfer.pending.erase(pending);
        const std::size_t chunkBytes = chunk.data.size();
        if (chunkBytes != 0) {
            WriteTask task;
            task.hash = transfer.hash;
            task.tempPath = transfer.tempPath;
            task.data = std::move(chunk.data);
            enqueueWrite(std::move(task));
        }
        transfer.received += static_cast<std::uint64_t>(chunkBytes);
        if (chunk.last) {
            transfer.lastAppended = true;
        }
    }
    return true;
}

void RemoteMaterialStore::completeTransfer(const std::string& hash)
{
    const auto found = transfers_.find(hash);
    if (found == transfers_.end()) {
        return;
    }
    std::unique_ptr<Transfer> transfer = std::move(found->second);
    transfers_.erase(found);

    MaterialAcquireResult result;
    result.token = transfer->token;
    result.spec = transfer->spec;
    const std::uint64_t expectedSize = transfer->spec.sizeBytes;
    const std::string target = joinPath(cacheDirectory_, hash);
    if (expectedSize != 0 && transfer->received != expectedSize) {
        removeFile(target);
        result.error = "material size verification failed";
        if (listener_ != nullptr) {
            listener_->onMaterialAcquired(result);
        }
        return;
    }
    result.ok = true;
    result.localPath = target;
    if (listener_ != nullptr) {
        listener_->onMaterialAcquired(result);
    }
}

void RemoteMaterialStore::failTransfer(const std::string& hash,
                                       const std::string& error,
                                       bool discardPartial)
{
    const auto found = transfers_.find(hash);
    if (found == transfers_.end()) {
        return;
    }
    std::unique_ptr<Transfer> transfer = std::move(found->second);
    transfers_.erase(found);
    // 网络类失败保留 .part 供下次续传；只有内容不可信时才整片丢弃。
    WriteTask cleanup;
    cleanup.hash = hash;
    cleanup.tempPath = transfer->tempPath;
    cleanup.discard = discardPartial;
    cleanup.closeOnly = !discardPartial;
    enqueueWrite(std::move(cleanup));

    if (listener_ != nullptr) {
        MaterialAcquireResult result;
        result.token = transfer->token;
        result.spec = transfer->spec;
        result.error = error;
        listener_->onMaterialAcquired(result);
    }
}

void RemoteMaterialStore::onMaterialDataError(const std::string& message)
{
    std::vector<std::string> hashes;
    hashes.reserve(transfers_.size());
    for (const auto& entry : transfers_) {
        hashes.push_back(entry.first);
    }
    for (const std::string& hash : hashes) {
        failTransfer(hash, message);
    }
}

} // namespace syncplayer::sdk
