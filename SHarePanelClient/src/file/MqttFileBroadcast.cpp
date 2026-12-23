#include "SharePanel/File/MqttFileBroadcast.h"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

#include <QByteArray>
#include <QUuid>

#include "SharePanel/Group/GroupProtocol.h"

#include "../identity/Sha256.h"

namespace sc {
namespace filetransfer {

using sp_index_type = decltype(QByteArray().size());

namespace {

using namespace filetransfer;

constexpr std::size_t kIoBufferBytes = 128u * 1024u;

std::string trimTopicPrefix(const std::string& input) {
    std::string text = input;
    while (!text.empty() && text.back() == '/') {
        text.pop_back();
    }
    return text;
}

std::vector<std::string> splitTopic(const std::string& input) {
    std::vector<std::string> parts;
    std::string current;
    for (char c : input) {
        if (c == '/') {
            parts.push_back(current);
            current.clear();
        } else {
            current.push_back(c);
        }
    }
    parts.push_back(current);
    return parts;
}

bool parseUnsigned(const std::string& text, std::uint32_t* out) {
    if (text.empty() || out == nullptr) {
        return false;
    }
    std::uint64_t value = 0;
    for (unsigned char c : text) {
        if (!std::isdigit(c)) {
            return false;
        }
        value = value * 10ull + static_cast<std::uint64_t>(c - '0');
        if (value > 0xFFFFFFFFull) {
            return false;
        }
    }
    *out = static_cast<std::uint32_t>(value);
    return true;
}

bool isHexId(const std::string& text) {
    if (text.size() != 32) {
        return false;
    }
    return std::all_of(text.begin(), text.end(), [](unsigned char c) {
        return std::isxdigit(c) != 0;
    });
}

bool isUnicastPeer(const std::string& guid) {
    if (guid.empty() ||
        guid.find_first_of(" \t\r\n,;|*#+") != std::string::npos) {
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
        const std::string name = part.string();
        if (name.empty() || name == "." || name == "..") {
            return {};
        }
    }
    return path.generic_string();
}

FileTransferId makeDistributionId() {
    FileTransferId id{};
    const QByteArray raw = QUuid::createUuid().toRfc4122();
    for (std::size_t i = 0; i < id.size(); ++i) {
        id[i] = static_cast<std::uint8_t>(raw[static_cast<sp_index_type>(i)]);
    }
    return id;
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
    if (digest == nullptr) {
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
    if (std::filesystem::exists(final, ec)) {
        if (!overwrite) {
            if (error) {
                *error = "destination already exists: " + final.string();
            }
            return false;
        }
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

struct BroadcastSession {
    FileTransferId id{};
    std::string idText;
    std::string senderGuid;
    bool sender = false;
    std::string groupTopic;
    std::string logicalPath;
    std::uint64_t totalSize = 0;
    std::uint64_t offset = 0;
    std::uint32_t chunkSize = 0;
    std::uint32_t expectedSequence = 0;
    FileTransferDigest digest{};
    std::filesystem::path finalPath;
    std::filesystem::path partPath;
};

} // namespace

std::string MqttFileBroadcast::groupTopicPrefix(
    const std::string& topicPrefix, std::uint32_t groupId) {
    const std::string prefix = trimTopicPrefix(topicPrefix);
    return (prefix.empty() ? std::string{} : prefix + "/") + "groups/" +
           std::to_string(groupId) + "/files";
}

std::string MqttFileBroadcast::subscriptionTopic(
    const std::string& topicPrefix, std::uint32_t groupId) {
    return groupTopicPrefix(topicPrefix, groupId) + "/#";
}

std::string MqttFileBroadcast::controlTopic(
    const std::string& topicPrefix,
    std::uint32_t groupId,
    const std::string& distributionId) {
    return groupTopicPrefix(topicPrefix, groupId) + "/" + distributionId +
           "/" + kMqttFileBroadcastControl;
}

std::string MqttFileBroadcast::dataTopic(
    const std::string& topicPrefix,
    std::uint32_t groupId,
    const std::string& distributionId) {
    return groupTopicPrefix(topicPrefix, groupId) + "/" + distributionId +
           "/" + kMqttFileBroadcastData;
}

bool MqttFileBroadcast::parseTopic(const std::string& topic,
                                   const std::string& topicPrefix,
                                   std::uint32_t* groupId,
                                   std::string* distributionId,
                                   std::string* channel) {
    const std::string prefix = trimTopicPrefix(topicPrefix);
    const std::string base = (prefix.empty() ? std::string{} : prefix + "/") +
                             "groups/";
    if (topic.rfind(base, 0) != 0) {
        return false;
    }
    const auto parts = splitTopic(topic.substr(base.size()));
    if (parts.size() != 4 || parts[1] != "files" ||
        !isHexId(parts[2]) ||
        (parts[3] != kMqttFileBroadcastControl &&
         parts[3] != kMqttFileBroadcastData) ||
        !parseUnsigned(parts[0], groupId)) {
        return false;
    }
    if (distributionId) {
        *distributionId = parts[2];
    }
    if (channel) {
        *channel = parts[3];
    }
    return true;
}

class MqttFileBroadcast::Impl {
public:
    Impl(MqttFileBroadcastOptions options, MqttFilePublishHandler publish)
        : options_(std::move(options)), publish_(std::move(publish)) {}

    sdk::Result broadcastFile(const std::filesystem::path& sourcePath,
                              const std::string& remotePath,
                              std::string* distributionId) {
        if (!publish_) {
            return {sdk::Status::NotStarted,
                    "mqtt publish handler is not configured"};
        }
        if (!isUnicastPeer(options_.selfGuid)) {
            return {sdk::Status::InvalidArgument,
                    "a single concrete self guid is required"};
        }
        const std::uint32_t groupId = currentGroupId();
        if (groupId == 0) {
            return {sdk::Status::InvalidArgument,
                    "bridge group id must not be zero"};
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
        const auto totalSize =
            static_cast<std::uint64_t>(std::filesystem::file_size(sourcePath, ec));
        if (ec) {
            return {sdk::Status::InternalError,
                    "read file size failed: " + ec.message()};
        }

        auto session = std::make_shared<BroadcastSession>();
        session->id = makeDistributionId();
        session->idText = FileTransferCodec::transferIdToString(session->id);
        session->sender = true;
        session->senderGuid = options_.selfGuid;
        session->groupTopic =
            groupTopicPrefix(options_.topicPrefix, groupId);
        session->logicalPath = logical;
        session->totalSize = totalSize;
        session->digest = digest;
        session->chunkSize = normalizedChunkSize();
        if (!insertSession(session)) {
            return {sdk::Status::Busy, "duplicate distribution id"};
        }
        bumpBroadcasts();
        emitStarted(session);
        if (distributionId) {
            *distributionId = session->idText;
        }

        FileTransferMessage request;
        request.type = MessageType::Req;
        request.flags = TransferFlagPush | TransferFlagWithHash;
        request.transferId = session->id;
        request.totalSize = totalSize;
        request.chunkSize = session->chunkSize;
        request.sha256 = digest;
        request.path = logical;
        auto result = publishFrame(session, request, false);
        if (!result.ok()) {
            return failSender(session, ErrorCode::PeerSendFailed,
                              result.message, false);
        }

        std::ifstream input(sourcePath, std::ios::binary);
        if (!input) {
            return failSender(session, ErrorCode::IoError,
                              "open source file failed", false);
        }
        std::vector<std::uint8_t> buffer(session->chunkSize);
        std::uint32_t sequence = 0;
        std::uint64_t offset = 0;
        while (offset < totalSize) {
            const auto want = static_cast<std::streamsize>(
                std::min<std::uint64_t>(buffer.size(), totalSize - offset));
            input.read(reinterpret_cast<char*>(buffer.data()), want);
            const auto got = static_cast<std::size_t>(input.gcount());
            if (got == 0 || !input) {
                return failSender(session, ErrorCode::IoError,
                                  "read source file failed", false);
            }
            Bytes chunk(buffer.begin(), buffer.begin() + got);
            FileTransferMessage data;
            data.type = MessageType::Data;
            data.flags = TransferFlagPush;
            data.transferId = session->id;
            data.totalSize = totalSize;
            data.offset = offset;
            data.length = static_cast<std::uint32_t>(chunk.size());
            data.sequence = sequence;
            data.chunkSize = session->chunkSize;
            data.sha256 = digest;
            data.path = logical;
            data.payload = std::move(chunk);
            result = publishFrame(session, data, true);
            if (!result.ok()) {
                return failSender(session, ErrorCode::PeerSendFailed,
                                  result.message, false);
            }
            offset += got;
            ++sequence;
            FileTransferEvent event;
            event.type = EventType::Progress;
            event.transferId = session->idText;
            event.peerGuid.clear();
            event.sender = true;
            event.path = logical;
            event.totalSize = totalSize;
            event.transferredBytes = offset;
            emitEvent(event);
        }

        FileTransferMessage done;
        done.type = MessageType::Done;
        done.flags = TransferFlagPush | TransferFlagWithHash;
        done.transferId = session->id;
        done.totalSize = totalSize;
        done.offset = totalSize;
        done.chunkSize = session->chunkSize;
        done.count = sequence;
        done.sha256 = digest;
        done.path = logical;
        done.verified = true;
        result = publishFrame(session, done, false);
        if (!result.ok()) {
            return failSender(session, ErrorCode::PeerSendFailed,
                              result.message, false);
        }

        removeSession(session->idText);
        bumpCompleted();
        FileTransferEvent event;
        event.type = EventType::Completed;
        event.transferId = session->idText;
        event.sender = true;
        event.path = logical;
        event.totalSize = totalSize;
        event.transferredBytes = totalSize;
        emitEvent(event);
        return {};
    }

    sdk::Result cancel(const std::string& distributionId,
                       const std::string& reason) {
        auto session = findSession(distributionId);
        if (!session) {
            return {sdk::Status::InvalidArgument,
                    "unknown distribution id"};
        }
        FileTransferMessage message;
        message.type = MessageType::Cancel;
        message.flags = TransferFlagPush;
        message.code = static_cast<std::uint8_t>(ErrorCode::Cancelled);
        message.transferId = session->id;
        message.path = session->logicalPath;
        message.error = reason;
        const auto result = publishFrame(session, message, false);
        removeSession(distributionId);
        bumpCancelled();
        FileTransferEvent event;
        event.type = EventType::Cancelled;
        event.transferId = distributionId;
        event.peerGuid = session->senderGuid;
        event.sender = session->sender;
        event.path = session->logicalPath;
        event.totalSize = session->totalSize;
        event.transferredBytes = session->offset;
        event.error = ErrorCode::Cancelled;
        event.message = reason;
        emitEvent(event);
        return result;
    }

    bool handleFrame(const std::string& topic,
                     const Bytes& frame,
                     std::string* error) {
        std::uint32_t topicGroupId = 0;
        std::string distributionId;
        std::string channel;
        if (!MqttFileBroadcast::parseTopic(topic, options_.topicPrefix,
                                           &topicGroupId, &distributionId,
                                           &channel)) {
            return false;
        }
        if (!authorizeGroup(topicGroupId, error)) {
            return true;
        }
        if (!FileTransferCodec::isFileTransferMessage(frame)) {
            setError(error, "mqtt file broadcast frame is invalid");
            return true;
        }

        GroupDataRouting routing;
        Bytes body;
        FileTransferMessage message;
        if (!decodeGroupDataMessage(frame, &routing, &body) ||
            !FileTransferCodec::decode(frame, &message, error)) {
            setError(error, "mqtt file broadcast frame is invalid");
            return true;
        }
        if (!isUnicastPeer(routing.guid) || routing.guid == options_.selfGuid ||
            !routing.targetGuid.empty()) {
            setError(error, "mqtt file broadcast sender is invalid");
            return true;
        }
        if (!authorizeSender(topicGroupId, routing.guid, error)) {
            return true;
        }
        if (message.transferId !=
            transferIdFromText(distributionId)) {
            setError(error, "mqtt topic distribution id mismatch");
            return true;
        }

        switch (message.type) {
        case MessageType::Req:
            if (channel != kMqttFileBroadcastControl) {
                setError(error, "file broadcast request requires control topic");
                return true;
            }
            handleRequest(routing.guid, topic, message);
            return true;
        case MessageType::Data:
            if (channel != kMqttFileBroadcastData) {
                setError(error, "file broadcast data requires data topic");
                return true;
            }
            handleData(routing.guid, message);
            return true;
        case MessageType::Done:
            if (channel != kMqttFileBroadcastControl) {
                setError(error, "file broadcast done requires control topic");
                return true;
            }
            handleDone(routing.guid, message);
            return true;
        case MessageType::Error:
        case MessageType::Cancel:
            if (channel != kMqttFileBroadcastControl) {
                setError(error, "file broadcast cancel requires control topic");
                return true;
            }
            handlePeerFailure(message);
            return true;
        default:
            setError(error, "unsupported mqtt file broadcast message");
            return true;
        }
    }

    void setGroupId(std::uint32_t groupId) {
        std::lock_guard<std::mutex> lock(mutex_);
        options_.groupId = groupId;
    }

    void setEventHandler(FileTransferEventHandler handler) {
        std::lock_guard<std::mutex> lock(mutex_);
        handler_ = std::move(handler);
    }

    MqttFileBroadcastStats stats() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return stats_;
    }

    std::size_t activeDistributionCount() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return sessions_.size();
    }

private:
    mutable std::mutex mutex_;
    MqttFileBroadcastOptions options_;
    MqttFilePublishHandler publish_;
    FileTransferEventHandler handler_;
    MqttFileBroadcastStats stats_;
    std::unordered_map<std::string, std::shared_ptr<BroadcastSession>> sessions_;

    std::uint32_t normalizedChunkSize() const {
        if (options_.chunkSize == 0 || options_.chunkSize > kMaxChunkBytes) {
            return static_cast<std::uint32_t>(kDefaultChunkBytes);
        }
        return options_.chunkSize;
    }

    std::uint32_t currentGroupId() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return options_.groupId;
    }

    bool authorizeGroup(std::uint32_t topicGroupId, std::string* error) const {
        std::uint32_t configured = 0;
        MqttFileBroadcastGroupState groupState;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            configured = options_.groupId;
            groupState = options_.groupState;
        }
        if (configured != 0 && configured != topicGroupId) {
            setError(error, "mqtt file broadcast group mismatch");
            return false;
        }
        if (groupState) {
            const auto state = groupState();
            if (!state.authenticated || state.groupId != topicGroupId) {
                setError(error, "client is not authenticated for this group");
                return false;
            }
        }
        if (configured == 0 && !groupState && !options_.membershipChecker) {
            setError(error, "bridge group is not configured for broadcast receive");
            return false;
        }
        return true;
    }

