#include "SharePanel/File/FileTransferService.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <fstream>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

#include <QByteArray>
#include <QUuid>

#include "SharePanel/Group/GroupProtocol.h"

#include "../core/Crc32C.h"
#include "../identity/Sha256.h"

namespace sc {
namespace filetransfer {

using sp_index_type = decltype(QByteArray().size());

namespace {

using namespace filetransfer;

constexpr std::size_t kIoBufferBytes = 128u * 1024u;

enum class SessionState {
    WaitingReady,
    Sending,
    WaitingOk,
    Receiving,
    Finished
};

struct Session {
    FileTransferId id{};
    std::string idText;
    std::string peerGuid;
    bool sender = false;
    bool pull = false;
    bool resume = false;
    std::uint32_t chunkSize = static_cast<std::uint32_t>(kDefaultChunkBytes);
    std::uint64_t totalSize = 0;
    std::uint64_t offset = 0;
    std::uint64_t transferred = 0;
    std::uint32_t expectedSequence = 0;
    FileTransferDigest sha256{};
    std::string logicalPath;
    std::filesystem::path sourcePath;
    std::filesystem::path partPath;
    std::filesystem::path finalPath;
    SessionState state = SessionState::WaitingReady;
};

struct PendingList {
    DirectoryListHandler handler;
};

struct PendingFs {
    FileSystemAckHandler handler;
};

bool isUnicastPeer(const std::string& guid) {
    if (guid.empty()) {
        return false;
    }
    if (guid.find_first_of(" \t\r\n,;|:") != std::string::npos ||
        guid.find_first_of("*#+") != std::string::npos) {
        return false;
    }
    std::string lowered;
    lowered.reserve(guid.size());
    for (unsigned char c : guid) {
        lowered.push_back(static_cast<char>(std::tolower(c)));
    }
    return lowered != "all" && lowered != "broadcast" &&
           lowered != "multicast" && lowered != "group";
}

std::string normalizeLogicalPath(const std::string& input) {
    std::string text = input;
    std::replace(text.begin(), text.end(), '\\', '/');
    if (text.empty() || text.front() == '/' ||
        (text.size() >= 2 && text[1] == ':')) {
        return {};
    }
    const std::filesystem::path path(text);
    for (const auto& part : path) {
        const auto name = part.string();
        if (name.empty() || name == "." || name == "..") {
            return {};
        }
    }
    return path.generic_string();
}

std::filesystem::path resolveUnder(const std::filesystem::path& root,
                                   const std::string& logicalPath) {
    const std::filesystem::path base = root.empty() ? std::filesystem::path(".") : root;
    return (base / std::filesystem::path(logicalPath)).lexically_normal();
}

bool ensureParentDirectory(const std::filesystem::path& path,
                           std::string* error) {
    const auto parent = path.parent_path();
    if (parent.empty()) {
        return true;
    }
    std::error_code ec;
    std::filesystem::create_directories(parent, ec);
    if (ec) {
        if (error) {
            *error = "create directory failed: " + ec.message();
        }
        return false;
    }
    return true;
}

bool readFileDigest(const std::filesystem::path& path,
                    FileTransferDigest* digest,
                    std::string* error) {
    if (!digest) {
        return false;
    }
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        if (error) {
            *error = "open file failed: " + path.string();
        }
        return false;
    }
    identity::detail::Sha256Stream sha;
    std::vector<std::uint8_t> buffer(kIoBufferBytes);
    while (input) {
        input.read(reinterpret_cast<char*>(buffer.data()),
                   static_cast<std::streamsize>(buffer.size()));
        const auto count = static_cast<std::size_t>(input.gcount());
        if (count > 0) {
            sha.update(buffer.data(), count);
        }
    }
    if (!input.eof()) {
        if (error) {
            *error = "read file failed: " + path.string();
        }
        return false;
    }
    *digest = sha.finish();
    return true;
}

void removeExecutablePermissions(const std::filesystem::path& path) {
    std::error_code ec;
    std::filesystem::permissions(
        path,
        std::filesystem::perms::owner_exec |
            std::filesystem::perms::group_exec |
            std::filesystem::perms::others_exec,
        std::filesystem::perm_options::remove,
        ec);
}

bool writeChunk(const std::filesystem::path& path,
                std::uint64_t offset,
                const Bytes& data,
                std::string* error) {
    if (!ensureParentDirectory(path, error)) {
        return false;
    }
    std::fstream file(path, std::ios::binary | std::ios::in | std::ios::out);
    if (!file.is_open()) {
        std::ofstream create(path, std::ios::binary);
        if (!create) {
            if (error) {
                *error = "create part file failed: " + path.string();
            }
            return false;
        }
        create.close();
        file.open(path, std::ios::binary | std::ios::in | std::ios::out);
    }
    if (!file) {
        if (error) {
            *error = "open part file failed: " + path.string();
        }
        return false;
    }
    removeExecutablePermissions(path);
    file.seekp(static_cast<std::streamoff>(offset), std::ios::beg);
    if (!data.empty()) {
        file.write(reinterpret_cast<const char*>(data.data()),
                   static_cast<std::streamsize>(data.size()));
    }
    file.flush();
    if (!file) {
        if (error) {
            *error = "write part file failed: " + path.string();
        }
        return false;
    }
    return true;
}

bool commitPart(const std::filesystem::path& part,
                const std::filesystem::path& final,
                bool overwrite,
                std::string* error) {
    if (!ensureParentDirectory(final, error)) {
        return false;
    }
    std::error_code ec;
    if (std::filesystem::exists(final, ec) && overwrite) {
        std::filesystem::remove(final, ec);
        if (ec) {
            if (error) {
                *error = "remove existing file failed: " + ec.message();
            }
            return false;
        }
    }
    std::filesystem::rename(part, final, ec);
    if (ec) {
        if (error) {
            *error = "commit file failed: " + ec.message();
        }
        return false;
    }
    removeExecutablePermissions(final);
    return true;
}

FileTransferId makeTransferId() {
    FileTransferId id{};
    const QByteArray raw = QUuid::createUuid().toRfc4122();
    for (std::size_t i = 0; i < id.size(); ++i) {
        id[i] = static_cast<std::uint8_t>(raw[static_cast<sp_index_type>(i)]);
    }
    return id;
}

bool sameDigest(const FileTransferDigest& lhs, const FileTransferDigest& rhs) {
    return lhs == rhs;
}

} // namespace

class FileTransferService::Impl {
public:
    Impl(FileTransferOptions options, FileTransferSendHandler sendHandler)
        : options_(std::move(options)), send_(std::move(sendHandler)) {
        if (options_.chunkSize == 0 || options_.chunkSize > kMaxChunkBytes) {
            options_.chunkSize = static_cast<std::uint32_t>(kDefaultChunkBytes);
        }
    }

