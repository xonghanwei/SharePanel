#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "SharePanel/Core/Types.h"

namespace sc {
namespace filetransfer {

inline constexpr char kFileBlockMagic[4] = {'S', 'P', 'F', 'B'};
inline constexpr std::uint8_t kFileBlockVersion = 2;
inline constexpr std::uint8_t kFileProtocolVersion = 3;
inline constexpr std::size_t kFileBlockHeaderSize = 128;
inline constexpr std::size_t kFileBlockDescriptorSize = 56;
inline constexpr std::size_t kFileBlockChecksumSize = 32;

using FileBlockId = std::array<std::uint8_t, 16>;
using FileBlockDigest = std::array<std::uint8_t, 32>;
using FileBlockChecksum = std::array<std::uint8_t, 32>;

enum class BlockChecksumMethod : std::uint8_t {
    None = 0,
    Crc32C = 1,
    Sha256 = 2
};

enum class FileOperation : std::uint8_t {
    Send = 1,
    Pull = 2,
    List = 3,
    Delete = 4,
    Rmdir = 5,
    SyncPush = 6,
    SyncPull = 7,
    Sync = 8,
    Mkdir = 9
};

enum class SyncAction : std::uint8_t {
    Copy = 1,
    Delete = 2,
    Rmdir = 3,
    Skip = 4
};

struct FileListEntry {
    std::string path;
    std::uint64_t size = 0;
    std::uint64_t mtimeMs = 0;
    FileBlockDigest sha256{};
    bool hasSha256 = false;
    bool directory = false;
    bool symlink = false;
};

struct FileSyncItem {
    std::string sourcePath;
    std::string targetPath;
    std::uint64_t size = 0;
    std::uint64_t mtimeMs = 0;
    FileBlockDigest sha256{};
    bool hasSha256 = false;
    SyncAction action = SyncAction::Copy;
};

struct FileBlockHeader {
    FileBlockId fileId{};
    std::uint8_t messageType = 0;
    std::uint8_t transferFlags = 0;
    std::uint8_t errorCode = 0;
    BlockChecksumMethod checksumMethod = BlockChecksumMethod::Crc32C;
    FileOperation operation = FileOperation::Send;
    std::uint8_t protocolVersion = kFileProtocolVersion;
    std::uint64_t totalSize = 0;
    std::uint64_t offset = 0;
    std::uint32_t chunkSize = 0;
    std::uint32_t totalBlocks = 0;
    std::uint32_t blockCount = 0;
    std::uint32_t sequence = 0;
    std::uint64_t mtimeMs = 0;
    std::uint32_t blockSize = 0;
    std::uint32_t parallel = 1;
    std::uint32_t resultCount = 0;
    bool skipped = false;
    bool verified = false;
    FileBlockDigest fileDigest{};
    Bytes bitmap;
    std::vector<FileListEntry> entries;
    std::vector<FileSyncItem> syncItems;
    std::string path;
    std::string error;
};

struct FileBlockDescriptor {
    std::uint32_t index = 0;
    std::uint64_t offset = 0;
    std::uint64_t length = 0;
    FileBlockChecksum checksum{};
};

struct FileBlockEnvelope {
    FileBlockHeader header;
    std::vector<FileBlockDescriptor> descriptors;
    Bytes payload;
};

class FileBlockCodec final {
public:
    static Bytes encodeHeader(const FileBlockHeader& header,
                              std::string* error = nullptr);
    static bool decodeHeader(const Bytes& wire,
                             FileBlockHeader* header,
                             std::string* error = nullptr);

    static Bytes encodeBlock(std::uint32_t index,
                             std::uint64_t offset,
                             const Bytes& data,
                             BlockChecksumMethod method,
                             FileBlockDescriptor* descriptor = nullptr,
                             std::string* error = nullptr);
    static bool decodeBlock(const Bytes& wire,
                            BlockChecksumMethod method,
                            FileBlockDescriptor* descriptor,
                            Bytes* data,
                            std::string* error = nullptr);

    static Bytes encode(const FileBlockEnvelope& envelope,
                        std::string* error = nullptr);
    static bool decode(const Bytes& wire,
                       FileBlockEnvelope* envelope,
                       std::string* error = nullptr);

    static FileBlockChecksum checksum(const Bytes& data,
                                      BlockChecksumMethod method);
    static std::uint32_t blockCountFor(std::uint64_t totalSize,
                                       std::uint32_t chunkSize);
};

} // namespace filetransfer
} // namespace sc