    bool authorizeSender(std::uint32_t groupId,
                         const std::string& senderGuid,
                         std::string* error) const {
        if (senderGuid == options_.selfGuid) {
            setError(error, "ignore self published broadcast");
            return false;
        }
        if (options_.membershipChecker &&
            !options_.membershipChecker(groupId, senderGuid, error)) {
            if (error && error->empty()) {
                *error = "broadcast sender is not a group member";
            }
            return false;
        }
        return true;
    }

    static void setError(std::string* error, const char* message) {
        if (error) {
            *error = message;
        }
    }

    static FileTransferId transferIdFromText(const std::string& text) {
        FileTransferId id{};
        FileTransferCodec::transferIdFromString(text, &id);
        return id;
    }

    void bumpBroadcasts() {
        std::lock_guard<std::mutex> lock(mutex_);
        ++stats_.broadcasts;
    }

    void bumpCompleted() {
        std::lock_guard<std::mutex> lock(mutex_);
        ++stats_.completed;
    }

    void bumpCancelled() {
        std::lock_guard<std::mutex> lock(mutex_);
        ++stats_.cancelled;
    }

    void bumpFailed() {
        std::lock_guard<std::mutex> lock(mutex_);
        ++stats_.failed;
    }

    bool insertSession(const std::shared_ptr<BroadcastSession>& session) {
        std::lock_guard<std::mutex> lock(mutex_);
        return sessions_.emplace(session->idText, session).second;
    }

