#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "syncplayer/protocol/WireCodec.h"
#include "syncplayer/protocol/WireTypes.h"

namespace syncplayer::material {

struct StoredMaterial {
    std::string materialId;
    std::string sha256;
    std::uint64_t sizeBytes = 0;
    std::string path;
};

// 按 SHA-256 命名保存对象；上传、读取和删除在同一事件线程串行执行。
class MaterialStore final {
public:
    explicit MaterialStore(std::string directory);

    const std::string& directory() const noexcept { return directory_; }

    bool importFile(const std::string& path,
                    const std::string& materialId,
                    StoredMaterial& out,
                    std::string& error);

    bool beginUpload(protocol::RoomId roomId,
                     const std::string& sha256,
                     std::uint64_t sizeBytes,
                     std::string& error);
    bool appendUpload(protocol::RoomId roomId,
                      const std::string& sha256,
                      std::uint64_t offset,
                      protocol::ByteView data,
                      std::string& error);
    bool finishUpload(protocol::RoomId roomId,
                      const std::string& sha256,
                      std::uint64_t sizeBytes,
                      std::string& error);
    bool cancelUpload(protocol::RoomId roomId,
                      const std::string& sha256,
                      std::string& error);
    // 断线时清理该房间全部在途上传（多素材并发上传后不再只有一个上传）。
    std::size_t cancelRoomUploads(protocol::RoomId roomId);
    bool hasActiveUpload(const std::string& sha256) const;

    bool has(const std::string& sha256) const;
    std::uint64_t size(const std::string& sha256) const;
    bool remove(const std::string& sha256, std::string& error);

    bool read(const std::string& sha256,
              std::uint64_t offset,
              std::uint32_t maxBytes,
              std::vector<std::uint8_t>& out,
              bool& last,
              std::string& error) const;

private:
    struct Upload {
        std::string sha256;
        std::uint64_t sizeBytes = 0;
        std::uint64_t received = 0;
        std::string tempPath;
    };

    // 同一房间允许多个素材并发上传，因此上传状态按 (房间, 内容哈希) 索引。
    struct UploadKey {
        protocol::RoomId roomId = 0;
        std::string sha256;

        bool operator<(const UploadKey& other) const noexcept
        {
            return roomId < other.roomId ||
                (roomId == other.roomId && sha256 < other.sha256);
        }
    };

    std::string normalizeHash(const std::string& sha256) const;
    std::string pathFor(const std::string& sha256) const;
    std::string tempFor(protocol::RoomId roomId, const std::string& sha256) const;

    std::string directory_;
    std::map<UploadKey, std::unique_ptr<Upload>> uploads_;
};

} // namespace syncplayer::material
