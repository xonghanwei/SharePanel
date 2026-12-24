#include "syncplayer/sdk/FileLightingStore.h"

#include <utility>

namespace syncplayer::sdk {

FileLightingStore::FileLightingStore(FileLightingStoreConfig config)
    : store_(FileMaterialStoreConfig{std::move(config.sourceDirectory),
                                      std::move(config.cacheDirectory)})
{
}

bool FileLightingStore::acquire(const LightingSpec& spec, std::string& localPath)
{
    localPath.clear();
    if (spec.lightingId.empty()) {
        return false;
    }
    MaterialSpec material;
    material.materialId = spec.lightingId + ".artrec";
    material.sha256 = spec.lightingHash;
    material.sizeBytes = spec.sizeBytes;
    return store_.acquire(material, localPath);
}

} // namespace syncplayer::sdk