    sdk::Result pushFile(const std::string& targetGuid,
                         const std::filesystem::path& sourcePath,
                         const std::string& remotePath,
                         std::string* transferId) {
        if (!isUnicastPeer(targetGuid) || !send_) {
            return {sdk::Status::InvalidArgument,
                    "a single concrete target guid and send handler are required"};
        }
        std::error_code ec;
        if (!std::filesystem::is_regular_file(sourcePath, ec)) {
            return {sdk::Status::InvalidArgument,
                    "source file does not exist: " + sourcePath.string()};
        }
        const std::string logical = normalizeLogicalPath(
            remotePath.empty() ? sourcePath.filename().string() : remotePath);
        if (logical.empty()) {
            return {sdk::Status::InvalidArgument, "invalid remote path"};
        }

        FileTransferDigest digest{};
        std::string error;
        if (!readFileDigest(sourcePath, &digest, &error)) {
            return {sdk::Status::InternalError, error};
        }
        const std::uint64_t totalSize =
            static_cast<std::uint64_t>(std::filesystem::file_size(sourcePath, ec));
        if (ec) {
            return {sdk::Status::InternalError, "read file size failed: " + ec.message()};
        }

        auto session = std::make_shared<Session>();
        session->id = makeTransferId();
        session->idText = FileTransferCodec::transferIdToString(session->id);
        session->peerGuid = targetGuid;
        session->sender = true;
        session->pull = false;
        session->resume = options_.resume;
        session->chunkSize = options_.chunkSize;
        session->totalSize = totalSize;
        session->sha256 = digest;
        session->logicalPath = logical;
        session->sourcePath = sourcePath;
        session->state = SessionState::WaitingReady;

        if (!insertSession(session)) {
            return {sdk::Status::Busy, "duplicate transfer id"};
        }
        bumpStarted();
        emitEvent(EventType::Started, session);
        if (transferId) {
            *transferId = session->idText;
        }

        FileTransferMessage request;
        request.type = MessageType::Req;
        request.flags = TransferFlagPush;
        request.transferId = session->id;
        request.totalSize = totalSize;
        request.chunkSize = session->chunkSize;
        request.sha256 = digest;
        request.path = logical;
        const auto result = sendToPeer(session, request);
        if (!result.ok()) {
            failSession(session, ErrorCode::PeerSendFailed, result.message, false);
        }
        return result;
    }

    sdk::Result pullFile(const std::string& ownerGuid,
                         const std::string& remotePath,
                         const std::filesystem::path& destinationPath,
                         std::string* transferId) {
        if (!isUnicastPeer(ownerGuid) || destinationPath.empty() || !send_) {
            return {sdk::Status::InvalidArgument,
                    "a single concrete owner guid, remote path and destination are required"};
        }
        const std::string logical = normalizeLogicalPath(remotePath);
        if (logical.empty()) {
            return {sdk::Status::InvalidArgument, "invalid remote path"};
        }

        auto session = std::make_shared<Session>();
        session->id = makeTransferId();
        session->idText = FileTransferCodec::transferIdToString(session->id);
        session->peerGuid = ownerGuid;
        session->sender = false;
        session->pull = true;
        session->resume = options_.resume;
        session->chunkSize = options_.chunkSize;
        session->logicalPath = logical;
        session->finalPath = destinationPath;
        session->partPath = destinationPath;
        session->partPath += ".part";
        session->state = SessionState::WaitingReady;

        if (!insertSession(session)) {
            return {sdk::Status::Busy, "duplicate transfer id"};
        }
        bumpStarted();
        emitEvent(EventType::Started, session);
        if (transferId) {
            *transferId = session->idText;
        }

        FileTransferMessage request;
        request.type = MessageType::Req;
        request.flags = TransferFlagPull;
        request.transferId = session->id;
        request.chunkSize = session->chunkSize;
        request.path = logical;
        const auto result = sendToPeer(session, request);
        if (!result.ok()) {
            failSession(session, ErrorCode::PeerSendFailed, result.message, false);
        }
        return result;
    }

    sdk::Result cancel(const std::string& transferId,
                       const std::string& reason) {
        auto session = findSession(transferId);
        if (!session) {
            return {sdk::Status::InvalidArgument, "unknown transfer id"};
        }
        FileTransferMessage message;
        message.type = MessageType::Cancel;
        message.flags = session->pull ? TransferFlagPull : TransferFlagPush;
        message.code = static_cast<std::uint8_t>(ErrorCode::Cancelled);
        message.transferId = session->id;
        message.error = reason;
        const auto result = sendToPeer(session, message);
        removeSession(transferId);
        bumpCancelled();
        emitEvent(EventType::Cancelled, session, ErrorCode::Cancelled, reason);
        return result;
    }

