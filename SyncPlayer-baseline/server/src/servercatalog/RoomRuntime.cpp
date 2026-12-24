#include "syncplayer/servercatalog/RoomRuntime.h"

#include <utility>

namespace syncplayer::servercatalog {

RoomRuntimePublisher::RoomRuntimePublisher(IRoomRuntimeHost& host, RoomId roomId)
    : host_(host)
    , roomId_(roomId)
{
}

void RoomRuntimePublisher::publishCommitted(const RoomState& state)
{
    host_.onCommitted(roomId_, state);
}

void RoomRuntimePublisher::publishEvent(const RoomEvent& event)
{
    host_.onEvent(roomId_, event);
}

void RoomRuntimePublisher::publishControl(const protocol::ControlEvent& event)
{
    host_.onControl(roomId_, event);
}

RoomRuntime::RoomRuntime(RoomId roomIdValue,
                         storage::IRoomStateStore& store,
                         IRoomRuntimeHost& host,
                         std::size_t dedupCapacity)
    : roomId(roomIdValue)
    , publisher(host, roomIdValue)
    , actor(std::make_unique<RoomActor>(roomIdValue, store, publisher, dedupCapacity))
{
    // 状态容器自初始化：谁创建谁就拿到已加载、已即任的房间状态。
    const RoomStatus loaded = actor->load();
    if (loaded.ok()) {
        (void)actor->becomeLeader(actor->state().epoch + 1);
    }
    lastPublished = actor->state();
    hasPublished = true;
}

RoomRuntimeStore::RoomRuntimeStore(storage::IRoomStateStore& store,
                                   IRoomRuntimeHost& host,
                                   std::size_t dedupCapacity)
    : store_(store)
    , host_(host)
    , dedupCapacity_(dedupCapacity == 0 ? 1 : dedupCapacity)
{
}

RoomRuntime* RoomRuntimeStore::ensureRuntime(RoomId roomId, bool* created)
{
    if (created != nullptr) {
        *created = false;
    }
    const auto found = rooms_.find(roomId);
    if (found != rooms_.end()) {
        return found->second.get();
    }
    auto runtime = std::make_unique<RoomRuntime>(roomId, store_, host_, dedupCapacity_);
    RoomRuntime* reference = runtime.get();
    rooms_.emplace(roomId, std::move(runtime));
    if (created != nullptr) {
        *created = true;
    }
    return reference;
}

RoomRuntime* RoomRuntimeStore::findRuntime(RoomId roomId) const
{
    const auto found = rooms_.find(roomId);
    return found == rooms_.end() ? nullptr : found->second.get();
}

void RoomRuntimeStore::forEachRoom(const std::function<void(RoomId, RoomRuntime&)>& fn)
{
    if (!fn) {
        return;
    }
    for (auto& entry : rooms_) {
        fn(entry.first, *entry.second);
    }
}

} // namespace syncplayer::servercatalog
