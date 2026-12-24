#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "syncplayer/protocol/WireTypes.h"

namespace syncplayer::storage {

using protocol::Epoch;
using protocol::RoomId;

enum class StoreStatus {
    Ok,
    NotFound,
    Conflict,
    NotLeader,
    TimeoutUnknown,
    Unavailable,
    Corrupt,
};

inline const char* storeStatusName(StoreStatus status) noexcept
{
    switch (status) {
    case StoreStatus::Ok:
        return "Ok";
    case StoreStatus::NotFound:
        return "NotFound";
    case StoreStatus::Conflict:
        return "Conflict";
    case StoreStatus::NotLeader:
        return "NotLeader";
    case StoreStatus::TimeoutUnknown:
        return "TimeoutUnknown";
    case StoreStatus::Unavailable:
        return "Unavailable";
    case StoreStatus::Corrupt:
        return "Corrupt";
    }
    return "Unknown";
}

struct StoreLoadResult {
    StoreStatus status = StoreStatus::NotFound;
    std::uint64_t revision = 0;
    std::vector<std::uint8_t> payload;
    std::string detail;
};

struct RoomCasRequest {
    RoomId roomId = 0;
    // 0 表示记录必须不存在；否则必须与当前修订号完全一致。
    std::uint64_t expectedRevision = 0;
    // 领导任期，用于 fencing；低于已记录任期的写入必须拒绝。
    Epoch epoch = 0;
    // etcd leader 键 mod_revision；单机模式为 0。
    std::uint64_t leaderRevision = 0;
    std::vector<std::uint8_t> payload;
};

struct StoreResult {
    StoreStatus status = StoreStatus::Ok;
    std::uint64_t revision = 0;
    std::string detail;
};

// 存储只保存不透明快照字节与修订号；业务字段由 StateCodec 负责。
class IRoomStateStore {
public:
    virtual ~IRoomStateStore() = default;

    virtual StoreLoadResult load(RoomId roomId) = 0;
    virtual StoreResult compareAndSwap(const RoomCasRequest& request) = 0;
};

} // namespace syncplayer::storage
