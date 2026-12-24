#pragma once

#include <string>

#include "syncplayer/sdk/FileMaterialStore.h"
#include "syncplayer/sdk/ILightingPort.h"

namespace syncplayer::sdk {

struct FileLightingStoreConfig {
    // 源目录；按 lightingId 直接取 <lightingId>.artrec。
    std::string sourceDirectory;
    // 校验通过后按内容 SHA-256 原子发布的缓存目录。
    std::string cacheDirectory;
};

// 本地灯光端口：复用 FileMaterialStore 的复制/校验/原子发布逻辑，
// 仅把 lightingId 映射为 <lightingId>.artrec。
class FileLightingStore final : public ILightingPort {
public:
    explicit FileLightingStore(FileLightingStoreConfig config);

    bool acquire(const LightingSpec& spec, std::string& localPath) override;

private:
    FileMaterialStore store_;
};

} // namespace syncplayer::sdk
