#pragma once

#include <map>
#include <string>

#include "syncplayer/sdk/IMaterialPort.h"

namespace syncplayer::sdk {

struct FileMaterialStoreConfig {
    // 源目录；按 materialId 直接取同名文件。
    std::string sourceDirectory;
    // 校验通过后按内容 SHA-256 原子发布的缓存目录。
    std::string cacheDirectory;
};

// 本地素材端口：源文件复制到临时文件，流式 SHA-256 校验后原子发布。
// 缓存命中先重新校验；文件损坏时删除并按源文件重建。
// acquireAsync 同步完成并立即回调 listener。
class FileMaterialStore final : public IMaterialPort {
public:
    explicit FileMaterialStore(FileMaterialStoreConfig config);

    void setListener(IMaterialPortListener* listener) override;
    // 同步获取（灯光文件等小文件）：校验/发布后直接返回本地路径。
    bool acquire(const MaterialSpec& spec, std::string& localPath);
    bool lookup(const MaterialSpec& spec, std::string& localPath) override;
    bool acquireAsync(std::uint64_t token, const MaterialSpec& spec) override;
    // 源目录（或 setSourcePath 覆盖）里同名文件的字节数；不存在返回 0。
    // 供 FileClient 做“本地已有就直接用、只补差量”的版本判断，不触发复制/哈希。
    std::uint64_t sourceSize(const std::string& materialId) const;
    void cancel(std::uint64_t token) override;
    void invalidate(const std::string& sha256) override;
    void setSourcePath(const std::string& materialId, const std::string& path) override;

private:
    bool acquireLocal(const MaterialSpec& spec, std::string& localPath);

    FileMaterialStoreConfig config_;
    IMaterialPortListener* listener_ = nullptr;
    std::map<std::string, std::string> sourceOverrides_;
};

} // namespace syncplayer::sdk
