#include "control/RoomFileBridge.h"

#include "SharePanel/File/FileTransferService.h"
#include "SharePanel/SDK/SharePanelClientSdk.h"

namespace spgs::control {

namespace {

sc::Bytes toBytes(const std::string& frame)
{
    return sc::Bytes(frame.begin(), frame.end());
}

std::string toString(const sc::Bytes& frame)
{
    return std::string(frame.begin(), frame.end());
}

} // namespace

class RoomFileBridge::Impl final {
public:
    Impl(const RoomFileBridgeOptions& options, RoomFileSendHandler sendHandler)
        : sendHandler_(std::move(sendHandler)) {
        sc::filetransfer::FileTransferOptions fileOptions;
        fileOptions.selfGuid = options.selfGuid;
        fileOptions.localRoot = options.localRoot;
        fileOptions.outgoingRoot = options.outgoingRoot;
        fileOptions.incomingDirectory = "incoming";
        service_ = std::make_unique<sc::filetransfer::FileTransferService>(
            fileOptions,
            [this](const std::string& peerGuid, const sc::Bytes& frame)
                -> sc::sdk::Result {
                if (!sendHandler_) {
                    return sc::sdk::Result(sc::sdk::Status::NotStarted,
                                           "file send handler is not configured");
                }
                if (!sendHandler_(peerGuid, toString(frame))) {
                    return sc::sdk::Result(sc::sdk::Status::SendFailed,
                                           "file frame send failed");
                }
                return sc::sdk::Result{};
            });
        service_->setEventHandler(
            [this](const sc::filetransfer::FileTransferEvent& event) {
                if (!eventHandler_) {
                    return;
                }
                RoomFileEvent out;
                out.type = static_cast<int>(event.type);
                out.peerGuid = event.peerGuid;
                out.path = event.path;
                out.transferredBytes = event.transferredBytes;
                out.totalSize = event.totalSize;
                out.message = event.message;
                eventHandler_(out);
            });
    }

    bool pushFile(const std::string& targetGuid,
                  const std::string& sourcePath,
                  const std::string& remotePath,
                  std::string* transferId,
                  std::string* error) {
        const auto result = service_->pushFile(
            targetGuid, sourcePath, remotePath, transferId);
        if (!result.ok() && error) {
            *error = result.message;
        }
        return result.ok();
    }

    bool pullFile(const std::string& ownerGuid,
                  const std::string& remotePath,
                  const std::string& destinationPath,
                  std::string* transferId,
                  std::string* error) {
        const auto result = service_->pullFile(
            ownerGuid, remotePath, destinationPath, transferId);
        if (!result.ok() && error) {
            *error = result.message;
        }
        return result.ok();
    }

    bool listDirectory(const std::string& targetGuid,
                       const std::string& relativePath,
                       RoomFileListHandler handler,
                       std::string* error) {
        const auto result = service_->listDirectory(
            targetGuid, relativePath, false,
            [handler = std::move(handler)](
                const sc::sdk::Result& res,
                const std::vector<sc::filetransfer::FileListEntry>& entries,
                const std::string&) {
                if (!handler) {
                    return;
                }
                std::vector<RoomFileListEntry> out;
                out.reserve(entries.size());
                for (const auto& entry : entries) {
                    out.push_back({entry.path, entry.size});
                }
                handler(res.ok(), res.message, out);
            });
        if (!result.ok() && error) {
            *error = result.message;
        }
        return result.ok();
    }

    bool requestFileSystemAction(const std::string& targetGuid,
                                 const std::string& relativePath,
                                 bool mkdir,
                                 RoomFileAckHandler handler,
                                 std::string* error) {
        const auto result = service_->requestFileSystemAction(
            targetGuid, relativePath, false,
            mkdir ? sc::filetransfer::FileSystemAction::Mkdir
                  : sc::filetransfer::FileSystemAction::Delete,
            [handler = std::move(handler)](const sc::sdk::Result& res,
                                           const std::string&) {
                if (handler) {
                    handler(res.ok(), res.message);
                }
            });
        if (!result.ok() && error) {
            *error = result.message;
        }
        return result.ok();
    }

    bool handleFrame(const std::string& senderGuid,
                     const std::string& frame,
                     std::string* error) {
        return service_->handleFrame(senderGuid, toBytes(frame), error);
    }

    void setEventHandler(RoomFileEventHandler handler) {
        eventHandler_ = std::move(handler);
    }

private:
    RoomFileSendHandler sendHandler_;
    RoomFileEventHandler eventHandler_;
    std::unique_ptr<sc::filetransfer::FileTransferService> service_;
};

RoomFileBridge::RoomFileBridge(const RoomFileBridgeOptions& options,
                               RoomFileSendHandler sendHandler)
    : impl_(std::make_unique<Impl>(options, std::move(sendHandler)))
{
}

RoomFileBridge::~RoomFileBridge() = default;

bool RoomFileBridge::pushFile(const std::string& targetGuid,
                              const std::string& sourcePath,
                              const std::string& remotePath,
                              std::string* transferId,
                              std::string* error)
{
    return impl_->pushFile(targetGuid, sourcePath, remotePath, transferId, error);
}

bool RoomFileBridge::pullFile(const std::string& ownerGuid,
                              const std::string& remotePath,
                              const std::string& destinationPath,
                              std::string* transferId,
                              std::string* error)
{
    return impl_->pullFile(ownerGuid, remotePath, destinationPath, transferId, error);
}

bool RoomFileBridge::listDirectory(const std::string& targetGuid,
                                   const std::string& relativePath,
                                   RoomFileListHandler handler,
                                   std::string* error)
{
    return impl_->listDirectory(targetGuid, relativePath, std::move(handler), error);
}

bool RoomFileBridge::requestFileSystemAction(const std::string& targetGuid,
                                             const std::string& relativePath,
                                             bool mkdir,
                                             RoomFileAckHandler handler,
                                             std::string* error)
{
    return impl_->requestFileSystemAction(
        targetGuid, relativePath, mkdir, std::move(handler), error);
}

bool RoomFileBridge::handleFrame(const std::string& senderGuid,
                                 const std::string& frame,
                                 std::string* error)
{
    return impl_->handleFrame(senderGuid, frame, error);
}

void RoomFileBridge::setEventHandler(RoomFileEventHandler handler)
{
    impl_->setEventHandler(std::move(handler));
}

} // namespace spgs::control
