#include "SharePanel/File/FileTransferProtocol.h"

#include <algorithm>
#include <cstring>
#include <utility>

#include <QJsonObject>
#include <QString>

#include "SharePanel/Group/GroupProtocol.h"
#include "../core/Crc32C.h"

namespace sc {
namespace filetransfer {
namespace {

std::string bytesToHex(const std::uint8_t* data, std::size_t size) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(size * 2);
    for (std::size_t i = 0; i < size; ++i) {
        out.push_back(kHex[(data[i] >> 4) & 0x0Fu]);
        out.push_back(kHex[data[i] & 0x0Fu]);
    }
    return out;
}

bool hexToBytes(const std::string& text,
                std::uint8_t* data,
                std::size_t size) {
    if (text.size() != size * 2) {
        return false;
    }
    auto nibble = [](char c, std::uint8_t* value) {
        if (c >= '0' && c <= '9') {
            *value = static_cast<std::uint8_t>(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            *value = static_cast<std::uint8_t>(c - 'a' + 10);
        } else if (c >= 'A' && c <= 'F') {
            *value = static_cast<std::uint8_t>(c - 'A' + 10);
        } else {
            return false;
        }
        return true;
    };
    for (std::size_t i = 0; i < size; ++i) {
        std::uint8_t high = 0;
        std::uint8_t low = 0;
        if (!nibble(text[i * 2], &high) ||
            !nibble(text[i * 2 + 1], &low)) {
            return false;
        }
        data[i] = static_cast<std::uint8_t>((high << 4) | low);
    }
    return true;
}

bool setError(std::string* error, const char* message) {
    if (error) {
        *error = message;
    }
    return false;
}

} // namespace

const char* messageTypeName(MessageType type) {
    switch (type) {
    case MessageType::Req:
        return "req";
    case MessageType::Ready:
        return "ready";
    case MessageType::Data:
        return "data";
    case MessageType::Done:
        return "done";
    case MessageType::Ok:
        return "ok";
    case MessageType::Error:
        return "error";
    case MessageType::Cancel:
        return "cancel";
    case MessageType::ListReq:
        return "list_req";
    case MessageType::ListEntry:
        return "entry";
    case MessageType::ListEnd:
        return "list_end";
    case MessageType::SyncReq:
        return "sync_req";
    case MessageType::SyncPlan:
        return "sync_plan";
    case MessageType::Progress:
        return "progress";
    case MessageType::Delete:
        return "delete";
    case MessageType::Rmdir:
        return "rmdir";
    case MessageType::Mkdir:
        return "mkdir";
    }
    return "unknown";
}

const char* errorCodeName(ErrorCode code) {
    switch (code) {
    case ErrorCode::None:
        return "None";
    case ErrorCode::InvalidFrame:
        return "InvalidFrame";
    case ErrorCode::TransferNotFound:
        return "TransferNotFound";
    case ErrorCode::DuplicateTransfer:
        return "DuplicateTransfer";
    case ErrorCode::PathRejected:
        return "PathRejected";
    case ErrorCode::FileNotFound:
        return "FileNotFound";
    case ErrorCode::IoError:
        return "IoError";
    case ErrorCode::ChecksumMismatch:
        return "ChecksumMismatch";
    case ErrorCode::SequenceMismatch:
        return "SequenceMismatch";
    case ErrorCode::Cancelled:
        return "Cancelled";
    case ErrorCode::PeerSendFailed:
        return "PeerSendFailed";
    case ErrorCode::Unsupported:
        return "Unsupported";
    case ErrorCode::Internal:
        return "Internal";
    case ErrorCode::Busy:
        return "Busy";
    case ErrorCode::BusyFile:
        return "BusyFile";
    case ErrorCode::NoSpace:
        return "NoSpace";
    case ErrorCode::QuotaExceeded:
        return "QuotaExceeded";
    case ErrorCode::FrameCorrupt:
        return "FrameCorrupt";
    case ErrorCode::Timeout:
        return "Timeout";
    case ErrorCode::Unauthorized:
        return "Unauthorized";
    case ErrorCode::Forbidden:
        return "Forbidden";
    case ErrorCode::TargetOffline:
        return "TargetOffline";
    }
    return "Unknown";
}

Bytes FileTransferCodec::encode(const FileTransferMessage& message,
                                const std::string& senderGuid,
                                const std::string& targetGuid) {
    FileBlockEnvelope envelope;
    FileBlockHeader& header = envelope.header;
    header.fileId = message.transferId;
    header.messageType = static_cast<std::uint8_t>(message.type);
    header.transferFlags = message.flags;
    header.errorCode = message.code;
    header.checksumMethod = BlockChecksumMethod::Crc32C;
    header.operation = message.operation;
    header.protocolVersion = message.protocolVersion;
    header.totalSize = message.totalSize;
    header.offset = message.offset;
    header.chunkSize = message.chunkSize;
    header.totalBlocks =
        FileBlockCodec::blockCountFor(message.totalSize, message.chunkSize);
    header.sequence = message.sequence;
    header.mtimeMs = message.mtimeMs;
    header.blockSize = message.blockSize;
    header.parallel = message.parallel;
    header.resultCount = message.count;
    header.skipped = message.skipped;
    header.verified = message.verified;
    header.fileDigest = message.sha256;
    header.path = message.path;
    header.error = message.error;
    header.bitmap = message.bitmap;
    header.entries = message.entries;
    header.syncItems = message.syncItems;

    if (!message.payload.empty()) {
        FileBlockDescriptor descriptor;
        descriptor.index = message.sequence;
        descriptor.offset = message.offset;
        descriptor.length = message.payload.size();
        descriptor.checksum = FileBlockCodec::checksum(
            message.payload, BlockChecksumMethod::Crc32C);
        envelope.descriptors.push_back(descriptor);
        envelope.payload = message.payload;
    }

    std::string codecError;
    const Bytes body = FileBlockCodec::encode(envelope, &codecError);
    if (body.empty()) {
        return {};
    }

    QJsonObject application;
    application.insert(QStringLiteral("app"),
                       QString::fromLatin1(kFileTransferApplication));
    application.insert(QStringLiteral("kind"),
                       QString::fromLatin1(kFileTransferMessageKind));

    GroupDataRouting routing;
    routing.kind = kGroupDataSendRequest;
    routing.guid = senderGuid;
    routing.targetGuid = targetGuid;
    routing.application = application;

    Bytes wire;
    if (!buildGroupDataMessage(routing, body, &wire)) {
        return {};
    }
    return wire;
}

bool FileTransferCodec::decode(const Bytes& wire,
                               FileTransferMessage* out,
                               std::string* error) {
    if (!out) {
        return setError(error, "null output");
    }

    GroupDataRouting routing;
    Bytes body;
    if (!decodeGroupDataMessage(wire, &routing, &body)) {
        return setError(error, "not a group data message");
    }
    const QJsonObject application = routing.application;
    if (application.value(QStringLiteral("app")).toString().toStdString() !=
            kFileTransferApplication ||
        application.value(QStringLiteral("kind")).toString() !=
            QLatin1String(kFileTransferMessageKind)) {
        return false;
    }

    FileBlockEnvelope envelope;
    if (!FileBlockCodec::decode(body, &envelope, error)) {
        return false;
    }
    const FileBlockHeader& header = envelope.header;
    if (header.messageType <
            static_cast<std::uint8_t>(MessageType::Req) ||
        header.messageType >
            static_cast<std::uint8_t>(MessageType::Mkdir)) {
        return setError(error, "invalid file transfer type");
    }

    FileTransferMessage decoded;
    decoded.type = static_cast<MessageType>(header.messageType);
    decoded.flags = header.transferFlags;
    decoded.code = header.errorCode;
    decoded.operation = header.operation;
    decoded.protocolVersion = header.protocolVersion;
    decoded.transferId = header.fileId;
    decoded.totalSize = header.totalSize;
    decoded.offset = header.offset;
    decoded.length = static_cast<std::uint32_t>(envelope.payload.size());
    decoded.crc32 = envelope.payload.empty()
                        ? 0u
                        : detail::crc32c(envelope.payload);
    decoded.sequence = header.sequence;
    decoded.chunkSize = header.chunkSize;
    decoded.blockSize = header.blockSize;
    decoded.parallel = header.parallel;
    decoded.count = header.resultCount;
    decoded.mtimeMs = header.mtimeMs;
    decoded.skipped = header.skipped;
    decoded.verified = header.verified;
    decoded.sha256 = header.fileDigest;
    decoded.path = header.path;
    decoded.error = header.error;
    decoded.bitmap = header.bitmap;
    decoded.entries = header.entries;
    decoded.syncItems = header.syncItems;
    decoded.payload = envelope.payload;

    *out = std::move(decoded);
    return true;
}

bool FileTransferCodec::isFileTransferMessage(const Bytes& wire) {
    FileTransferMessage decoded;
    return decode(wire, &decoded, nullptr);
}

std::string FileTransferCodec::transferIdToString(const FileTransferId& id) {
    return bytesToHex(id.data(), id.size());
}

bool FileTransferCodec::transferIdFromString(const std::string& text,
                                             FileTransferId* out) {
    if (!out) {
        return false;
    }
    return hexToBytes(text, out->data(), out->size());
}

} // namespace filetransfer
} // namespace sc
