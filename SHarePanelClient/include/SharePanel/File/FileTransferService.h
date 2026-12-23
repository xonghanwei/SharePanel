#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "SharePanel/File/FileTransferProtocol.h"
#include "SharePanel/SDK/SharePanelClientSdk.h"

namespace sc {
namespace filetransfer {

enum class EventType : std::uint8_t {
    Started = 0,
    Progress = 1,
    Completed = 2,
    Failed = 3,
    Cancelled = 4
};

struct FileTransferEvent {
    EventType type = EventType::Started;
    std::string transferId;
    std::string peerGuid;
    bool sender = false;
    bool pull = false;
    std::string path;
    std::uint64_t totalSize = 0;
    std::uint64_t transferredBytes = 0;
    ErrorCode error = ErrorCode::None;
    std::string message;
};

struct FileTransferStats {
    std::uint64_t started = 0;
    std::uint64_t completed = 0;
    std::uint64_t failed = 0;
    std::uint64_t cancelled = 0;
    std::uint64_t sentFrames = 0;
    std::uint64_t receivedFrames = 0;
    std::uint64_t bytesSent = 0;
    std::uint64_t bytesReceived = 0;
};

struct FileTransferOptions {
    std::string selfGuid;
    std::filesystem::path localRoot;
    std::filesystem::path incomingDirectory = "sharepanel_incoming";
    std::filesystem::path outgoingRoot = ".";
    std::uint32_t chunkSize = static_cast<std::uint32_t>(kDefaultChunkBytes);
    bool overwrite = true;
    bool resume = true;
};

using FileTransferSendHandler =
    std::function<sdk::Result(const std::string& peerGuid, const Bytes& frame)>;
using FileTransferEventHandler = std::function<void(const FileTransferEvent& event)>;
using DirectoryListHandler =
    std::function<void(const sdk::Result& result,
                       const std::vector<FileListEntry>& entries,
                       const std::string& requestId)>;
using ChecksumHandler =
    std::function<void(const sdk::Result& result,
                       const FileTransferDigest& sha256,
                       bool hasSha256,
                       const std::string& requestId)>;

enum class FileSystemAction : std::uint8_t {
    Mkdir = 0,
    Delete = 1,
    Rmdir = 2
};

using FileSystemAckHandler =
    std::function<void(const sdk::Result& result, const std::string& requestId)>;

class FileTransferService final {
public:
    FileTransferService(const FileTransferOptions& options,
                        FileTransferSendHandler sendHandler);
    ~FileTransferService();

    FileTransferService(const FileTransferService&) = delete;
    FileTransferService& operator=(const FileTransferService&) = delete;

    sdk::Result pushFile(const std::string& targetGuid,
                         const std::filesystem::path& sourcePath,
                         const std::string& remotePath,
                         std::string* transferId = nullptr);
    sdk::Result pullFile(const std::string& ownerGuid,
                         const std::string& remotePath,
                         const std::filesystem::path& destinationPath,
                         std::string* transferId = nullptr);
    sdk::Result listDirectory(const std::string& targetGuid,
                              const std::string& relativePath,
                              bool incomingRoot,
                              DirectoryListHandler handler,
                              std::string* requestId = nullptr,
                              bool withHash = false);
    sdk::Result requestChecksum(const std::string& targetGuid,
                                const std::string& remotePath,
                                bool incomingRoot,
                                ChecksumHandler handler,
                                std::string* requestId = nullptr);
    sdk::Result requestFileSystemAction(
        const std::string& targetGuid,
        const std::string& relativePath,
        bool incomingRoot,
        FileSystemAction action,
        FileSystemAckHandler handler,
        std::string* requestId = nullptr);
    sdk::Result syncFiles(const std::string& targetGuid,
                          const std::vector<FileSyncItem>& items,
                          FileSystemAckHandler handler,
                          std::string* requestId = nullptr);
    sdk::Result cancel(const std::string& transferId,
                       const std::string& reason = {});

    bool handleFrame(const std::string& senderGuid,
                     const Bytes& frame,
                     std::string* error = nullptr);

    void setEventHandler(FileTransferEventHandler handler);
    FileTransferStats stats() const;
    std::size_t activeTransferCount() const;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace filetransfer
} // namespace sc
