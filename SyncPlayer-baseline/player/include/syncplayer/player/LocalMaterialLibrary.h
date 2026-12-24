#pragma once

#include <QString>

#include <deque>
#include <functional>
#include <string>
#include <vector>

#include "syncplayer/fileserver/FileClient.h"
#include "syncplayer/fileserver/FileTypes.h"
#include "syncplayer/fileserver/QtJsonManifestStore.h"
#include "syncplayer/sdk/IMaterialPort.h"

namespace syncplayer::player {

// 播放器本地素材库：只读客户端 fileserver 同步到 cacheDir 的清单与文件，
// 不再连接文件通道、不下载、不上传。
class LocalMaterialLibrary final : public sdk::IMaterialPort {
public:
    explicit LocalMaterialLibrary(QString root);

    // FileClient 兼容的只读接口（UI/运行时沿用）。
    const std::vector<fileserver::MaterialView>& materials() const noexcept
    {
        return views_;
    }
    const fileserver::ManifestData& manifest() const noexcept { return manifest_; }
    bool libraryLoaded() const noexcept { return loaded_; }
    std::string syncStatus() const;
    bool refresh();
    bool deleteMaterial(const std::string& materialHash);

    // 已取消的写操作：保留空实现避免旧调用点崩溃。
    template <typename Entries>
    bool requestUploadPlan(const Entries& entries)
    {
        (void)entries;
        return false;
    }
    template <typename Path, typename Id, typename Hash, typename Error>
    bool startUploadWithHash(const Path& path, const Id& materialId, const Hash& hash,
                             std::uint64_t sizeBytes, Error& error)
    {
        (void)path;
        (void)materialId;
        (void)hash;
        (void)sizeBytes;
        error = "素材上传已取消";
        return false;
    }
    void tick() {}
    void setSourcePath(const std::string& materialId, const std::string& path)
    {
        (void)materialId;
        (void)path;
    }
    bool materialUploading() const noexcept { return false; }
    bool cancelUpload() { return false; }
    bool selectMaterial(const std::string& materialHash);
    bool wantsHash(const std::string& materialHash) const
    {
        (void)materialHash;
        return false;
    }
    void onMaterialList(const protocol::MaterialList& list) { (void)list; }
    void onMaterialListChanged(const protocol::MaterialListChanged& changed)
    {
        (void)changed;
    }
    void onMaterialData(const std::string& hash, std::uint64_t offset, bool last,
                        const std::vector<std::uint8_t>& data)
    {
        (void)hash;
        (void)offset;
        (void)last;
        (void)data;
    }
    void onMaterialDataError(const std::string& message) { (void)message; }
    void setOwnerPost(std::function<void(std::function<void()>)> post)
    {
        (void)post;
    }
    template <typename Channel>
    void attachChannel(Channel& channel)
    {
        (void)channel;
    }
    void setLibraryListener(fileserver::IFileClientListener* listener)
    {
        libraryListener_ = listener;
    }

    // IMaterialPort
    void setListener(sdk::IMaterialPortListener* listener) override;
    bool lookup(const sdk::MaterialSpec& spec, std::string& localPath) override;
    bool acquireAsync(std::uint64_t token, const sdk::MaterialSpec& spec) override;
    void cancel(std::uint64_t token) override;

private:
    std::string filePath(const std::string& hash) const;
    void rebuildViews();

    QString root_;
    fileserver::QtJsonManifestStore store_;
    fileserver::ManifestData manifest_;
    std::vector<fileserver::MaterialView> views_;
    sdk::IMaterialPortListener* listener_ = nullptr;
    fileserver::IFileClientListener* libraryListener_ = nullptr;
    bool loaded_ = false;
};

} // namespace syncplayer::player