    void removeSession(const std::string& id) {
        std::lock_guard<std::mutex> lock(mutex_);
        sessions_.erase(id);
    }

    std::shared_ptr<BroadcastSession> findSession(const std::string& id) {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = sessions_.find(id);
        return it == sessions_.end() ? nullptr : it->second;
    }

    sdk::Result publishFrame(const std::shared_ptr<BroadcastSession>& session,
                             const FileTransferMessage& message,
                             bool dataChannel) {
        const Bytes wire = FileTransferCodec::encode(
            message, options_.selfGuid, std::string{});
        if (wire.empty()) {
            return {sdk::Status::InternalError,
                    "encode mqtt file broadcast frame failed"};
        }
        const std::string topic =
            dataChannel
                ? MqttFileBroadcast::dataTopic(options_.topicPrefix,
                                               currentGroupId(),
                                               session->idText)
                : MqttFileBroadcast::controlTopic(options_.topicPrefix,
                                                  currentGroupId(),
                                                  session->idText);
        const auto result = publish_(topic, wire);
        if (result.ok()) {
            std::lock_guard<std::mutex> lock(mutex_);
            ++stats_.sentFrames;
            stats_.bytesSent += wire.size();
        }
        return result;
    }

    sdk::Result failSender(const std::shared_ptr<BroadcastSession>& session,
                           ErrorCode code,
                           const std::string& message,
                           bool notifyGroup) {
        if (notifyGroup) {
            FileTransferMessage error;
            error.type = MessageType::Error;
            error.flags = TransferFlagPush;
            error.code = static_cast<std::uint8_t>(code);
            error.transferId = session->id;
            error.path = session->logicalPath;
            error.error = message;
            publishFrame(session, error, false);
        }
        removeSession(session->idText);
        bumpFailed();
        FileTransferEvent event;
        event.type = EventType::Failed;
        event.transferId = session->idText;
        event.sender = true;
        event.path = session->logicalPath;
        event.totalSize = session->totalSize;
        event.transferredBytes = session->offset;
        event.error = code;
        event.message = message;
        emitEvent(event);
        return {sdk::Status::InternalError, message};
    }

