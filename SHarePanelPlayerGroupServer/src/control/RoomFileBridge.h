#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace spgs::control {

// Isolates SharePanelClientSdk::FileTransferService headers from the server
// SDK headers: both SDKs define overlapping sc::sdk::Mqtt*/WebSocket* types.
struct RoomFileBridgeOptions {
    std::string selfGuid;
    std::string localRoot;
    std::string outgoingRoot;
};

struct RoomFileEvent {
    int type = 0;
    std::string peerGuid;
    std::string path;
    std::uint64_t transferredBytes = 0;
    std::uint64_t totalSize = 0;
    std::string message;
};

struct RoomFileListEntry {
    std::string path;
    std::uint64_t size = 0;
};

using RoomFileSendHandler =
    std::function<bool(const std::string& peerGuid, const std::string& frame)>;
using RoomFileEventHandler =
    std::function<void(const RoomFileEvent& event)>;
using RoomFileListHandler =
    std::function<void(bool ok, const std::string& error,
                       const std::vector<RoomFileListEntry>& entries)>;
using RoomFileAckHandler =
    std::function<void(bool ok, const std::string& error)>;

class RoomFileBridge final {
public:
    RoomFileBridge(const RoomFileBridgeOptions& options,
                   RoomFileSendHandler sendHandler);
    ~RoomFileBridge();

    RoomFileBridge(const RoomFileBridge&) = delete;
    RoomFileBridge& operator=(const RoomFileBridge&) = delete;

    bool pushFile(const std::string& targetGuid,
                  const std::string& sourcePath,
                  const std::string& remotePath,
                  std::string* transferId,
                  std::string* error);
    bool pullFile(const std::string& ownerGuid,
                  const std::string& remotePath,
                  const std::string& destinationPath,
                  std::string* transferId,
                  std::string* error);
    bool listDirectory(const std::string& targetGuid,
                       const std::string& relativePath,
                       RoomFileListHandler handler,
                       std::string* error);
    bool requestFileSystemAction(const std::string& targetGuid,
                                 const std::string& relativePath,
                                 bool mkdir,
                                 RoomFileAckHandler handler,
                                 std::string* error);

    bool handleFrame(const std::string& senderGuid,
                     const std::string& frame,
                     std::string* error);
    void setEventHandler(RoomFileEventHandler handler);

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace spgs::control
