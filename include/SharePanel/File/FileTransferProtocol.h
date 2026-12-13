#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "SharePanel/File/FileBlockCodec.h"

namespace sc {
namespace filetransfer {

inline constexpr char kFileTransferApplication[] = "filetransfer";
inline constexpr char kFileTransferMessageKind[] = "file.message";
inline constexpr std::size_t kMaxChunkBytes = 1024u * 1024u;
inline constexpr std::size_t kDefaultChunkBytes = 64u * 1024u;

using FileTransferId = std::array<std::uint8_t, 16>;
using FileTransferDigest = std::array<std::uint8_t, 32>;

enum class MessageType : std::uint8_t {
    Req = 1,
    Ready = 2,
    Data = 3,
    Done = 4,
    Ok = 5,
    Error = 6,
    Cancel = 7,
    ListReq = 8,
    ListEntry = 9,
    ListEnd = 10,
    SyncReq = 11,
    SyncPlan = 12,
    Progress = 13,
    Delete = 14,
    Rmdir = 15,
    Mkdir = 16
};

enum TransferFlag : std::uint8_t {
    TransferFlagPush = 0u,
    TransferFlagPull = 1u << 0,
    TransferFlagResume = 1u << 1,
    TransferFlagRecursive = 1u << 2,
    TransferFlagWithHash = 1u << 3,
    TransferFlagWithMtime = 1u << 4,
    TransferFlagDryRun = 1u << 5,
    TransferFlagOverwrite = 1u << 6,
    TransferFlagParallel = 1u << 7
};

enum class ErrorCode : std::uint8_t {
    None = 0,
    InvalidFrame = 1,
    TransferNotFound = 2,
    DuplicateTransfer = 3,
    PathRejected = 4,
    FileNotFound = 5,
    IoError = 6,
    ChecksumMismatch = 7,
    SequenceMismatch = 8,
    Cancelled = 9,
    PeerSendFailed = 10,
    Unsupported = 11,
    Internal = 12,
    Busy = 13,
    BusyFile = 14,
    NoSpace = 15,
    QuotaExceeded = 16,
    FrameCorrupt = 17,
    Timeout = 18,
    Unauthorized = 19,
    Forbidden = 20,
    TargetOffline = 21
};

const char* messageTypeName(MessageType type);
const char* errorCodeName(ErrorCode code);

struct FileTransferMessage {
    MessageType type = MessageType::Error;
    std::uint8_t flags = TransferFlagPush;
    std::uint8_t code = static_cast<std::uint8_t>(ErrorCode::None);
    std::uint8_t reserved = 0;
    FileOperation operation = FileOperation::Send;
    std::uint8_t protocolVersion = kFileProtocolVersion;
    FileTransferId transferId{};
    std::uint64_t totalSize = 0;
    std::uint64_t offset = 0;
    std::uint32_t length = 0;
    std::uint32_t crc32 = 0;
    std::uint32_t sequence = 0;
    std::uint32_t chunkSize = 0;
    std::uint32_t blockSize = 0;
    std::uint32_t parallel = 1;
    std::uint32_t count = 0;
    std::uint64_t mtimeMs = 0;
    bool skipped = false;
    bool verified = false;
    FileTransferDigest sha256{};
    std::string path;
    std::string error;
    Bytes bitmap;
    std::vector<FileListEntry> entries;
    std::vector<FileSyncItem> syncItems;
    Bytes payload;
};

class FileTransferCodec final {
public:
    static Bytes encode(const FileTransferMessage& message,
                        const std::string& senderGuid,
                        const std::string& targetGuid);
    static bool decode(const Bytes& wire,
                       FileTransferMessage* out,
                       std::string* error = nullptr);
    static bool isFileTransferMessage(const Bytes& wire);

    static std::string transferIdToString(const FileTransferId& id);
    static bool transferIdFromString(const std::string& text,
                                     FileTransferId* out);
};

} // namespace filetransfer
} // namespace sc