    void handleRequest(const std::string& senderGuid,
                       const std::string& topic,
                       const FileTransferMessage& message) {
        std::uint32_t groupId = 0;
        std::string distributionId;
        std::string channel;
        MqttFileBroadcast::parseTopic(topic, options_.topicPrefix, &groupId,
                                      &distributionId, &channel);
        const std::string logical = normalizeLogicalPath(message.path);
        if (logical.empty() || message.totalSize == 0 ||
            message.chunkSize == 0 || message.chunkSize > kMaxChunkBytes) {
            publishRequestError(groupId, distributionId, message.transferId,
                                ErrorCode::InvalidFrame, "invalid broadcast request");
            return;
        }
        auto session = std::make_shared<BroadcastSession>();
        session->id = message.transferId;
        session->idText = FileTransferCodec::transferIdToString(message.transferId);
        session->senderGuid = senderGuid;
        session->groupTopic = MqttFileBroadcast::groupTopicPrefix(
            options_.topicPrefix, groupId);
        session->logicalPath = logical;
        session->totalSize = message.totalSize;
        session->chunkSize = message.chunkSize;
        session->digest = message.sha256;
        session->partPath = options_.incomingDirectory / senderGuid /
                            session->idText / logical;
        session->partPath += ".part";
        std::string partName = session->partPath.filename().string();
        if (partName.size() >= 5 &&
            partName.compare(partName.size() - 5, 5, ".part") == 0) {
            partName.resize(partName.size() - 5);
        }
        session->finalPath = session->partPath.parent_path() / partName;
        if (!insertSession(session)) {
            publishRequestError(groupId, distributionId, message.transferId,
                                ErrorCode::DuplicateTransfer,
                                "duplicate broadcast distribution");
            return;
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ++stats_.receivedFrames;
            stats_.bytesReceived += sizeof(FileTransferMessage);
        }
        emitStarted(session);
    }

