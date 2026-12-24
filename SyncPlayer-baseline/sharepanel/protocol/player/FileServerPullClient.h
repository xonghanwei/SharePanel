#pragma once

#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "SharePanel/File/FileTransferService.h"

namespace spgs::player {

struct FileServerPullItem {
    std::string category;
    std::string path;
    std::uint64_t size = 0;
};

struct FileServerPullRequest {
    std::string batchId;
    std::string host;
    std::uint16_t port = 19605;
    std::string fileserverGuid;
    std::string roomDir;
    std::uint32_t chunkSize = 0; // 0 => 按文件大小自动分级
    std::vector<FileServerPullItem> files;
};

struct FilePullProgress {
    std::string batchId;
    std::string guid;
    std::string category;
    std::string path;
    std::string state; // "running" | "done" | "failed"
    double ratio = 0.0;
    std::string error;
};

using FilePullResultHandler = std::function<void(const FilePullProgress&)>;

/**
 * 播放器直连文件服务器的拉取组件。
 *
 * 基于 SharePanelClientSdk 的 TcpClientChannel + FileTransferService，
 * 主播与分播各自独立连接文件服务器 TCP 协议端口（默认 19605），
 * 从房间根目录 room-<roomId>-<groupId>/<音频|视频|灯光>/<file> 直接拉取素材。
 * 分播不再需要通过主播中转文件。
 */
class FileServerPullClient final {
public:
    using LogHandler = std::function<void(const std::string&)>;

    FileServerPullClient(std::string selfGuid,
                         std::string localRoot,
                         LogHandler log = nullptr,
                         FilePullResultHandler resultHandler = nullptr);
    ~FileServerPullClient();

    void setResultHandler(FilePullResultHandler handler);

    FileServerPullClient(const FileServerPullClient&) = delete;
    FileServerPullClient& operator=(const FileServerPullClient&) = delete;

    bool enqueue(const FileServerPullRequest& request, std::string* error = nullptr);
    bool connected() const;
    void close();

private:
    bool ensureConnected(const FileServerPullRequest& request, std::string* error);
    void closeChannel();
    void pumpQueue();
    void schedulePump();
    void report(const std::string& batchId,
                const std::string& category,
                const std::string& path,
                const std::string& state,
                double ratio,
                const std::string& error);

    std::string selfGuid_;
    std::string localRoot_;
    LogHandler log_;
    FilePullResultHandler resultHandler_;
    struct PendingFile {
        std::string batchId;
        std::string category;
        std::string path;
        std::string remotePath;
        std::string host;
        std::uint16_t port = 19605;
        std::string fileserverGuid;
        std::filesystem::path destination;
        double lastRatio = 0.0;
    };
    // 文件服务器单连接一次只处理一个传输，必须串行下发 pull 请求。
    std::deque<PendingFile> queue_;
    std::unordered_map<std::string, PendingFile> active_;
    bool pumpScheduled_ = false;
    std::unique_ptr<sc::TcpClientChannel> channel_;
    std::unique_ptr<sc::filetransfer::FileTransferService> service_;
    std::string currentHost_;
    std::uint16_t currentPort_ = 0;
    std::string currentServerGuid_;
};

} // namespace spgs::player
