#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace syncplayer::lighting {

// 服务端灯光素材索引条目（.artrec）。
struct LightingAsset {
    std::string lightingId;
    std::string sha256;
    std::uint64_t sizeBytes = 0;
    std::uint16_t frameRateX100 = 0;
    std::uint16_t universeCount = 0;
    std::vector<std::uint16_t> universes;
    std::uint32_t totalFrames = 0;
    std::uint64_t durationUs = 0;
    std::string mediaFileName;
    std::string sourcePath;
    std::int64_t importedAtMs = 0;

    friend bool operator==(const LightingAsset& lhs, const LightingAsset& rhs);
};

struct LightingImportResult {
    bool ok = false;
    LightingAsset asset;
    std::string detail;
};

// 灯光素材仓库：校验 .artrec、计算 SHA-256、以 lightingId 稳定路径落盘并维护索引。
// 所有方法在同一线程串行调用；文件 IO 同步执行。
class LightingAssetStore final {
public:
    // rootDirectory 通常为 <data_root>/lighting。
    explicit LightingAssetStore(std::string rootDirectory);

    // 读取 <root>/index.json；不存在视为空仓库。
    bool load(std::string* detail = nullptr);
    bool saveIndex(std::string* detail = nullptr) const;

    // 导入 .artrec。lightingId 为空时按内容哈希分配；
    // 指定已有 lightingId 时替换该灯光文件（绑定保持不变）。
    LightingImportResult importFile(const std::string& sourcePath,
                                    const std::string& lightingId = {});

    const LightingAsset* find(const std::string& lightingId) const;
    // 索引存在且 <lightingId>.artrec 文件仍在磁盘上。
    bool isAvailable(const std::string& lightingId) const;
    std::string pathFor(const std::string& lightingId) const;
    bool removeAsset(const std::string& lightingId, std::string* detail = nullptr);

    const std::vector<LightingAsset>& entries() const noexcept { return assets_; }
    const std::string& rootDirectory() const noexcept { return root_; }

private:
    bool upsertAsset(LightingAsset asset);
    std::string allocateId(const std::string& sha256) const;

    std::string root_;
    std::vector<LightingAsset> assets_;
};

} // namespace syncplayer::lighting