    void publishRequestError(std::uint32_t groupId,
                             const std::string& distributionId,
                             const FileTransferId& transferId,
                             ErrorCode code,
                             const std::string& detail) {
        if (!publish_) {
            return;
        }
        FileTransferMessage error;
        error.type = MessageType::Error;
        error.flags = TransferFlagPush;
        error.code = static_cast<std::uint8_t>(code);
        error.transferId = transferId;
        error.error = detail;
        const Bytes wire = FileTransferCodec::encode(
            error, options_.selfGuid, std::string{});
        if (wire.empty()) {
            return;
        }
        publish_(MqttFileBroadcast::controlTopic(options_.topicPrefix, groupId,
                                                 distributionId),
                 wire);
    }

    void handleData(const std::string& senderGuid,
                    const FileTransferMessage& message) {
        auto session = findSession(
            FileTransferCodec::transferIdToString(message.transferId));
        if (!session || session->senderGuid != senderGuid ||
            session->totalSize != message.totalSize) {
            return;
        }
        if (message.sequence != session->expectedSequence ||
            message.offset != session->offset ||
            message.payload.size() > session->chunkSize ||
            session->offset + message.payload.size() > session->totalSize) {
            failReceiver(session, ErrorCode::SequenceMismatch,
                         "out of order broadcast chunk");
            return;
        }
        std::string error;
        if (!writeChunk(session->partPath, message.offset, message.payload,
                        &error)) {
            failReceiver(session, ErrorCode::IoError, error);
            return;
        }
        session->offset += message.payload.size();
        ++session->expectedSequence;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ++stats_.receivedFrames;
            stats_.bytesReceived += message.payload.size();
        }
        FileTransferEvent event;
        event.type = EventType::Progress;
        event.transferId = session->idText;
        event.peerGuid = senderGuid;
        event.path = session->logicalPath;
        event.totalSize = session->totalSize;
        event.transferredBytes = session->offset;
        emitEvent(event);
    }

