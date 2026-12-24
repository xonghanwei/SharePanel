#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace syncplayer::fileserver {

struct MaterialEntry {
    std::string materialId;
    std::string sha256;
    std::uint64_t sizeBytes = 0;
};

inline bool sameMaterial(const MaterialEntry& left, const MaterialEntry& right)
{
    return left.materialId == right.materialId && left.sha256 == right.sha256 &&
        left.sizeBytes == right.sizeBytes;
}

struct ManifestData {
    std::uint32_t schemaVersion = 1;
    std::uint64_t libraryRevision = 0;
    std::vector<MaterialEntry> materials;
    std::vector<std::string> pendingDeletes;
};

enum class CacheState {
    Missing,
    Downloading,
    Ready,
    Error,
};

struct MaterialView {
    MaterialEntry entry;
    CacheState cacheState = CacheState::Missing;
    int downloadProgress = 0;
    bool current = false;
};

} // namespace syncplayer::fileserver
