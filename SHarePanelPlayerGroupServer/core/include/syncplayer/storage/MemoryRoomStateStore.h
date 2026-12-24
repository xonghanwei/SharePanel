#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <vector>

#include "syncplayer/storage/IRoomStateStore.h"

namespace syncplayer::storage {

// 进程内参考实现：与 SQLite/etcd 使用相同的 CAS 与 fencing 语义。
// 非线程安全，只在 actor 执行线程调用。
class MemoryRoomStateStore : public IRoomStateStore {
public:
    StoreLoadResult load(RoomId roomId) override;
    StoreResult compareAndSwap(const RoomCasRequest& request) override;

    // 测试故障注入：下一次 CAS 返回指定状态且不落盘；传 Ok 取消注入。
    void failNextCas(StoreStatus status);
    void clear();

    std::size_t roomCount() const noexcept { return rooms_.size(); }

private:
    struct Entry {
        std::uint64_t revision = 0;
        Epoch epoch = 0;
        std::vector<std::uint8_t> payload;
    };

    std::map<RoomId, Entry> rooms_;
    bool failNext_ = false;
    StoreStatus nextStatus_ = StoreStatus::Ok;
};

} // namespace syncplayer::storage