    void handleDone(const std::string& senderGuid,
                    const FileTransferMessage& message) {
        auto session = findSession(
            FileTransferCodec::transferIdToString(message.transferId));
        if (!session || session->senderGuid != senderGuid) {
            return;
        }
        if (session->offset != session->totalSize) {
            failReceiver(session, ErrorCode::SequenceMismatch,
                         "broadcast file is incomplete");
            return;
        }
        FileTransferDigest digest{};
        std::string error;
        if (!readFileDigest(session->partPath, &digest, &error)) {
            failReceiver(session, ErrorCode::IoError, error);
            return;
        }
        if (digest != session->digest) {
            failReceiver(session, ErrorCode::ChecksumMismatch,
                         "broadcast file digest mismatch");
            return;
        }
        if (!commitPart(session->partPath, session->finalPath,
                        options_.overwrite, &error)) {
            failReceiver(session, ErrorCode::IoError, error);
            return;
        }
        removeSession(session->idText);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            ++stats_.receivedFrames;
            ++stats_.completed;
        }
        FileTransferEvent event;
        event.type = EventType::Completed;
        event.transferId = session->idText;
        event.peerGuid = senderGuid;
        event.path = session->finalPath.string();
        event.totalSize = session->totalSize;
        event.transferredBytes = session->totalSize;
        event.message = "verified";
        emitEvent(event);
    }

