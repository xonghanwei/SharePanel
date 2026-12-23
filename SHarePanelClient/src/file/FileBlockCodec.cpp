#include "SharePanel/File/FileBlockCodec.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <utility>

#include "Crc32C.h"
#include "../identity/Sha256.h"

namespace sc {
namespace filetransfer {
namespace {

enum class MetadataKey : std::uint8_t {
    Path = 1,
    Error = 2
};

void appendU16(Bytes* out, std::uint16_t value) {
    out->push_back(static_cast<std::uint8_t>(value & 0xFFu));
    out->push_back(static_cast<std::uint8_t>((value >> 8) & 0xFFu));
}

void appendU32(Bytes* out, std::uint32_t value) {
    for (int i = 0; i < 4; ++i) {
        out->push_back(
            static_cast<std::uint8_t>((value >> (i * 8)) & 0xFFu));
    }
}

void appendU64(Bytes* out, std::uint64_t value) {
    for (int i = 0; i < 8; ++i) {
        out->push_back(
            static_cast<std::uint8_t>((value >> (i * 8)) & 0xFFu));
    }
}

void writeU16(Bytes* out, std::size_t offset, std::uint16_t value) {
    (*out)[offset] = static_cast<std::uint8_t>(value & 0xFFu);
    (*out)[offset + 1] = static_cast<std::uint8_t>((value >> 8) & 0xFFu);
}

void writeU32(Bytes* out, std::size_t offset, std::uint32_t value) {
    for (int i = 0; i < 4; ++i) {
        (*out)[offset + static_cast<std::size_t>(i)] =
            static_cast<std::uint8_t>((value >> (i * 8)) & 0xFFu);
    }
}

void writeU64(Bytes* out, std::size_t offset, std::uint64_t value) {
    for (int i = 0; i < 8; ++i) {
        (*out)[offset + static_cast<std::size_t>(i)] =
            static_cast<std::uint8_t>((value >> (i * 8)) & 0xFFu);
    }
}

std::uint16_t readU16(const Bytes& wire, std::size_t offset) {
    return static_cast<std::uint16_t>(
        static_cast<std::uint16_t>(wire[offset]) |
        (static_cast<std::uint16_t>(wire[offset + 1]) << 8));
}

std::uint32_t readU32(const Bytes& wire, std::size_t offset) {
    std::uint32_t value = 0;
    for (int i = 0; i < 4; ++i) {
        value |= static_cast<std::uint32_t>(
                     wire[offset + static_cast<std::size_t>(i)])
                 << (i * 8);
    }
    return value;
}

std::uint64_t readU64(const Bytes& wire, std::size_t offset) {
    std::uint64_t value = 0;
    for (int i = 0; i < 8; ++i) {
        value |= static_cast<std::uint64_t>(
                     wire[offset + static_cast<std::size_t>(i)])
                 << (i * 8);
    }
    return value;
}

bool setError(std::string* error, const char* message) {
    if (error) {
        *error = message;
    }
    return false;
}

Bytes encodeMetadata(const FileBlockHeader& header) {
    Bytes metadata;
    auto appendString = [&metadata](MetadataKey key,
                                    const std::string& value) {
        if (value.empty() || value.size() > 0xFFFFu) {
            return;
        }
        metadata.push_back(static_cast<std::uint8_t>(key));
        appendU16(&metadata, static_cast<std::uint16_t>(value.size()));
        metadata.insert(metadata.end(), value.begin(), value.end());
    };
    appendString(MetadataKey::Path, header.path);
    appendString(MetadataKey::Error, header.error);
    return metadata;
}

bool decodeMetadata(const Bytes& wire, FileBlockHeader* header,
                    std::string* error) {
    std::size_t offset = 0;
    while (offset < wire.size()) {
        if (wire.size() - offset < 3) {
            return setError(error, "truncated metadata header");
        }
        const auto key = static_cast<MetadataKey>(wire[offset]);
        const std::uint16_t length = readU16(wire, offset + 1);
        offset += 3;
        if (wire.size() - offset < length) {
            return setError(error, "truncated metadata value");
        }
        const std::string value(
            reinterpret_cast<const char*>(wire.data() + offset), length);
        offset += length;
        if (key == MetadataKey::Path) {
            header->path = value;
        } else if (key == MetadataKey::Error) {
            header->error = value;
        }
    }
    return true;
}

Bytes encodeEntry(const FileListEntry& entry) {
    Bytes out;
    appendU16(&out, static_cast<std::uint16_t>(entry.path.size()));
    out.insert(out.end(), entry.path.begin(), entry.path.end());
    appendU64(&out, entry.size);
    appendU64(&out, entry.mtimeMs);
    out.insert(out.end(), entry.sha256.begin(), entry.sha256.end());
    std::uint8_t flags = 0;
    if (entry.hasSha256) {
        flags |= 1u;
    }
    if (entry.directory) {
        flags |= 2u;
    }
    if (entry.symlink) {
        flags |= 4u;
    }
    out.push_back(flags);
    return out;
}

bool decodeEntry(const Bytes& wire,
                 std::size_t offset,
                 FileListEntry* entry,
                 std::size_t* consumed,
                 std::string* error) {
    if (!entry || !consumed || wire.size() - offset < 2) {
        return setError(error, "truncated list entry");
    }
    const std::uint16_t pathLength = readU16(wire, offset);
    offset += 2;
    if (wire.size() - offset < static_cast<std::size_t>(pathLength) + 49) {
        return setError(error, "truncated list entry");
    }
    entry->path.assign(
        reinterpret_cast<const char*>(wire.data() + offset), pathLength);
    offset += pathLength;
    entry->size = readU64(wire, offset);
    entry->mtimeMs = readU64(wire, offset + 8);
    std::copy(wire.begin() + static_cast<std::ptrdiff_t>(offset + 16),
              wire.begin() + static_cast<std::ptrdiff_t>(offset + 48),
              entry->sha256.begin());
    const std::uint8_t flags = wire[offset + 48];
    entry->hasSha256 = (flags & 1u) != 0;
    entry->directory = (flags & 2u) != 0;
    entry->symlink = (flags & 4u) != 0;
    *consumed = 2 + pathLength + 49;
    return true;
}

Bytes encodeSyncItem(const FileSyncItem& item) {
    Bytes out;
    appendU16(&out, static_cast<std::uint16_t>(item.sourcePath.size()));
    out.insert(out.end(), item.sourcePath.begin(), item.sourcePath.end());
    appendU16(&out, static_cast<std::uint16_t>(item.targetPath.size()));
    out.insert(out.end(), item.targetPath.begin(), item.targetPath.end());
    appendU64(&out, item.size);
    appendU64(&out, item.mtimeMs);
    out.insert(out.end(), item.sha256.begin(), item.sha256.end());
    out.push_back(static_cast<std::uint8_t>(item.action));
    out.push_back(item.hasSha256 ? 1u : 0u);
    return out;
}

bool decodeSyncItem(const Bytes& wire,
                    std::size_t offset,
                    FileSyncItem* item,
                    std::size_t* consumed,
                    std::string* error) {
    if (!item || !consumed || wire.size() - offset < 4) {
        return setError(error, "truncated sync item");
    }
    const std::uint16_t sourceLength = readU16(wire, offset);
    offset += 2;
    if (wire.size() - offset < sourceLength + 2) {
        return setError(error, "truncated sync item");
    }
    item->sourcePath.assign(
        reinterpret_cast<const char*>(wire.data() + offset), sourceLength);
    offset += sourceLength;
    const std::uint16_t targetLength = readU16(wire, offset);
    offset += 2;
    if (wire.size() - offset <
        static_cast<std::size_t>(targetLength) + 8 + 8 + 32 + 2) {
        return setError(error, "truncated sync item");
    }
    item->targetPath.assign(
        reinterpret_cast<const char*>(wire.data() + offset), targetLength);
    offset += targetLength;
    item->size = readU64(wire, offset);
    item->mtimeMs = readU64(wire, offset + 8);
    std::copy(wire.begin() + static_cast<std::ptrdiff_t>(offset + 16),
              wire.begin() + static_cast<std::ptrdiff_t>(offset + 48),
              item->sha256.begin());
    const std::uint8_t action = wire[offset + 48];
    if (action < static_cast<std::uint8_t>(SyncAction::Copy) ||
        action > static_cast<std::uint8_t>(SyncAction::Skip)) {
        return setError(error, "invalid sync action");
    }
    item->action = static_cast<SyncAction>(action);
    item->hasSha256 = wire[offset + 49] != 0;
    *consumed = 2 + sourceLength + 2 + targetLength + 8 + 8 + 32 + 2;
    return true;
}

Bytes encodeDescriptor(const FileBlockDescriptor& descriptor) {
    Bytes out;
    out.reserve(kFileBlockDescriptorSize);
    appendU32(&out, descriptor.index);
    appendU32(&out, 0);
    appendU64(&out, descriptor.offset);
    appendU64(&out, descriptor.length);
    out.insert(out.end(), descriptor.checksum.begin(),
               descriptor.checksum.end());
    return out;
}

bool decodeDescriptor(const Bytes& wire,
                      std::size_t offset,
                      FileBlockDescriptor* descriptor,
                      std::string* error) {
    if (!descriptor || wire.size() - offset < kFileBlockDescriptorSize) {
        return setError(error, "truncated block descriptor");
    }
    descriptor->index = readU32(wire, offset);
    descriptor->offset = readU64(wire, offset + 8);
    descriptor->length = readU64(wire, offset + 16);
    std::copy(wire.begin() + static_cast<std::ptrdiff_t>(offset + 24),
              wire.begin() + static_cast<std::ptrdiff_t>(
                                 offset + 24 + kFileBlockChecksumSize),
              descriptor->checksum.begin());
    return true;
}

Bytes encodePreamble(const FileBlockHeader& header,
                     const std::vector<FileBlockDescriptor>& descriptors,
                     std::string* error) {
    const Bytes metadata = encodeMetadata(header);
    if (metadata.size() > 0xFFFFu || header.entries.size() > 0xFFFFu ||
        header.syncItems.size() > 0xFFFFu ||
        header.bitmap.size() > 0xFFFFu ||
        descriptors.size() > std::numeric_limits<std::uint32_t>::max()) {
        setError(error, "metadata or section too large");
        return {};
    }

    Bytes entries;
    for (const auto& entry : header.entries) {
        if (entry.path.size() > 0xFFFFu) {
            setError(error, "list entry path too long");
            return {};
        }
        const Bytes encoded = encodeEntry(entry);
        entries.insert(entries.end(), encoded.begin(), encoded.end());
    }
    Bytes syncItems;
    for (const auto& item : header.syncItems) {
        if (item.sourcePath.size() > 0xFFFFu ||
            item.targetPath.size() > 0xFFFFu) {
            setError(error, "sync item path too long");
            return {};
        }
        const Bytes encoded = encodeSyncItem(item);
        syncItems.insert(syncItems.end(), encoded.begin(), encoded.end());
    }

    Bytes out(kFileBlockHeaderSize, 0);
    std::copy(std::begin(kFileBlockMagic), std::end(kFileBlockMagic),
              out.begin());
    out[4] = kFileBlockVersion;
    out[5] = header.messageType;
    out[6] = header.transferFlags;
    out[7] = header.errorCode;
    out[8] = static_cast<std::uint8_t>(header.checksumMethod);
    out[9] = static_cast<std::uint8_t>(header.operation);
    out[10] = header.protocolVersion;
    std::copy(header.fileId.begin(), header.fileId.end(), out.begin() + 12);
    writeU64(&out, 28, header.totalSize);
    writeU64(&out, 36, header.offset);
    writeU32(&out, 44, header.chunkSize);
    writeU32(&out, 48, header.totalBlocks);
    writeU32(&out, 52, static_cast<std::uint32_t>(descriptors.size()));
    writeU32(&out, 56, header.sequence);
    writeU16(&out, 60, static_cast<std::uint16_t>(metadata.size()));
    writeU16(&out, 62, static_cast<std::uint16_t>(header.entries.size()));
    writeU16(&out, 64, static_cast<std::uint16_t>(header.syncItems.size()));
    writeU16(&out, 66, static_cast<std::uint16_t>(header.bitmap.size()));
    writeU64(&out, 68, header.mtimeMs);
    writeU32(&out, 76, header.blockSize);
    writeU32(&out, 80, header.parallel == 0 ? 1u : header.parallel);
    std::uint32_t flags2 = 0;
    if (header.skipped) {
        flags2 |= 1u;
    }
    if (header.verified) {
        flags2 |= 2u;
    }
    writeU32(&out, 84, flags2);
    std::copy(header.fileDigest.begin(), header.fileDigest.end(),
              out.begin() + 88);
    writeU32(&out, 120, header.resultCount);

    out.insert(out.end(), metadata.begin(), metadata.end());
    out.insert(out.end(), entries.begin(), entries.end());
    out.insert(out.end(), syncItems.begin(), syncItems.end());
    out.insert(out.end(), header.bitmap.begin(), header.bitmap.end());
    for (const auto& descriptor : descriptors) {
        const Bytes encoded = encodeDescriptor(descriptor);
        out.insert(out.end(), encoded.begin(), encoded.end());
    }

    Bytes crcInput(out.begin(), out.begin() + 124);
    crcInput.insert(crcInput.end(), metadata.begin(), metadata.end());
    crcInput.insert(crcInput.end(), entries.begin(), entries.end());
    crcInput.insert(crcInput.end(), syncItems.begin(), syncItems.end());
    crcInput.insert(crcInput.end(), header.bitmap.begin(), header.bitmap.end());
    for (const auto& descriptor : descriptors) {
        const Bytes encoded = encodeDescriptor(descriptor);
        crcInput.insert(crcInput.end(), encoded.begin(), encoded.end());
    }
    writeU32(&out, 124, detail::crc32c(crcInput));
    return out;
}

bool decodePreamble(const Bytes& wire,
                    FileBlockHeader* header,
                    std::vector<FileBlockDescriptor>* descriptors,
                    std::size_t* consumed,
                    std::string* error) {
    if (!header || wire.size() < kFileBlockHeaderSize) {
        return setError(error, "frame too short");
    }
    if (!std::equal(std::begin(kFileBlockMagic), std::end(kFileBlockMagic),
                    wire.begin())) {
        return setError(error, "bad magic");
    }
    if (wire[4] != kFileBlockVersion) {
        return setError(error, "unsupported version");
    }

    FileBlockHeader parsed;
    parsed.messageType = wire[5];
    parsed.transferFlags = wire[6];
    parsed.errorCode = wire[7];
    parsed.checksumMethod = static_cast<BlockChecksumMethod>(wire[8]);
    parsed.operation = static_cast<FileOperation>(wire[9]);
    parsed.protocolVersion = wire[10];
    std::copy(wire.begin() + 12, wire.begin() + 28,
              parsed.fileId.begin());
    parsed.totalSize = readU64(wire, 28);
    parsed.offset = readU64(wire, 36);
    parsed.chunkSize = readU32(wire, 44);
    parsed.totalBlocks = readU32(wire, 48);
    parsed.blockCount = readU32(wire, 52);
    parsed.sequence = readU32(wire, 56);
    const std::uint16_t metadataLength = readU16(wire, 60);
    const std::uint16_t listCount = readU16(wire, 62);
    const std::uint16_t syncCount = readU16(wire, 64);
    const std::uint16_t bitmapLength = readU16(wire, 66);
    parsed.mtimeMs = readU64(wire, 68);
    parsed.blockSize = readU32(wire, 76);
    parsed.parallel = readU32(wire, 80);
    const std::uint32_t flags2 = readU32(wire, 84);
    parsed.skipped = (flags2 & 1u) != 0;
    parsed.verified = (flags2 & 2u) != 0;
    std::copy(wire.begin() + 88, wire.begin() + 120,
              parsed.fileDigest.begin());
    parsed.resultCount = readU32(wire, 120);

    const std::size_t metadataStart = kFileBlockHeaderSize;
    std::size_t offset = metadataStart + metadataLength;
    if (wire.size() < offset) {
        return setError(error, "truncated metadata");
    }
    const Bytes metadata(wire.begin() + metadataStart,
                         wire.begin() + static_cast<std::ptrdiff_t>(offset));
    if (!decodeMetadata(metadata, &parsed, error)) {
        return false;
    }

    for (std::uint16_t i = 0; i < listCount; ++i) {
        FileListEntry entry;
        std::size_t entryConsumed = 0;
        if (!decodeEntry(wire, offset, &entry, &entryConsumed, error)) {
            return false;
        }
        parsed.entries.push_back(std::move(entry));
        offset += entryConsumed;
    }
    for (std::uint16_t i = 0; i < syncCount; ++i) {
        FileSyncItem item;
        std::size_t itemConsumed = 0;
        if (!decodeSyncItem(wire, offset, &item, &itemConsumed, error)) {
            return false;
        }
        parsed.syncItems.push_back(std::move(item));
        offset += itemConsumed;
    }
    if (wire.size() - offset < bitmapLength) {
        return setError(error, "truncated block bitmap");
    }
    parsed.bitmap.assign(
        wire.begin() + static_cast<std::ptrdiff_t>(offset),
        wire.begin() + static_cast<std::ptrdiff_t>(offset + bitmapLength));
    offset += bitmapLength;
    const std::size_t sectionsEnd = offset;

    const std::size_t descriptorBytes =
        static_cast<std::size_t>(parsed.blockCount) *
        kFileBlockDescriptorSize;
    const std::size_t preambleSize = offset + descriptorBytes;
    if (wire.size() < preambleSize) {
        return setError(error, "truncated preamble");
    }

    std::vector<FileBlockDescriptor> parsedDescriptors;
    parsedDescriptors.reserve(parsed.blockCount);
    for (std::uint32_t i = 0; i < parsed.blockCount; ++i) {
        FileBlockDescriptor descriptor;
        const std::size_t descriptorOffset = offset + static_cast<std::size_t>(i) *
                                                        kFileBlockDescriptorSize;
        if (!decodeDescriptor(wire, descriptorOffset, &descriptor, error)) {
            return false;
        }
        if (parsed.chunkSize == 0 || parsed.totalBlocks == 0 ||
            descriptor.index >= parsed.totalBlocks ||
            descriptor.offset !=
                static_cast<std::uint64_t>(descriptor.index) *
                    parsed.chunkSize ||
            descriptor.length > parsed.chunkSize ||
            descriptor.offset + descriptor.length > parsed.totalSize) {
            return setError(error, "invalid block descriptor");
        }
        parsedDescriptors.push_back(descriptor);
    }
    if (parsed.blockCount > parsed.totalBlocks) {
        return setError(error, "invalid block count");
    }

    Bytes crcInput(wire.begin(), wire.begin() + 124);
    crcInput.insert(
        crcInput.end(), wire.begin() + static_cast<std::ptrdiff_t>(metadataStart),
        wire.begin() + static_cast<std::ptrdiff_t>(preambleSize));
    if (detail::crc32c(crcInput) != readU32(wire, 124)) {
        return setError(error, "header crc mismatch");
    }

    *header = std::move(parsed);
    if (descriptors) {
        *descriptors = std::move(parsedDescriptors);
    }
    if (consumed) {
        *consumed = preambleSize;
    }
    (void)sectionsEnd;
    return true;
}

} // namespace

FileBlockChecksum FileBlockCodec::checksum(const Bytes& data,
                                           BlockChecksumMethod method) {
    FileBlockChecksum out{};
    if (method == BlockChecksumMethod::None) {
        return out;
    }
    if (method == BlockChecksumMethod::Crc32C) {
        const std::uint32_t value = data.empty() ? 0u : detail::crc32c(data);
        for (int i = 0; i < 4; ++i) {
            out[static_cast<std::size_t>(i)] =
                static_cast<std::uint8_t>((value >> (i * 8)) & 0xFFu);
        }
        return out;
    }
    if (method == BlockChecksumMethod::Sha256) {
        identity::detail::Sha256Stream stream;
        if (!data.empty()) {
            stream.update(data.data(), data.size());
        }
        return stream.finish();
    }
    return out;
}

std::uint32_t FileBlockCodec::blockCountFor(std::uint64_t totalSize,
                                            std::uint32_t chunkSize) {
    if (chunkSize == 0) {
        return 0;
    }
    const std::uint64_t count =
        totalSize / chunkSize + (totalSize % chunkSize != 0 ? 1u : 0u);
    if (count > std::numeric_limits<std::uint32_t>::max()) {
        return 0;
    }
    return static_cast<std::uint32_t>(count);
}

Bytes FileBlockCodec::encodeHeader(const FileBlockHeader& header,
                                   std::string* error) {
    if (header.blockCount != 0 || !header.entries.empty() ||
        !header.syncItems.empty() || !header.bitmap.empty()) {
        setError(error, "header encoding requires zero data sections");
        return {};
    }
    return encodePreamble(header, {}, error);
}

bool FileBlockCodec::decodeHeader(const Bytes& wire,
                                  FileBlockHeader* header,
                                  std::string* error) {
    std::size_t consumed = 0;
    if (!decodePreamble(wire, header, nullptr, &consumed, error)) {
        return false;
    }
    if (consumed != wire.size()) {
        return setError(error, "trailing bytes after header");
    }
    return true;
}

Bytes FileBlockCodec::encodeBlock(std::uint32_t index,
                                  std::uint64_t offset,
                                  const Bytes& data,
                                  BlockChecksumMethod method,
                                  FileBlockDescriptor* descriptor,
                                  std::string* error) {
    if (data.size() > std::numeric_limits<std::uint64_t>::max()) {
        setError(error, "block too large");
        return {};
    }
    FileBlockDescriptor local;
    local.index = index;
    local.offset = offset;
    local.length = static_cast<std::uint64_t>(data.size());
    local.checksum = checksum(data, method);
    if (descriptor) {
        *descriptor = local;
    }

    Bytes out = encodeDescriptor(local);
    out.insert(out.end(), data.begin(), data.end());
    return out;
}

bool FileBlockCodec::decodeBlock(const Bytes& wire,
                                 BlockChecksumMethod method,
                                 FileBlockDescriptor* descriptor,
                                 Bytes* data,
                                 std::string* error) {
    if (!descriptor || !data) {
        return setError(error, "null output");
    }
    if (wire.size() < kFileBlockDescriptorSize) {
        return setError(error, "truncated block descriptor");
    }
    if (!decodeDescriptor(wire, 0, descriptor, error)) {
        return false;
    }
    if (descriptor->length > wire.size() - kFileBlockDescriptorSize) {
        return setError(error, "truncated block data");
    }
    const auto begin =
        wire.begin() + static_cast<std::ptrdiff_t>(kFileBlockDescriptorSize);
    const auto end = begin + static_cast<std::ptrdiff_t>(descriptor->length);
    const Bytes block(begin, end);
    if (checksum(block, method) != descriptor->checksum) {
        return setError(error, "block checksum mismatch");
    }
    *data = block;
    return true;
}

Bytes FileBlockCodec::encode(const FileBlockEnvelope& envelope,
                             std::string* error) {
    Bytes out = encodePreamble(envelope.header, envelope.descriptors, error);
    if (out.empty()) {
        return {};
    }
    std::uint64_t expected = 0;
    for (const auto& descriptor : envelope.descriptors) {
        expected += descriptor.length;
    }
    if (expected != envelope.payload.size()) {
        setError(error, "payload length mismatch");
        return {};
    }
    out.insert(out.end(), envelope.payload.begin(), envelope.payload.end());
    return out;
}

bool FileBlockCodec::decode(const Bytes& wire,
                            FileBlockEnvelope* envelope,
                            std::string* error) {
    if (!envelope) {
        return setError(error, "null output");
    }

    FileBlockEnvelope parsed;
    std::size_t consumed = 0;
    if (!decodePreamble(wire, &parsed.header, &parsed.descriptors,
                        &consumed, error)) {
        return false;
    }

    std::uint64_t expected = 0;
    for (const auto& descriptor : parsed.descriptors) {
        expected += descriptor.length;
    }
    if (expected != wire.size() - consumed) {
        return setError(error, "payload length mismatch");
    }

    std::size_t offset = consumed;
    for (const auto& descriptor : parsed.descriptors) {
        const auto begin =
            wire.begin() + static_cast<std::ptrdiff_t>(offset);
        const auto end = begin + static_cast<std::ptrdiff_t>(descriptor.length);
        const Bytes block(begin, end);
        if (checksum(block, parsed.header.checksumMethod) !=
            descriptor.checksum) {
            return setError(error, "block checksum mismatch");
        }
        parsed.payload.insert(parsed.payload.end(), begin, end);
        offset += static_cast<std::size_t>(descriptor.length);
    }

    *envelope = std::move(parsed);
    return true;
}

} // namespace filetransfer
} // namespace sc