    bool handleFrame(const std::string& senderGuid,
                     const Bytes& frame,
                     std::string* error) {
        if (!FileTransferCodec::isFileTransferMessage(frame)) {
            return false;
        }
        FileTransferMessage message;
        if (!FileTransferCodec::decode(frame, &message, error)) {
            return true;
        }

        GroupDataRouting routing;
        Bytes body;
        const bool decodedRouting =
            decodeGroupDataMessage(frame, &routing, &body);
        const bool directRequest =
            decodedRouting && !routing.guid.empty() &&
            routing.guid == senderGuid;
        const bool serverDelivered =
            decodedRouting && routing.guid.empty() &&
            routing.kind == kGroupDataDeliver &&
            routing.senderGuid == senderGuid;
        if (!directRequest && !serverDelivered) {
            if (error) {
                *error = "file frame is not addressed to a single unicast peer"
                         "(sender=" + senderGuid +
                         ",routingGuid=" + routing.guid +
                         ",routingSender=" + routing.senderGuid +
                         ",routingKind=" + routing.kind +
                         ",routingTarget=" + routing.targetGuid +
                         ",self=" + options_.selfGuid + ")";
            }
            return true;
        }
        if (!isUnicastPeer(senderGuid) ||
            !isUnicastPeer(routing.targetGuid) ||
            (!options_.selfGuid.empty() &&
             routing.targetGuid != options_.selfGuid)) {
            if (error) {
                *error = "file frame is not addressed to a single unicast peer"
                         "(sender=" + senderGuid +
                         ",routingTarget=" + routing.targetGuid +
                         ",self=" + options_.selfGuid + ")";
            }
            return true;
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ++stats_.receivedFrames;
            stats_.bytesReceived += frame.size();
        }

        switch (message.type) {
        case MessageType::Req:
            handleRequest(senderGuid, message);
            break;
        case MessageType::ListReq:
            handleListRequest(senderGuid, message);
            break;
        case MessageType::ListEnd:
            handleListResponse(message, false);
            break;
        case MessageType::Mkdir:
        case MessageType::Delete:
        case MessageType::Rmdir:
            handleFsCommand(senderGuid, message);
            break;
        case MessageType::SyncReq:
            handleSyncRequest(senderGuid, message);
            break;
        case MessageType::Ready:
            handleReady(message);
            break;
        case MessageType::Data:
            handleData(message);
            break;
        case MessageType::Done:
            handleDone(message);
            break;
        case MessageType::Ok:
            handleOk(message);
            break;
        case MessageType::Error:
        case MessageType::Cancel:
            handlePeerFailure(message);
            break;
        default:
            if (error) {
                *error = "unsupported file transfer message";
            }
            break;
        }
        return true;
    }

    void setEventHandler(FileTransferEventHandler handler) {
        std::lock_guard<std::mutex> lock(mutex_);
        handler_ = std::move(handler);
    }

    FileTransferStats stats() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return stats_;
    }

    std::size_t activeTransferCount() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return sessions_.size();
    }

