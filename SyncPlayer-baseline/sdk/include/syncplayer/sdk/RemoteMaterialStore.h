#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "syncplayer/sdk/IMaterialPort.h"
#include "syncplayer/sdk/Sha256.h"

namespace syncplayer::sdk {

// 向服务端请求 [offset, offset+maxBytes) 区间；返回 false 表示发送失败。
using MaterialRequestFn =
    std::function<bool(const std::string& sha256, std::uint64_t offset, std::uint32_t maxBytes)>;

// 分播素材下载：支持多素材并行，每个素材保持多个在途分块，乱序响应按偏移重排后
// 顺序落盘并原子发布到缓存目录；分块落盘在后台写盘线程，传输状态与回调在宿主线程。
class RemoteMaterialStore final : public IMaterialPort, public IMaterialDataSink {
public:
    // 把回调投递回宿主线程；缺省时在写盘线程同步执行（单测/无事件循环场景）。
    using OwnerPost = std::function<void(std::function<void()>)>;

    RemoteMaterialStore(std::string cacheDirectory, MaterialRequestFn request);
    ~RemoteMaterialStore() override;

    RemoteMaterialStore(const RemoteMaterialStore&) = delete;
    RemoteMaterialStore& operator=(const RemoteMaterialStore&) = delete;

    void setOwnerPost(OwnerPost post);

    // IMaterialPort
    void setListener(IMaterialPortListener* listener) override;
    bool lookup(const MaterialSpec& spec, std::string& localPath) override;
    bool acquireAsync(std::uint64_t token, const MaterialSpec& spec) override;
    // Prepare 可接管同 hash 的后台下载，避免取消重下时混入旧响应。
    bool adopt(std::uint64_t fromToken, std::uint64_t toToken, const MaterialSpec& spec);
    void cancel(std::uint64_t token) override;
    void cancelAll();
    void invalidate(const std::string& sha256) override;
    IMaterialDataSink* dataSink() override { return this; }

    // IMaterialDataSink
    void onMaterialData(const std::string& sha256,
                        std::uint64_t offset,
                        bool last,
                        const std::vector<std::uint8_t>& data) override;
    void onMaterialDataError(const std::string& message) override;

    // 查询某个素材的下载进度；没有在途传输时返回 false。
    bool progress(const std::string& sha256,
                  std::uint64_t& received,
                  std::uint64_t& sizeBytes) const;

private:
    struct PendingChunk {
        std::vector<std::uint8_t> data;
        bool last = false;
    };

    struct Transfer {
        std::uint64_t token = 0;
        MaterialSpec spec;
        std::string hash;
        std::string tempPath;
        std::uint64_t size = 0;
        std::uint64_t received = 0;
        std::uint64_t requested = 0;
        std::size_t chunkSize = 0;
        // 已发出、尚未收到响应的分块：offset -> 请求字节数。
        // 只有在这里的分块才会被接受，用于丢弃切换会话/轮次后迟到的旧响应。
        std::map<std::uint64_t, std::uint32_t> requestedChunks;
        bool started = false;
        bool endSeen = false;
        bool lastAppended = false;
        // 数据已全部入写盘队列，等待写盘线程 flush/改名后回调宿主线程。
        bool finishing = false;
        std::map<std::uint64_t, PendingChunk> pending;
    };

    bool startTransfer(std::uint64_t token, const MaterialSpec& spec);
    // 写盘线程确认旧数据已落盘并关闭句柄后，按实际文件大小从块边界续传。
    void beginTransferAfterSync(const std::string& hash, std::uint64_t persistedSize);
    bool fillWindow(Transfer& transfer);
    bool appendContiguous(Transfer& transfer, std::string& error);
    void completeTransfer(const std::string& hash);
    void failTransfer(const std::string& hash,
                      const std::string& error,
                      bool discardPartial = false);

    // 写盘线程：只负责把分块按序写进 temp、flush/关闭并原子改名；
    // 传输状态与 listener 回调仍在宿主线程。
    struct WriteTask {
        std::string hash;
        std::string tempPath;
        std::vector<std::uint8_t> data;
        bool finalize = false;
        bool discard = false;
        // 只关闭写句柄（保留已写的分片文件，供断点续传）。
        bool closeOnly = false;
        // 关闭句柄并回报实际落盘大小，由宿主线程决定续传偏移。
        bool sync = false;
    };
    struct WriterState {
        std::thread thread;
        std::mutex mutex;
        std::condition_variable cv;
        std::deque<WriteTask> queue;
        bool stop = false;
    };

    void startWriter();
    void stopWriter();
    void enqueueWrite(WriteTask task);
    // 未安装 owner executor 时（单测/无事件循环）退回同步写盘，保持调用返回即可见。
    void writeTaskInline(const WriteTask& task);
    void writerLoop(const std::shared_ptr<WriterState>& state);
    void finishWriteOnOwner(const std::string& hash, bool ok, const std::string& error);

    // 客户端不做整文件哈希：缓存发布由 fileserver 负责，内容异常时删除后重新下载。

    std::string cacheDirectory_;
    MaterialRequestFn request_;
    IMaterialPortListener* listener_ = nullptr;
    std::map<std::string, std::unique_ptr<Transfer>> transfers_;
    std::shared_ptr<WriterState> writer_;
    // 宿主销毁后仍在事件队列里的完成回调需要能安全丢弃。
    std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);
    OwnerPost ownerPost_;
};

} // namespace syncplayer::sdk
