#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace syncplayer::lighting {

// 读取 .artrec 头里的帧率（x100），用于服务端绑定校验；错误文本写入 detail。
bool readArtRecFrameRateX100(const std::string& path,
                             std::uint16_t& frameRateX100,
                             std::string& detail);

// .artrec 头中与灯光库展示/校验相关的只读信息。
struct ArtRecInfo {
    std::uint64_t fileSizeBytes = 0;
    std::uint16_t frameRateX100 = 0;
    std::vector<std::uint16_t> universes;
    std::uint32_t totalFrames = 0;
    std::uint64_t durationUs = 0;
    std::string mediaFileName;
    // 从帧记录区解析出的首/末帧时间戳（微秒）：
    // 起播点 = 首帧时间戳，停止点 = 末帧时间戳（不再补一帧间隔）。
    std::int64_t firstFrameTimestampUs = 0;
    std::int64_t lastFrameTimestampUs = 0;
};

// 灯光库目录里的一个文件（不要求已关联素材）。
struct LightingFileInfo {
    std::string fileName;
    std::string filePath;
    std::string sha256;
    std::uint64_t sizeBytes = 0;
    ArtRecInfo artrec;
    bool valid = false;
    std::string detail;
};

enum class LightingMediaKind : std::uint8_t {
    Video = 0,
    Audio = 1,
};

// 一条「灯光文件 ↔ 素材」关联记录。
// 一对一约束：fileName 全局唯一、mediaMaterialId 全局唯一；name 允许重名。
struct LightingEntry {
    std::string entryId;
    std::string name;
    std::string fileName;
    std::string fileSha256;
    std::uint64_t fileSizeBytes = 0;
    std::uint16_t artrecFrameRateX100 = 0;
    std::vector<std::uint16_t> universes;
    std::uint32_t totalFrames = 0;
    std::uint64_t durationUs = 0;
    std::string mediaMaterialId;
    std::string mediaMaterialHash;
    std::uint16_t mediaFrameRateX100 = 0;
    LightingMediaKind mediaKind = LightingMediaKind::Video;
    // 起播点/停止点：相对素材的时间轴区间（停止点 = 起播点 + 时长）。
    std::int64_t timecodeOffsetUs = 0;
    std::int64_t stopPointUs = 0;
    std::string mediaFileNameInArtRec;
    std::string legacyItemId;
    std::int64_t createdAtMs = 0;
    std::int64_t updatedAtMs = 0;
};

enum class LightingEntryStatus {
    Ok = 0,
    NotFound,
    MaterialTaken,
    FileTaken,
    InvalidArgument,
    InvalidFile,
    IoError,
};

struct LightingEntryResult {
    bool ok = false;
    LightingEntry entry;
    LightingEntryStatus status = LightingEntryStatus::Ok;
    std::string detail;
    std::string existingEntryId;
    std::string existingName;
    std::string existingMaterialId;
};

// 灯光条目注册表（lighting/index.json v2）。
// 文件由灯光库目录持有：<root>/files/*.artrec；注册表只保存关联元数据。
// 所有方法在同一线程串行调用；文件 IO 同步执行。
class LightingAssetStore final {
public:
    // rootDirectory 通常为 <data_root>/lighting。
    explicit LightingAssetStore(std::string rootDirectory);

    bool load(std::string* detail = nullptr);
    bool saveIndex(std::string* detail = nullptr) const;

    // 扫描 <root>/files/*.artrec；无效文件也会返回，valid=false。
    std::vector<LightingFileInfo> scanFiles(std::string* detail = nullptr) const;
    std::string filesDirectory() const;

    // 给一个已存在于灯光库目录的文件建立一对一关联。
    LightingEntryResult associateFile(const std::string& fileName,
                                      const std::string& name,
                                      const std::string& mediaMaterialId,
                                      const std::string& mediaMaterialHash,
                                      std::uint16_t mediaFrameRateX100,
                                      LightingMediaKind mediaKind,
                                      std::int64_t timecodeOffsetUs,
                                      const std::string& legacyItemId = {});

    // 只允许修改名称与时间码偏移；文件与素材不可改。
    bool updateEntry(const std::string& entryId,
                     const std::string& name,
                     std::int64_t timecodeOffsetUs,
                     std::string* detail = nullptr);

    // 只解除关联，保留灯光库文件。
    bool removeEntry(const std::string& entryId, std::string* detail = nullptr);

    // 删除灯光库文件；若该文件有关联，一并删除关联。
    bool deleteFile(const std::string& fileName, std::string* detail = nullptr);

    const LightingEntry* findByEntryId(const std::string& entryId) const;
    const LightingEntry* findByFileName(const std::string& fileName) const;
    const LightingEntry* findByMaterial(const std::string& mediaMaterialId) const;

    const std::vector<LightingEntry>& entries() const noexcept { return entries_; }
    const std::string& rootDirectory() const noexcept { return root_; }

    std::string pathFor(const LightingEntry& entry) const;

    // 一次性把旧 bindings.json 迁移为关联记录；重复调用幂等。
    bool migrateBindings(const std::string& bindingsPath, std::string* detail = nullptr);
    const std::string& migrationReport() const noexcept { return migrationReport_; }

    static bool readArtRecInfo(const std::string& path,
                               ArtRecInfo& info,
                               std::string* detail = nullptr);

private:
    std::string allocateEntryId();
    bool appendEntry(LightingEntry entry, std::string* detail);

    std::string root_;
    std::vector<LightingEntry> entries_;
    std::int64_t bindingsImportedAtMs_ = 0;
    std::string migrationReport_;
};

} // namespace syncplayer::lighting