private:
    bool insertSession(const std::shared_ptr<Session>& session) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (sessions_.count(session->idText) != 0) {
            return false;
        }
        sessions_.emplace(session->idText, session);
        return true;
    }

    std::shared_ptr<Session> findSession(const std::string& transferId) const {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = sessions_.find(transferId);
        return it == sessions_.end() ? nullptr : it->second;
    }

    void removeSession(const std::string& transferId) {
        std::lock_guard<std::mutex> lock(mutex_);
        sessions_.erase(transferId);
    }

    bool sessionActive(const std::shared_ptr<Session>& session) const {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = sessions_.find(session->idText);
        return it != sessions_.end() && it->second == session;
    }

    sdk::Result sendRaw(const std::string& peerGuid,
                        const FileTransferMessage& message) {
        if (!send_) {
            return {sdk::Status::NotStarted, "send handler is not configured"};
        }
        const Bytes wire = FileTransferCodec::encode(
            message, options_.selfGuid, peerGuid);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ++stats_.sentFrames;
            stats_.bytesSent += wire.size();
        }
        return send_(peerGuid, wire);
    }

    sdk::Result sendToPeer(const std::shared_ptr<Session>& session,
                           const FileTransferMessage& message) {
        return sendRaw(session->peerGuid, message);
    }

    void handleListRequest(const std::string& senderGuid,
                           const FileTransferMessage& request) {
        const std::string relative = request.path.empty()
                                         ? std::string()
                                         : normalizeLogicalPath(request.path);
        if (!request.path.empty() && relative.empty()) {
            sendError(senderGuid, request.transferId, ErrorCode::PathRejected,
                      "invalid directory path");
            return;
        }
        std::error_code ec;
        const bool incomingRoot = (request.flags & TransferFlagPull) != 0;
        const bool withHash = (request.flags & TransferFlagWithHash) != 0;
        const std::filesystem::path target = resolveUnder(
            effectiveRoot(incomingRoot),
            relative);

        if (std::filesystem::is_regular_file(target, ec)) {
            FileListEntry entry;
            entry.path = target.filename().string();
            entry.size = static_cast<std::uint64_t>(std::filesystem::file_size(target, ec));
            ec.clear();
            if (!ec) {
                const auto mtime = std::filesystem::last_write_time(target, ec);
                if (!ec) {
                    entry.mtimeMs = static_cast<std::uint64_t>(
                        std::chrono::duration_cast<std::chrono::milliseconds>(
                            mtime.time_since_epoch())
                            .count());
                }
            }
            ec.clear();
            if (withHash) {
                FileTransferDigest digest{};
                std::string error;
                if (!readFileDigest(target, &digest, &error)) {
                    sendError(senderGuid, request.transferId, ErrorCode::IoError,
                              error);
                    return;
                }
                entry.sha256 = digest;
                entry.hasSha256 = true;
            }

            FileTransferMessage response;
            response.type = MessageType::ListEnd;
            response.operation = FileOperation::List;
            response.transferId = request.transferId;
            response.count = 1;
            response.entries.push_back(std::move(entry));
            sendRaw(senderGuid, response);
            return;
        }
        ec.clear();
        if (!std::filesystem::is_directory(target, ec)) {
            sendError(senderGuid, request.transferId, ErrorCode::FileNotFound,
                      "directory not found");
            return;
        }

        FileTransferMessage response;
        response.type = MessageType::ListEnd;
        response.operation = FileOperation::List;
        response.transferId = request.transferId;
        for (std::filesystem::directory_iterator it(target, ec), end;
             !ec && it != end; it.increment(ec)) {
            FileListEntry entry;
            entry.path = it->path().filename().string();
            entry.directory = it->is_directory(ec);
            if (!ec && !entry.directory) {
                entry.size = it->file_size(ec);
                if (withHash && !ec) {
                    FileTransferDigest digest{};
                    std::string error;
                    if (!readFileDigest(it->path(), &digest, &error)) {
                        sendError(senderGuid, request.transferId,
                                  ErrorCode::IoError, error);
                        return;
                    }
                    entry.sha256 = digest;
                    entry.hasSha256 = true;
                }
            }
            if (!ec) {
                const auto mtime = it->last_write_time(ec);
                if (!ec) {
                    entry.mtimeMs = static_cast<std::uint64_t>(
                        std::chrono::duration_cast<std::chrono::milliseconds>(
                            mtime.time_since_epoch())
                            .count());
                }
            }
            ec.clear();
            response.entries.push_back(std::move(entry));
        }
        response.count = static_cast<std::uint32_t>(response.entries.size());
        sendRaw(senderGuid, response);
    }

    void handleListResponse(const FileTransferMessage& message, bool failed) {
        const std::string id =
            FileTransferCodec::transferIdToString(message.transferId);
        std::shared_ptr<PendingList> pending;
        {
            std::lock_guard<std::mutex> lock(listMutex_);
            const auto it = pendingLists_.find(id);
            if (it == pendingLists_.end()) {
                return;
            }
            pending = it->second;
            pendingLists_.erase(it);
        }
        if (!pending || !pending->handler) {
            return;
        }
        if (failed) {
            const std::string detail = message.error.empty()
                                           ? std::string("peer list failed")
                                           : message.error;
            pending->handler({sdk::Status::InternalError, detail}, {}, id);
        } else {
            pending->handler({}, message.entries, id);
        }
    }

    void handleFsCommand(const std::string& senderGuid,
                         const FileTransferMessage& message) {
        const std::string logical = normalizeLogicalPath(message.path);
        if (logical.empty()) {
            sendError(senderGuid, message.transferId, ErrorCode::PathRejected,
                      "invalid file system path");
            return;
        }
        const bool incomingRoot = (message.flags & TransferFlagPull) != 0;
        const std::filesystem::path target =
            resolveUnder(effectiveRoot(incomingRoot), logical);
        std::error_code ec;
        if (message.type == MessageType::Mkdir) {
            std::filesystem::create_directories(target, ec);
        } else if (message.type == MessageType::Delete) {
            if (!std::filesystem::is_regular_file(target, ec)) {
                sendError(senderGuid, message.transferId, ErrorCode::FileNotFound,
                          "file not found");
                return;
            }
            std::filesystem::remove(target, ec);
        } else if (message.type == MessageType::Rmdir) {
            if (!std::filesystem::is_directory(target, ec)) {
                sendError(senderGuid, message.transferId, ErrorCode::FileNotFound,
                          "directory not found");
                return;
            }
            std::filesystem::remove_all(target, ec);
        }
        if (ec) {
            sendError(senderGuid, message.transferId, ErrorCode::IoError,
                      ec.message());
            return;
        }
        FileTransferMessage ack;
        ack.type = MessageType::Ok;
        ack.operation = message.operation;
        ack.transferId = message.transferId;
        sendRaw(senderGuid, ack);
    }

    void handleSyncRequest(const std::string& senderGuid,
                           const FileTransferMessage& message) {
        std::error_code ec;
        for (const FileSyncItem& item : message.syncItems) {
            if (item.action == SyncAction::Skip) {
                continue;
            }
            if (item.action == SyncAction::Copy) {
                const std::string sourceLogical = normalizeLogicalPath(item.sourcePath);
                const std::string targetLogical = normalizeLogicalPath(item.targetPath);
                if (sourceLogical.empty() || targetLogical.empty()) {
                    sendError(senderGuid, message.transferId, ErrorCode::PathRejected,
                              "invalid sync path");
                    return;
                }
                const std::filesystem::path source =
                    resolveUnder(effectiveRoot(false), sourceLogical);
                const std::filesystem::path target =
                    resolveUnder(effectiveRoot(true), targetLogical);
                if (!std::filesystem::is_regular_file(source, ec)) {
                    sendError(senderGuid, message.transferId, ErrorCode::FileNotFound,
                              "sync source not found: " + sourceLogical);
                    return;
                }
                std::string parentError;
                if (!ensureParentDirectory(target, &parentError)) {
                    sendError(senderGuid, message.transferId, ErrorCode::IoError,
                              parentError);
                    return;
                }
                std::filesystem::copy_file(
                    source, target, std::filesystem::copy_options::overwrite_existing, ec);
            } else {
                const std::string logical = normalizeLogicalPath(item.targetPath);
                if (logical.empty()) {
                    sendError(senderGuid, message.transferId, ErrorCode::PathRejected,
                              "invalid sync path");
                    return;
                }
                const std::filesystem::path target =
                    resolveUnder(effectiveRoot(true), logical);
                if (item.action == SyncAction::Delete) {
                    if (std::filesystem::exists(target, ec)) {
                        std::filesystem::remove(target, ec);
                    }
                } else if (item.action == SyncAction::Rmdir) {
                    if (std::filesystem::is_directory(target, ec)) {
                        std::filesystem::remove_all(target, ec);
                    }
                }
            }
            if (ec) {
                sendError(senderGuid, message.transferId, ErrorCode::IoError,
                          ec.message());
                return;
            }
            ec.clear();
        }
        FileTransferMessage ack;
        ack.type = MessageType::Ok;
        ack.operation = FileOperation::Sync;
        ack.transferId = message.transferId;
        sendRaw(senderGuid, ack);
    }

    void handleFsAck(const FileTransferMessage& message, bool failed) {
        const std::string id =
            FileTransferCodec::transferIdToString(message.transferId);
        std::shared_ptr<PendingFs> pending;
        {
            std::lock_guard<std::mutex> lock(fsMutex_);
            const auto it = pendingFs_.find(id);
            if (it == pendingFs_.end()) {
                return;
            }
            pending = it->second;
            pendingFs_.erase(it);
        }
        if (!pending || !pending->handler) {
            return;
        }
        if (failed) {
            const std::string detail = message.error.empty()
                                           ? std::string("file system command failed")
                                           : message.error;
            pending->handler({sdk::Status::InternalError, detail}, id);
        } else {
            pending->handler({}, id);
        }
    }

