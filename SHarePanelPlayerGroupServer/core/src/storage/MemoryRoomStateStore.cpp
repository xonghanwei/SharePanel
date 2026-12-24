#include "syncplayer/storage/MemoryRoomStateStore.h"

#include <utility>

namespace syncplayer::storage {

StoreLoadResult MemoryRoomStateStore::load(RoomId roomId)
{
    StoreLoadResult result;
    const auto it = rooms_.find(roomId);
    if (it == rooms_.end()) {
        result.status = StoreStatus::NotFound;
        return result;
    }
    result.status = StoreStatus::Ok;
    result.revision = it->second.revision;
    result.payload = it->second.payload;
    return result;
}

StoreResult MemoryRoomStateStore::compareAndSwap(const RoomCasRequest& request)
{
    if (failNext_) {
        failNext_ = false;
        if (nextStatus_ != StoreStatus::Ok) {
            return {nextStatus_, 0, "injected store failure"};
        }
    }

    const auto it = rooms_.find(request.roomId);
    const bool exists = it != rooms_.end();
    const std::uint64_t currentRevision = exists ? it->second.revision : 0;

    if (request.expectedRevision == 0) {
        if (exists) {
            return {StoreStatus::Conflict, currentRevision, "记录已存在"};
        }
    } else if (!exists || currentRevision != request.expectedRevision) {
        return {StoreStatus::Conflict, currentRevision, "revision 不匹配"};
    }

    if (exists && request.epoch < it->second.epoch) {
        return {StoreStatus::NotLeader, currentRevision, "epoch 低于已记录任期"};
    }

    Entry entry;
    entry.revision = exists ? currentRevision + 1 : 1;
    entry.epoch = request.epoch;
    entry.payload = request.payload;
    const std::uint64_t revision = entry.revision;
    rooms_[request.roomId] = std::move(entry);
    return {StoreStatus::Ok, revision, {}};
}

void MemoryRoomStateStore::failNextCas(StoreStatus status)
{
    failNext_ = status != StoreStatus::Ok;
    nextStatus_ = status;
}

void MemoryRoomStateStore::clear()
{
    rooms_.clear();
    failNext_ = false;
    nextStatus_ = StoreStatus::Ok;
}

} // namespace syncplayer::storage