    void handlePeerFailure(const FileTransferMessage& message) {
        const auto id = FileTransferCodec::transferIdToString(message.transferId);
        auto session = findSession(id);
        if (!session) {
            return;
        }
        removeSession(id);
        if (message.type == MessageType::Cancel) {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                ++stats_.cancelled;
            }
            FileTransferEvent event;
            event.type = EventType::Cancelled;
            event.transferId = id;
            event.peerGuid = session->senderGuid;
            event.path = session->logicalPath;
            event.error = ErrorCode::Cancelled;
            event.message = message.error;
            emitEvent(event);
            return;
        }
        bumpFailed();
        FileTransferEvent event;
        event.type = EventType::Failed;
        event.transferId = id;
        event.peerGuid = session->senderGuid;
        event.path = session->logicalPath;
        event.error = static_cast<ErrorCode>(message.code);
        event.message = message.error;
        emitEvent(event);
    }

    void failReceiver(const std::shared_ptr<BroadcastSession>& session,
                      ErrorCode code,
                      const std::string& message) {
        removeSession(session->idText);
        bumpFailed();
        FileTransferEvent event;
        event.type = EventType::Failed;
        event.transferId = session->idText;
        event.peerGuid = session->senderGuid;
        event.path = session->logicalPath;
        event.totalSize = session->totalSize;
        event.transferredBytes = session->offset;
        event.error = code;
        event.message = message;
        emitEvent(event);
    }

    void emitStarted(const std::shared_ptr<BroadcastSession>& session) {
        FileTransferEvent event;
        event.type = EventType::Started;
        event.transferId = session->idText;
        event.peerGuid = session->senderGuid;
        event.sender = session->sender;
        event.path = session->sender ? session->logicalPath
                                     : session->partPath.string();
        event.totalSize = session->totalSize;
        emitEvent(event);
    }

    void emitEvent(const FileTransferEvent& event) {
        FileTransferEventHandler handler;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            handler = handler_;
        }
        if (handler) {
            handler(event);
        }
    }
};

MqttFileBroadcast::MqttFileBroadcast(MqttFileBroadcastOptions options,
                                     MqttFilePublishHandler publishHandler)
    : impl_(std::make_unique<Impl>(std::move(options),
                                   std::move(publishHandler))) {}

MqttFileBroadcast::~MqttFileBroadcast() = default;

sdk::Result MqttFileBroadcast::broadcastFile(
    const std::filesystem::path& sourcePath,
    const std::string& remotePath,
    std::string* distributionId) {
    return impl_->broadcastFile(sourcePath, remotePath, distributionId);
}

sdk::Result MqttFileBroadcast::cancel(const std::string& distributionId,
                                      const std::string& reason) {
    return impl_->cancel(distributionId, reason);
}

bool MqttFileBroadcast::handleFrame(const std::string& topic,
                                    const Bytes& frame,
                                    std::string* error) {
    return impl_->handleFrame(topic, frame, error);
}

void MqttFileBroadcast::setGroupId(std::uint32_t groupId) {
    impl_->setGroupId(groupId);
}

void MqttFileBroadcast::setEventHandler(FileTransferEventHandler handler) {
    impl_->setEventHandler(std::move(handler));
}

MqttFileBroadcastStats MqttFileBroadcast::stats() const {
    return impl_->stats();
}

std::size_t MqttFileBroadcast::activeDistributionCount() const {
    return impl_->activeDistributionCount();
}

} // namespace filetransfer
} // namespace sc