public:
    sdk::Result listDirectory(const std::string& targetGuid,
                              const std::string& relativePath,
                              bool incomingRoot,
                              DirectoryListHandler handler,
                              std::string* requestId,
                              bool withHash) {
        if (!isUnicastPeer(targetGuid) || !send_) {
            return {sdk::Status::InvalidArgument,
                    "a single concrete target guid is required"};
        }
        if (!handler) {
            return {sdk::Status::InvalidArgument, "directory list handler is required"};
        }
        const std::string relative = relativePath.empty()
                                         ? std::string()
                                         : normalizeLogicalPath(relativePath);
        if (!relativePath.empty() && relative.empty()) {
            return {sdk::Status::InvalidArgument, "invalid directory path"};
        }

        const FileTransferId id = makeTransferId();
        const std::string idText = FileTransferCodec::transferIdToString(id);
        auto pending = std::make_shared<PendingList>();
        pending->handler = std::move(handler);
        {
            std::lock_guard<std::mutex> lock(listMutex_);
            pendingLists_[idText] = pending;
        }
        if (requestId) {
            *requestId = idText;
        }

        FileTransferMessage request;
        request.type = MessageType::ListReq;
        request.operation = FileOperation::List;
        request.flags = static_cast<std::uint8_t>(
            TransferFlagWithMtime | (incomingRoot ? TransferFlagPull : 0) |
            (withHash ? TransferFlagWithHash : 0));
        request.transferId = id;
        request.path = relative;
        const auto sent = sendRaw(targetGuid, request);
        if (!sent.ok()) {
            std::lock_guard<std::mutex> lock(listMutex_);
            pendingLists_.erase(idText);
            return sent;
        }
        return {};
    }

    sdk::Result requestChecksum(const std::string& targetGuid,
                                const std::string& remotePath,
                                bool incomingRoot,
                                ChecksumHandler handler,
                                std::string* requestId) {
        if (!handler) {
            return {sdk::Status::InvalidArgument,
                    "checksum handler is required"};
        }
        return listDirectory(
            targetGuid, remotePath, incomingRoot,
            [handler](const sdk::Result& result,
                      const std::vector<FileListEntry>& entries,
                      const std::string& id) {
                if (!handler) {
                    return;
                }
                if (!result.ok()) {
                    handler(result, {}, false, id);
                    return;
                }
                for (const FileListEntry& entry : entries) {
                    if (!entry.directory && entry.hasSha256) {
                        handler({}, entry.sha256, true, id);
                        return;
                    }
                }
                handler({sdk::Status::InternalError,
                         "peer did not return a file checksum"},
                        {}, false, id);
            },
            requestId, true);
    }

    sdk::Result requestFileSystemAction(
        const std::string& targetGuid,
        const std::string& relativePath,
        bool incomingRoot,
        FileSystemAction action,
        FileSystemAckHandler handler,
        std::string* requestId) {
        if (!isUnicastPeer(targetGuid) || !send_) {
            return {sdk::Status::InvalidArgument,
                    "a single concrete target guid is required"};
        }
        if (!handler) {
            return {sdk::Status::InvalidArgument, "file system ack handler is required"};
        }
        const std::string logical = normalizeLogicalPath(relativePath);
        if (logical.empty()) {
            return {sdk::Status::InvalidArgument, "invalid file system path"};
        }

        const FileTransferId id = makeTransferId();
        const std::string idText = FileTransferCodec::transferIdToString(id);
        auto pending = std::make_shared<PendingFs>();
        pending->handler = std::move(handler);
        {
            std::lock_guard<std::mutex> lock(fsMutex_);
            pendingFs_[idText] = pending;
        }
        if (requestId) {
            *requestId = idText;
        }

        FileTransferMessage request;
        switch (action) {
        case FileSystemAction::Mkdir:
            request.type = MessageType::Mkdir;
            request.operation = FileOperation::Mkdir;
            break;
        case FileSystemAction::Delete:
            request.type = MessageType::Delete;
            request.operation = FileOperation::Delete;
            break;
        case FileSystemAction::Rmdir:
            request.type = MessageType::Rmdir;
            request.operation = FileOperation::Rmdir;
            break;
        }
        request.flags = incomingRoot ? TransferFlagPull : 0;
        request.transferId = id;
        request.path = logical;
        const auto sent = sendRaw(targetGuid, request);
        if (!sent.ok()) {
            std::lock_guard<std::mutex> lock(fsMutex_);
            pendingFs_.erase(idText);
            return sent;
        }
        return {};
    }

    sdk::Result syncFiles(const std::string& targetGuid,
                          const std::vector<FileSyncItem>& items,
                          FileSystemAckHandler handler,
                          std::string* requestId) {
        if (!isUnicastPeer(targetGuid) || !send_) {
            return {sdk::Status::InvalidArgument,
                    "a single concrete target guid is required"};
        }
        if (!handler) {
            return {sdk::Status::InvalidArgument, "sync ack handler is required"};
        }
        const FileTransferId id = makeTransferId();
        const std::string idText = FileTransferCodec::transferIdToString(id);
        auto pending = std::make_shared<PendingFs>();
        pending->handler = std::move(handler);
        {
            std::lock_guard<std::mutex> lock(fsMutex_);
            pendingFs_[idText] = pending;
        }
        if (requestId) {
            *requestId = idText;
        }

        FileTransferMessage request;
        request.type = MessageType::SyncReq;
        request.operation = FileOperation::Sync;
        request.flags = TransferFlagRecursive;
        request.transferId = id;
        request.syncItems = items;
        const auto sent = sendRaw(targetGuid, request);
        if (!sent.ok()) {
            std::lock_guard<std::mutex> lock(fsMutex_);
            pendingFs_.erase(idText);
            return sent;
        }
        return {};
    }

