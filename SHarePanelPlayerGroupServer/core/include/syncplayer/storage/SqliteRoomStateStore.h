#pragma once

#include <string>

#include "syncplayer/storage/IRoomStateStore.h"

struct sqlite3;

namespace syncplayer::storage {

// 单机持久化：WAL + synchronous=FULL + BEGIN IMMEDIATE + revision CAS。
// 不提供进程/主机故障接管；多节点 fencing 由 etcd 实现。
class SqliteRoomStateStore : public IRoomStateStore {
public:
    explicit SqliteRoomStateStore(std::string path);
    ~SqliteRoomStateStore() override;

    SqliteRoomStateStore(const SqliteRoomStateStore&) = delete;
    SqliteRoomStateStore& operator=(const SqliteRoomStateStore&) = delete;

    StoreResult open();
    void close();
    bool isOpen() const noexcept { return db_ != nullptr; }

    StoreLoadResult load(RoomId roomId) override;
    StoreResult compareAndSwap(const RoomCasRequest& request) override;

private:
    StoreResult exec(const char* sql);
    StoreResult rollback();
    StoreResult commit();

    std::string path_;
    sqlite3* db_ = nullptr;
};

} // namespace syncplayer::storage
