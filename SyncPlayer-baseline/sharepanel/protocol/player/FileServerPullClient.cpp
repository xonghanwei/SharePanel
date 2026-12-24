#include "player/FileServerPullClient.h"

#include <QByteArray>
#include <QDir>
#include <QString>
#include <QTimer>

#include <algorithm>
#include <filesystem>
#include <utility>

#include "SharePanel/Net/TcpControlChannel.h"

namespace spgs::player {
namespace {

bool isSafeSegment(const std::string& value)
{
    if (value.empty() || value == "." || value == "..")
        return false;
    return value.find('/') == std::string::npos &&
           value.find('\\') == std::string::npos &&
           value.find("..") == std::string::npos;
}

bool isAllowedCategory(const std::string& category)
{
    return category == "音频" || category == "视频" || category == "灯光";
}

// 按文件大小自动分级，扩大 SDK 文件传输每包数据负荷（上限 1MB，受 kMaxChunkBytes 约束）。
std::uint32_t chunkSizeFor(std::uint64_t fileSize)
{
    constexpr std::uint64_t k512K = 512 * 1024;
    constexpr std::uint64_t k4M = 4 * 1024 * 1024;
    constexpr std::uint64_t k32M = 32 * 1024 * 1024;
    if (fileSize < k512K)
        return 64u * 1024u;
    if (fileSize < k4M)
        return 256u * 1024u;
    if (fileSize < k32M)
        return 512u * 1024u;
    return 1024u * 1024u;
}

} // namespace

FileServerPullClient::FileServerPullClient(std::string selfGuid,
                                           std::string localRoot,
                                           LogHandler log,
                                           FilePullResultHandler resultHandler)
    : selfGuid_(std::move(selfGuid))
    , localRoot_(std::move(localRoot))
    , log_(std::move(log))
    , resultHandler_(std::move(resultHandler))
{
}

FileServerPullClient::~FileServerPullClient()
{
    close();
}

void FileServerPullClient::setResultHandler(FilePullResultHandler handler)
{
    resultHandler_ = std::move(handler);
}

void FileServerPullClient::report(const std::string& batchId,
                                  const std::string& category,
                                  const std::string& path,
                                  const std::string& state,
                                  double ratio,
                                  const std::string& error)
{
    if (!resultHandler_)
        return;
    FilePullProgress progress;
    progress.batchId = batchId;
    progress.guid = selfGuid_;
    progress.category = category;
    progress.path = path;
    progress.state = state;
    progress.ratio = std::max(0.0, std::min(1.0, ratio));
    progress.error = error;
    resultHandler_(progress);
}

bool FileServerPullClient::connected() const
{
    return channel_ && channel_->isConnected();
}

void FileServerPullClient::close()
{
    if (!active_.empty()) {
        auto active = std::move(active_);
        active_.clear();
        for (const auto& entry : active) {
            report(entry.second.batchId, entry.second.category, entry.second.path,
                   "failed", entry.second.lastRatio, "file server connection closed");
        }
    }
    if (!queue_.empty()) {
        auto queue = std::move(queue_);
        queue_.clear();
        for (const auto& entry : queue) {
            report(entry.batchId, entry.category, entry.path,
                   "failed", 0.0, "file server connection closed");
        }
    }
    closeChannel();
}

void FileServerPullClient::closeChannel()
{
    service_.reset();
    if (channel_) {
        channel_->close();
        channel_.reset();
    }
    currentHost_.clear();
    currentPort_ = 0;
    currentServerGuid_.clear();
}

bool FileServerPullClient::ensureConnected(const FileServerPullRequest& request,
                                           std::string* error)
{
    const bool sameTarget = channel_ && channel_->isConnected() &&
                            currentHost_ == request.host &&
                            currentPort_ == request.port &&
                            currentServerGuid_ == request.fileserverGuid;
    if (sameTarget && service_)
        return true;

    closeChannel();
    currentHost_ = request.host;
    currentPort_ = request.port;
    currentServerGuid_ = request.fileserverGuid;

    auto channel = std::make_unique<sc::TcpClientChannel>();
    channel->setDataHandler([this](quint64, const QByteArray& payload) {
        if (!service_)
            return;
        const sc::Bytes wire(payload.constBegin(), payload.constEnd());
        std::string frameError;
        const bool handled = service_->handleFrame(currentServerGuid_, wire, &frameError);
        if (log_ && (!handled || !frameError.empty())) {
            log_("[fileserver-pull] frame " + std::string(handled ? "ignored" : "error") +
                 " server=" + currentServerGuid_ + " detail=" + frameError);
        }
    });
    channel->setErrorHandler([this](const std::string& message) {
        if (log_)
            log_("[fileserver-pull] channel error: " + message);
    });
        if (!channel->connectTo(request.host, request.port)) {
            if (error)
                *error = "无法连接文件服务器 " + request.host + ":" +
                         std::to_string(request.port);
            closeChannel();
            return false;
        }

    sc::filetransfer::FileTransferOptions options;
    options.selfGuid = selfGuid_;
    options.localRoot = localRoot_;
    options.outgoingRoot = localRoot_;
    options.incomingDirectory = "incoming";
    options.overwrite = true;
    options.resume = true;
    if (request.chunkSize > 0)
        options.chunkSize = std::min<std::uint32_t>(
            request.chunkSize,
            static_cast<std::uint32_t>(sc::filetransfer::kMaxChunkBytes));
    auto service = std::make_unique<sc::filetransfer::FileTransferService>(
        options,
        [this](const std::string&, const sc::Bytes& frame) -> sc::sdk::Result {
            if (!channel_ || !channel_->send(sc::bytesToQByteArray(frame)))
                return {sc::sdk::Status::SendFailed, "fileserver channel send failed"};
            return {};
        });
    service->setEventHandler([this](const sc::filetransfer::FileTransferEvent& event) {
        using EventType = sc::filetransfer::EventType;
        const bool terminal = event.type == EventType::Completed ||
                              event.type == EventType::Failed ||
                              event.type == EventType::Cancelled;
        const double ratio = event.totalSize > 0
            ? std::min(1.0, static_cast<double>(event.transferredBytes) /
                                static_cast<double>(event.totalSize))
            : (event.type == EventType::Completed ? 1.0 : 0.0);
        std::string state = "running";
        std::string error;
        if (event.type == EventType::Completed) {
            state = "done";
        } else if (event.type == EventType::Failed ||
                   event.type == EventType::Cancelled) {
            state = "failed";
            error = event.message.empty() ? "file transfer failed" : event.message;
        }
        if (log_) {
            if (event.type == EventType::Completed) {
                log_("[fileserver-pull] completed path=" + event.path +
                     " bytes=" + std::to_string(event.totalSize));
            } else if (event.type == EventType::Failed) {
                log_("[fileserver-pull] failed path=" + event.path +
                     " error=" + event.message);
            }
        }
        auto it = active_.find(event.transferId);
        if (it == active_.end())
            return;
        PendingFile pending = it->second;
        if (terminal) {
            active_.erase(it);
        } else {
            if (ratio - pending.lastRatio < 0.02 && event.type != EventType::Started)
                return;
            pending.lastRatio = ratio;
            it->second.lastRatio = ratio;
        }
        report(pending.batchId, pending.category, pending.path, state, ratio, error);
        if (terminal)
            schedulePump();
    });

    channel_ = std::move(channel);
    service_ = std::move(service);
    if (log_)
        log_("[fileserver-pull] connected " + request.host + ":" +
             std::to_string(request.port) + " guid=" + request.fileserverGuid +
             " chunk=" + std::to_string(options.chunkSize));
    return true;
}

bool FileServerPullClient::enqueue(const FileServerPullRequest& request,
                                   std::string* error)
{
    if (request.host.empty() || request.port == 0 || request.fileserverGuid.empty() ||
        !isSafeSegment(request.roomDir) || request.files.empty()) {
        for (const auto& item : request.files)
            report(request.batchId, item.category, item.path, "failed", 0,
                   "invalid fileserver pull request");
        if (error)
            *error = "invalid fileserver pull request";
        return false;
    }
    std::uint64_t maxFileSize = 0;
    for (const auto& item : request.files)
        maxFileSize = std::max(maxFileSize, item.size);
    FileServerPullRequest effective = request;
    if (effective.chunkSize == 0)
        effective.chunkSize = maxFileSize > 0 ? chunkSizeFor(maxFileSize) : 1024u * 1024u;
    if (!ensureConnected(effective, error)) {
        const std::string reason =
            (error && !error->empty()) ? *error : "无法连接文件服务器";
        for (const auto& item : request.files)
            report(request.batchId, item.category, item.path, "failed", 0, reason);
        return false;
    }

    std::size_t enqueued = 0;
    for (const auto& item : request.files) {
        if (!isAllowedCategory(item.category) || !isSafeSegment(item.path)) {
            if (log_)
                log_("[fileserver-pull] rejected unsafe path category=" +
                     item.category + " path=" + item.path);
            report(request.batchId, item.category, item.path, "failed", 0,
                   "unsafe file path");
            continue;
        }
        const std::string remotePath =
            request.roomDir + "/" + item.category + "/" + item.path;
        const std::filesystem::path localDir =
            std::filesystem::path(localRoot_) / item.category;
        std::error_code ec;
        std::filesystem::create_directories(localDir, ec);
        PendingFile pending;
        pending.batchId = request.batchId;
        pending.category = item.category;
        pending.path = item.path;
        pending.remotePath = remotePath;
        pending.host = request.host;
        pending.port = request.port;
        pending.fileserverGuid = request.fileserverGuid;
        pending.destination = localDir / item.path;
        report(request.batchId, item.category, item.path, "pending", 0, {});
        queue_.push_back(std::move(pending));
        ++enqueued;
    }
    if (enqueued == 0) {
        if (error)
            *error = "no valid file pull request was accepted";
        return false;
    }
    pumpQueue();
    return true;
}

void FileServerPullClient::schedulePump()
{
    if (pumpScheduled_)
        return;
    pumpScheduled_ = true;
    QTimer::singleShot(0, [this]() {
        pumpScheduled_ = false;
        pumpQueue();
    });
}

void FileServerPullClient::pumpQueue()
{
    if (!active_.empty() || queue_.empty()) {
        return;
    }
    // FileServer 单 TCP 连接只处理一个请求，完成后即关闭；每个文件都建立新连接。
    closeChannel();
    PendingFile pending = std::move(queue_.front());
    queue_.pop_front();
    FileServerPullRequest connectRequest;
    connectRequest.host = pending.host;
    connectRequest.port = pending.port;
    connectRequest.fileserverGuid = pending.fileserverGuid;
    std::string connectError;
    if (!ensureConnected(connectRequest, &connectError)) {
        report(pending.batchId, pending.category, pending.path, "failed", 0, connectError);
        schedulePump();
        return;
    }
    const std::string remotePath = pending.remotePath;
    std::string transferId;
    const auto result = service_->pullFile(pending.fileserverGuid, pending.remotePath,
                                           pending.destination, &transferId);
    if (!result.ok()) {
        if (log_)
            log_("[fileserver-pull] pull start failed path=" + remotePath +
                 " error=" + result.message);
        report(pending.batchId, pending.category, pending.path, "failed", 0,
               result.message.empty() ? "pull start failed" : result.message);
        schedulePump();
        return;
    }
    active_[transferId] = std::move(pending);
    const auto& started = active_[transferId];
    report(started.batchId, started.category, started.path, "running", 0, {});
    if (log_)
        log_("[fileserver-pull] pull started id=" + transferId +
             " path=" + remotePath);
}

} // namespace spgs::player