private:
    const std::filesystem::path& effectiveRoot(bool incomingRoot) const {
        return options_.localRoot.empty()
                   ? (incomingRoot ? options_.incomingDirectory
                                   : options_.outgoingRoot)
                   : options_.localRoot;
    }

    void sendError(const std::string& peerGuid,
                   const FileTransferId& transferId,
                   ErrorCode code,
                   const std::string& message) {
        FileTransferMessage error;
        error.type = MessageType::Error;
        error.code = static_cast<std::uint8_t>(code);
        error.transferId = transferId;
        error.error = message;
        sendRaw(peerGuid, error);
    }

    void failSession(const std::shared_ptr<Session>& session,
                     ErrorCode code,
                     const std::string& message,
                     bool notifyPeer = true) {
        if (!sessionActive(session)) {
            return;
        }
        if (notifyPeer && code != ErrorCode::Cancelled) {
            sendError(session->peerGuid, session->id, code, message);
        }
        removeSession(session->idText);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ++stats_.failed;
        }
        emitEvent(EventType::Failed, session, code, message);
    }

    void completeSession(const std::shared_ptr<Session>& session) {
        if (!sessionActive(session)) {
            return;
        }
        removeSession(session->idText);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ++stats_.completed;
        }
        emitEvent(EventType::Completed, session);
    }

    void bumpStarted() {
        std::lock_guard<std::mutex> lock(mutex_);
        ++stats_.started;
    }

    void bumpCancelled() {
        std::lock_guard<std::mutex> lock(mutex_);
        ++stats_.cancelled;
    }

    void emitEvent(EventType type,
              const std::shared_ptr<Session>& session,
              ErrorCode code = ErrorCode::None,
              const std::string& message = {}) {
        FileTransferEventHandler handler;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            handler = handler_;
        }
        if (!handler) {
            return;
        }
        FileTransferEvent event;
        event.type = type;
        event.transferId = session->idText;
        event.peerGuid = session->peerGuid;
        event.sender = session->sender;
        event.pull = session->pull;
        event.path = session->finalPath.empty() ? session->logicalPath
                                                : session->finalPath.string();
        event.totalSize = session->totalSize;
        event.transferredBytes = session->transferred;
        event.error = code;
        event.message = message;
        handler(event);
    }

    void emitProgress(const std::shared_ptr<Session>& session) {
        FileTransferEventHandler handler;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            handler = handler_;
        }
        if (!handler) {
            return;
        }
        FileTransferEvent event;
        event.type = EventType::Progress;
        event.transferId = session->idText;
        event.peerGuid = session->peerGuid;
        event.sender = session->sender;
        event.pull = session->pull;
        event.path = session->logicalPath;
        event.totalSize = session->totalSize;
        event.transferredBytes = session->transferred;
        handler(event);
    }

    void handleRequest(const std::string& senderGuid,
                       const FileTransferMessage& message) {
        const bool pull = (message.flags & TransferFlagPull) != 0;
        FileTransferId id = message.transferId;
        const std::string idText = FileTransferCodec::transferIdToString(id);
        if (findSession(idText)) {
            sendError(senderGuid, id, ErrorCode::DuplicateTransfer,
                      "duplicate transfer id");
            return;
        }
        const std::string logical = normalizeLogicalPath(message.path);
        if (logical.empty()) {
            sendError(senderGuid, id, ErrorCode::PathRejected, "invalid remote path");
            return;
        }

        auto session = std::make_shared<Session>();
        session->id = id;
        session->idText = idText;
        session->peerGuid = senderGuid;
        session->sender = pull;
        session->pull = pull;
        session->resume = (message.flags & TransferFlagResume) != 0 || options_.resume;
        session->chunkSize = message.chunkSize == 0
                                 ? options_.chunkSize
                                 : std::min<std::uint32_t>(
                                       message.chunkSize, options_.chunkSize);
        if (session->chunkSize == 0 || session->chunkSize > kMaxChunkBytes) {
            session->chunkSize = static_cast<std::uint32_t>(kDefaultChunkBytes);
        }
        session->logicalPath = logical;
        session->state = pull ? SessionState::Sending : SessionState::Receiving;

        if (pull) {
            session->sourcePath = resolveUnder(effectiveRoot(false), logical);
            std::error_code ec;
            if (!std::filesystem::is_regular_file(session->sourcePath, ec)) {
                sendError(senderGuid, id, ErrorCode::FileNotFound,
                          "source file does not exist: " + logical);
                return;
            }
            std::string error;
            if (!readFileDigest(session->sourcePath, &session->sha256, &error)) {
                sendError(senderGuid, id, ErrorCode::IoError, error);
                return;
            }
            session->totalSize = static_cast<std::uint64_t>(
                std::filesystem::file_size(session->sourcePath, ec));
            session->offset = std::min<std::uint64_t>(message.offset, session->totalSize);
            session->transferred = session->offset;
            session->expectedSequence =
                static_cast<std::uint32_t>(session->offset / session->chunkSize);
        } else {
            session->finalPath = resolveUnder(effectiveRoot(true), logical);
            session->partPath = session->finalPath;
            session->partPath += ".part";
            session->totalSize = message.totalSize;
            session->sha256 = message.sha256;
            session->offset = 0;
            session->transferred = 0;
            session->expectedSequence = 0;
            std::error_code ec;
            if (session->resume &&
                std::filesystem::is_regular_file(session->partPath, ec)) {
                const auto partSize = static_cast<std::uint64_t>(
                    std::filesystem::file_size(session->partPath, ec));
                if (!ec && partSize <= session->totalSize) {
                    session->offset = partSize;
                    session->transferred = partSize;
                    session->expectedSequence = static_cast<std::uint32_t>(
                        partSize / session->chunkSize);
                }
            }
            if (std::filesystem::exists(session->finalPath, ec) &&
                !options_.overwrite && session->offset == 0) {
                sendError(senderGuid, id, ErrorCode::PathRejected,
                          "destination file already exists");
                return;
            }
        }

        if (!insertSession(session)) {
            sendError(senderGuid, id, ErrorCode::DuplicateTransfer,
                      "duplicate transfer id");
            return;
        }
        bumpStarted();
        emitEvent(EventType::Started, session);

        FileTransferMessage ready;
        ready.type = MessageType::Ready;
        ready.flags = pull ? TransferFlagPull : TransferFlagPush;
        ready.transferId = id;
        ready.totalSize = session->totalSize;
        ready.offset = session->offset;
        ready.chunkSize = session->chunkSize;
        ready.sha256 = session->sha256;
        ready.path = logical;
        const auto result = sendToPeer(session, ready);
        if (!result.ok()) {
            failSession(session, ErrorCode::PeerSendFailed, result.message, false);
            return;
        }
        if (pull) {
            startSending(session);
        }
    }

    void handleReady(const FileTransferMessage& message) {
        auto session = findSession(FileTransferCodec::transferIdToString(
            message.transferId));
        if (!session || session->state != SessionState::WaitingReady) {
            return;
        }
        const bool pull = (message.flags & TransferFlagPull) != 0;
        if (pull != session->pull) {
            failSession(session, ErrorCode::InvalidFrame, "transfer mode mismatch");
            return;
        }
        if (message.chunkSize == 0 || message.chunkSize > kMaxChunkBytes) {
            failSession(session, ErrorCode::InvalidFrame, "invalid chunk size");
            return;
        }
        session->chunkSize = message.chunkSize;
        session->totalSize = message.totalSize;
        session->offset = message.offset;
        session->transferred = message.offset;
        session->expectedSequence =
            static_cast<std::uint32_t>(message.offset / message.chunkSize);
        session->sha256 = message.sha256;

        if (session->sender) {
            std::error_code ec;
            if (!std::filesystem::is_regular_file(session->sourcePath, ec)) {
                failSession(session, ErrorCode::FileNotFound, "source file missing");
                return;
            }
            startSending(session);
            return;
        }

        if (!ensureParentDirectory(session->partPath, nullptr)) {
            failSession(session, ErrorCode::IoError, "create part directory failed");
            return;
        }
        session->state = SessionState::Receiving;
        emitProgress(session);
    }

    void startSending(const std::shared_ptr<Session>& session) {
        if (!sessionActive(session)) {
            return;
        }
        session->state = SessionState::Sending;
        std::ifstream input(session->sourcePath, std::ios::binary);
        if (!input) {
            failSession(session, ErrorCode::IoError,
                        "open source file failed: " + session->sourcePath.string());
            return;
        }
        input.seekg(static_cast<std::streamoff>(session->offset), std::ios::beg);
        if (!input) {
            failSession(session, ErrorCode::IoError, "seek source file failed");
            return;
        }

        std::uint64_t offset = session->offset;
        std::uint32_t sequence = session->expectedSequence;
        while (offset < session->totalSize && sessionActive(session)) {
            const std::size_t want = static_cast<std::size_t>(std::min<std::uint64_t>(
                session->chunkSize, session->totalSize - offset));
            Bytes payload(want);
            input.read(reinterpret_cast<char*>(payload.data()),
                       static_cast<std::streamsize>(payload.size()));
            if (static_cast<std::size_t>(input.gcount()) != payload.size()) {
                failSession(session, ErrorCode::IoError, "read source file failed");
                return;
            }
            FileTransferMessage data;
            data.type = MessageType::Data;
            data.flags = session->pull ? TransferFlagPull : TransferFlagPush;
            data.transferId = session->id;
            data.offset = offset;
            data.length = static_cast<std::uint32_t>(payload.size());
            data.crc32 = detail::crc32c(payload);
            data.sequence = sequence;
            data.chunkSize = session->chunkSize;
            data.totalSize = session->totalSize;
            data.sha256 = session->sha256;
            data.payload = std::move(payload);
            const auto result = sendToPeer(session, data);
            if (!result.ok()) {
                failSession(session, ErrorCode::PeerSendFailed, result.message, false);
                return;
            }
            offset += data.length;
            ++sequence;
            session->transferred = offset;
            session->expectedSequence = sequence;
            emitProgress(session);
        }

        FileTransferMessage done;
        done.type = MessageType::Done;
        done.flags = session->pull ? TransferFlagPull : TransferFlagPush;
        done.transferId = session->id;
        done.totalSize = session->totalSize;
        done.sha256 = session->sha256;
        done.path = session->logicalPath;
        session->state = SessionState::WaitingOk;
        const auto result = sendToPeer(session, done);
        if (!result.ok()) {
            failSession(session, ErrorCode::PeerSendFailed, result.message, false);
        }
    }

    void handleData(const FileTransferMessage& message) {
        auto session = findSession(FileTransferCodec::transferIdToString(
            message.transferId));
        if (!session || session->sender || session->state != SessionState::Receiving) {
            return;
        }
        if (message.offset != session->transferred ||
            message.sequence != session->expectedSequence) {
            failSession(session, ErrorCode::SequenceMismatch,
                        "unexpected chunk sequence or offset");
            return;
        }
        if (message.length != message.payload.size()) {
            failSession(session, ErrorCode::InvalidFrame, "chunk length mismatch");
            return;
        }
        if (session->totalSize != 0 &&
            message.offset + message.length > session->totalSize) {
            failSession(session, ErrorCode::InvalidFrame, "chunk exceeds file size");
            return;
        }
        std::string error;
        if (!writeChunk(session->partPath, message.offset, message.payload, &error)) {
            failSession(session, ErrorCode::IoError, error);
            return;
        }
        session->transferred += message.length;
        ++session->expectedSequence;
        emitProgress(session);
    }

    void handleDone(const FileTransferMessage& message) {
        auto session = findSession(FileTransferCodec::transferIdToString(
            message.transferId));
        if (!session || session->sender || session->state != SessionState::Receiving) {
            return;
        }
        if (message.totalSize != session->totalSize ||
            !sameDigest(message.sha256, session->sha256)) {
            failSession(session, ErrorCode::InvalidFrame, "file metadata mismatch");
            return;
        }
        if (session->transferred != session->totalSize) {
            failSession(session, ErrorCode::SequenceMismatch,
                        "incomplete file received");
            return;
        }
        FileTransferDigest digest{};
        std::string error;
        if (!readFileDigest(session->partPath, &digest, &error)) {
            failSession(session, ErrorCode::IoError, error);
            return;
        }
        if (!sameDigest(digest, session->sha256)) {
            std::error_code ec;
            std::filesystem::remove(session->partPath, ec);
            failSession(session, ErrorCode::ChecksumMismatch,
                        "file checksum mismatch");
            return;
        }
        if (!commitPart(session->partPath, session->finalPath, options_.overwrite,
                        &error)) {
            failSession(session, ErrorCode::IoError, error);
            return;
        }
        FileTransferMessage ok;
        ok.type = MessageType::Ok;
        ok.flags = session->pull ? TransferFlagPull : TransferFlagPush;
        ok.transferId = session->id;
        ok.totalSize = session->totalSize;
        ok.sha256 = session->sha256;
        ok.path = session->logicalPath;
        const auto result = sendToPeer(session, ok);
        if (!result.ok()) {
            failSession(session, ErrorCode::PeerSendFailed, result.message, false);
            return;
        }
        completeSession(session);
    }

    void handleOk(const FileTransferMessage& message) {
        handleFsAck(message, false);
        auto session = findSession(FileTransferCodec::transferIdToString(
            message.transferId));
        if (!session || !session->sender) {
            return;
        }
        if (message.totalSize != session->totalSize ||
            !sameDigest(message.sha256, session->sha256)) {
            failSession(session, ErrorCode::InvalidFrame, "ack metadata mismatch");
            return;
        }
        completeSession(session);
    }

    void handlePeerFailure(const FileTransferMessage& message) {
        if (message.type == MessageType::Error) {
            handleListResponse(message, true);
            handleFsAck(message, true);
        }
        auto session = findSession(FileTransferCodec::transferIdToString(
            message.transferId));
        if (!session) {
            return;
        }
        const auto code = static_cast<ErrorCode>(message.code);
        removeSession(session->idText);
        if (code == ErrorCode::Cancelled) {
            bumpCancelled();
            emitEvent(EventType::Cancelled, session, code, message.error);
        } else {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                ++stats_.failed;
            }
            emitEvent(EventType::Failed, session, code, message.error);
        }
    }

    FileTransferOptions options_;
    FileTransferSendHandler send_;
    FileTransferEventHandler handler_;
    mutable std::mutex mutex_;
    std::unordered_map<std::string, std::shared_ptr<Session>> sessions_;
    std::mutex listMutex_;
    std::unordered_map<std::string, std::shared_ptr<PendingList>> pendingLists_;
    std::mutex fsMutex_;
    std::unordered_map<std::string, std::shared_ptr<PendingFs>> pendingFs_;
    FileTransferStats stats_;
};

