#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace syncplayer::lighting {

class LightingAssetStore;

// 绑定素材类型：纯音频素材绑灯不校验帧率，位置按音频播放位置推进。
enum class MediaKind : std::uint8_t {
    Video = 0,
    Audio = 1,
};

// 一条素材 ↔ 灯光绑定（对应播放列表条目/cue）。
// itemId 是绑定主键；materialId/materialHash 用于 Prepare 解析；
// lightingHash 记录绑定时的灯光内容，用于校验与替换检测。
struct LightingBinding {
    std::string itemId;
    std::string materialId;
    std::string materialHash;
    std::string lightingId;
    std::string lightingHash;
    std::uint64_t timecodeOffsetUs = 0;
    MediaKind mediaKind = MediaKind::Video;
    // 视频素材帧率（x100）；音频素材忽略。视频绑定必须 >0 且与灯光帧率一致。
    std::uint16_t mediaFrameRateX100 = 0;

    friend bool operator==(const LightingBinding& lhs, const LightingBinding& rhs);
};

// 素材 ↔ 灯光绑定表，持久化为 SP-LIGHTING-MAP JSON。
// 所有方法必须在同一事件线程串行调用；文件 IO 为同步执行。
class LightingBindingStore final {
public:
    explicit LightingBindingStore(std::string filePath = {});

    // 绑定帧率校验所需的灯光仓库；不接入时只校验字段完整性，Prepare 再兜底比对。
    void attachAssets(const LightingAssetStore& assets) { assets_ = &assets; }
    // 没有 LightingAssetStore 时，按 lightingId 直接读取 .artrec 帧率（x100）。
    using FrameRateLookup =
        std::function<bool(const std::string& lightingId, std::uint16_t& frameRateX100)>;
    void attachFrameRates(FrameRateLookup lookup) { frameRates_ = std::move(lookup); }

    // 读取文件。文件不存在视为空表并返回 true；解析失败时保留当前内存内容。
    // rejected 非空时，帧率不一致的绑定保留在表中并写入 rejected（Prepare 时再拒绝）；
    // 为空时保持旧行为，遇到不一致直接失败。
    bool load(std::string* detail = nullptr,
              std::vector<std::string>* rejected = nullptr);

    // 原子写回（临时文件 + rename）。filePath 为空时跳过 IO 并返回 true。
    bool save(std::string* detail = nullptr) const;

    // 校验后写入内存并自动 save。save 失败返回 false，但内存已更新。
    bool upsert(LightingBinding binding, std::string* detail = nullptr);
    bool removeItem(const std::string& itemId, std::string* detail = nullptr);

    const LightingBinding* find(const std::string& itemId) const;

    // Prepare 解析：按 materialId 与 materialHash 匹配 timecodeOffsetUs==0 的条目。
    // materialHash 非空时要求绑定哈希一致（绑定哈希为空视为通配）。
    // 同一素材存在多个不同灯光绑定（不同 cue）时视为歧义，返回 nullptr。
    const LightingBinding* findForPrepare(const std::string& materialId,
                                          const std::string& materialHash) const;
    // 服务端 Prepare 前的硬校验：该素材任一绑定帧率不一致即返回 false 并给出原因。
    bool checkMaterial(const std::string& materialId,
                       const std::string& materialHash,
                       std::string* detail = nullptr) const;

    const std::vector<LightingBinding>& entries() const noexcept { return entries_; }
    const std::string& filePath() const noexcept { return filePath_; }
    void clear() noexcept { entries_.clear(); }

private:
    bool validateFrameRate(const LightingBinding& binding, std::string& detail) const;

    std::string filePath_;
    std::vector<LightingBinding> entries_;
    FrameRateLookup frameRates_;
    const LightingAssetStore* assets_ = nullptr;
};

} // namespace syncplayer::lighting
