#pragma once

#include <cstdint>
#include <deque>
#include <iosfwd>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "syncplayer/fileserver/IFileChannel.h"
#include "syncplayer/fileserver/IManifestStore.h"
#include "syncplayer/sdk/FileMaterialStore.h"
#include "syncplayer/sdk/RemoteMaterialStore.h"

namespace syncplayer::fileserver {

class IFileClientListener {
public:
    virtual ~IFileClientListener() = default;

    virtual void onLibraryChanged() {}
    virtual void onLibraryStatus(const std::string& message) { (void)message; }
    virtual void onUploadProgress(const std::string& materialHash,
                                  std::uint64_t offset,
                                  std::uint64_t sizeBytes)
    {
        (void)materialHash;
        (void)offset;
        (void)sizeBytes;
    }
    // 下载进度：包含素材名称，便于界面直接展示“文件名 + 进度”。
    virtual void onDownloadProgress(const std::string& materialId,
                                    std::uint64_t received,
                                    std::uint64_t sizeBytes,
                                    bool finished)
    {
        (void)materialId;
        (void)received;
        (void)sizeBytes;
        (void)finished;
    }
    virtual void onMaterialOperationResult(const protocol::MaterialOperationResult& result)
    {
        (void)result;
    }
    // 发送失败导致上传中止：上层据此把素材重新排队，避免丢失批量任务。
    virtual void onUploadAborted(const std::string& materialHash, const std::string& message)
    {
        (void)materialHash;
        (void)message;
    }
};

class FileClient final : public sdk::IMaterialPort,
                         public sdk::IMaterialPortListener,
                         public sdk::IMaterialDataSink,
                         public sdk::IMaterialLibrarySink {
public:
    // kind 选择本客户端同步的数据集：素材(0)或灯光(1)。同一文件通道上两个客户端共存。
    // sourceDirectory 为本地素材源目录：本地已有同一份文件时直接复用（复制+校验），
    // 只向服务端补差量，避免每次把整个素材库重新下载一遍。
    FileClient(std::string cacheDirectory,
               IManifestStore& manifestStore,
               std::uint8_t kind = protocol::kFileKindMaterial,
               std::string sourceDirectory = {});
    ~FileClient() override;

    FileClient(const FileClient&) = delete;
    FileClient& operator=(const FileClient&) = delete;

    void attachChannel(IFileChannel& channel);
    void setLibraryListener(IFileClientListener* listener) { libraryListener_ = listener; }
    // 下载落盘完成回调需要回到宿主（UI）线程，避免在写盘线程改传输状态。
    void setOwnerPost(sdk::RemoteMaterialStore::OwnerPost post);

    // IMaterialPort：PlaybackController 的 Prepare 获取入口。
    void setListener(sdk::IMaterialPortListener* listener) override;
    bool lookup(const sdk::MaterialSpec& spec, std::string& localPath) override;
    bool acquireAsync(std::uint64_t token, const sdk::MaterialSpec& spec) override;
    void cancel(std::uint64_t token) override;
    void invalidate(const std::string& sha256) override;
    sdk::IMaterialDataSink* dataSink() override { return this; }
    sdk::IMaterialLibrarySink* librarySink() override { return this; }
    void setSourcePath(const std::string& materialId, const std::string& path) override;

    // IMaterialDataSink / IMaterialLibrarySink
    void onMaterialData(const std::string& sha256,
                        std::uint64_t offset,
                        bool last,
                        const std::vector<std::uint8_t>& data) override;
    void onMaterialDataError(const std::string& message) override;
    void onClientReady() override;
    void onClientDisconnected() override;
    void onMaterialList(const protocol::MaterialList& list) override;
    void onMaterialListChanged(const protocol::MaterialListChanged& changed) override;
    void onMaterialOperationResult(const protocol::MaterialOperationResult& result) override;

    // 共享文件通道时，用于判断一条 MaterialData 是否属于本数据集。
    bool wantsHash(const std::string& sha256) const;

    // RemoteMaterialStore / FileMaterialStore 的完成回调。
    void onMaterialAcquired(const sdk::MaterialAcquireResult& result) override;

    bool refresh();
    bool deleteMaterial(const std::string& materialHash);
    bool selectMaterial(const std::string& materialHash);
    bool startUpload(const std::string& nativePath,
                     const std::string& materialId,
                     std::string& error);
    // 已在上层线程算好 SHA-256 时使用，避免在界面线程重复整文件哈希。
    bool startUploadWithHash(const std::string& nativePath,
                             const std::string& materialId,
                             const std::string& sha256,
                             std::uint64_t sizeBytes,
                             std::string& error);
    // 批量清单：一次询问服务器本批素材哪些缺失，只上传缺失内容。
    bool requestUploadPlan(const std::vector<protocol::MaterialBatchItem>& entries);
    bool cancelUpload();
    bool materialUploading() const { return !uploads_.empty(); }
    void tick();

    std::vector<MaterialView> materials() const;
    const ManifestData& manifest() const noexcept { return manifest_; }
    // 首次清单是否已完整收到（空素材库也会置 true），用于区分“还没拉到清单”和“素材库为空”。
    bool libraryLoaded() const noexcept { return libraryLoaded_; }
    std::string syncStatus() const { return syncStatus_; }

private:
    enum class ActiveKind {
        None,
        LocalPrepare,
        RemotePrepare,
    };

    sdk::MaterialSpec withLibrarySize(const sdk::MaterialSpec& spec) const;
    const MaterialEntry* findServerEntry(const std::string& hash) const;
    void startList();
    void applyLibrary(std::uint64_t revision, std::vector<MaterialEntry> entries);
    void startNextBackground();
    void startRemotePrepare();
    void cancelBackground(const std::string& materialHash);
    void commitDownload(const MaterialEntry& entry);
    bool saveManifest();
    bool deleteCache(const std::string& hash);
    void retryPendingDeletes();
    void notifyLibrary();
    void notifyStatus(const std::string& message);
    void resetUpload();

    struct UploadState {
        std::unique_ptr<std::ifstream> file;
        std::string path;
        std::string materialId;
        std::uint64_t sizeBytes = 0;
        std::uint64_t offset = 0;
        bool awaitingResult = false;
    };

    std::string cacheDirectory_;
    IManifestStore& manifestStore_;
    std::uint8_t kind_ = protocol::kFileKindMaterial;
    IFileChannel* channel_ = nullptr;
    sdk::RemoteMaterialStore remote_;
    sdk::FileMaterialStore local_;
    sdk::IMaterialPortListener* listener_ = nullptr;
    IFileClientListener* libraryListener_ = nullptr;

    ManifestData manifest_;
    std::vector<MaterialEntry> serverMaterials_;
    std::vector<MaterialEntry> collectedPages_;
    std::deque<MaterialEntry> downloadQueue_;
    // 后台并发下载：token 与素材 hash 双向索引，Prepare 可接管同名下载。
    std::map<std::uint64_t, MaterialEntry> backgroundTransfers_;
    std::map<std::string, std::uint64_t> backgroundByHash_;
    std::map<std::string, std::string> sourcePaths_;
    std::map<std::string, std::string> downloadErrors_;
    // 本地源目录命中的素材（hash→大小）：播放时直接复制校验，不进远程下载队列。
    std::map<std::string, std::uint64_t> sourceAvailable_;
    bool connected_ = false;
    bool collecting_ = false;
    bool libraryLoaded_ = false;
    std::uint64_t listRevision_ = 0;
    std::uint32_t nextOffset_ = 0;
    std::string syncStatus_;

    ActiveKind activeKind_ = ActiveKind::None;
    std::uint64_t activeToken_ = 0;
    sdk::MaterialSpec activeSpec_;
    MaterialEntry activeEntry_;
    int activeProgress_ = 0;
    std::uint64_t nextBackgroundToken_ = 0x8000000000000000ULL;
    std::string currentHash_;

    // 多素材并发上传：按内容哈希索引，素材数量不设上限。
    std::map<std::string, UploadState> uploads_;
    // 每 tick 发送预算的轮转起点，保证素材多时也能公平推进。
    std::size_t uploadRotation_ = 0;
};

} // namespace syncplayer::fileserver