FileTransferService::FileTransferService(const FileTransferOptions& options,
                                         FileTransferSendHandler sendHandler)
    : impl_(std::make_unique<Impl>(options, std::move(sendHandler))) {}

FileTransferService::~FileTransferService() = default;

sdk::Result FileTransferService::pushFile(const std::string& targetGuid,
                                          const std::filesystem::path& sourcePath,
                                          const std::string& remotePath,
                                          std::string* transferId) {
    return impl_->pushFile(targetGuid, sourcePath, remotePath, transferId);
}

sdk::Result FileTransferService::pullFile(
    const std::string& ownerGuid,
    const std::string& remotePath,
    const std::filesystem::path& destinationPath,
    std::string* transferId) {
    return impl_->pullFile(ownerGuid, remotePath, destinationPath, transferId);
}

sdk::Result FileTransferService::listDirectory(
    const std::string& targetGuid,
    const std::string& relativePath,
    bool incomingRoot,
    DirectoryListHandler handler,
    std::string* requestId,
    bool withHash) {
    return impl_->listDirectory(targetGuid, relativePath, incomingRoot,
                                std::move(handler), requestId, withHash);
}

sdk::Result FileTransferService::requestChecksum(
    const std::string& targetGuid,
    const std::string& remotePath,
    bool incomingRoot,
    ChecksumHandler handler,
    std::string* requestId) {
    return impl_->requestChecksum(targetGuid, remotePath, incomingRoot,
                                  std::move(handler), requestId);
}

sdk::Result FileTransferService::requestFileSystemAction(
    const std::string& targetGuid,
    const std::string& relativePath,
    bool incomingRoot,
    FileSystemAction action,
    FileSystemAckHandler handler,
    std::string* requestId) {
    return impl_->requestFileSystemAction(targetGuid, relativePath, incomingRoot,
                                          action, std::move(handler), requestId);
}

sdk::Result FileTransferService::syncFiles(
    const std::string& targetGuid,
    const std::vector<FileSyncItem>& items,
    FileSystemAckHandler handler,
    std::string* requestId) {
    return impl_->syncFiles(targetGuid, items, std::move(handler), requestId);
}

sdk::Result FileTransferService::cancel(const std::string& transferId,
                                        const std::string& reason) {
    return impl_->cancel(transferId, reason);
}

bool FileTransferService::handleFrame(const std::string& senderGuid,
                                      const Bytes& frame,
                                      std::string* error) {
    return impl_->handleFrame(senderGuid, frame, error);
}

void FileTransferService::setEventHandler(FileTransferEventHandler handler) {
    impl_->setEventHandler(std::move(handler));
}

FileTransferStats FileTransferService::stats() const {
    return impl_->stats();
}

std::size_t FileTransferService::activeTransferCount() const {
    return impl_->activeTransferCount();
}

} // namespace filetransfer
} // namespace sc
