#include "syncplayer/servercatalog/ServerRoomManagerIndex.h"

#include <utility>

namespace syncplayer::servercatalog {

ServerRoomManagerFactory::ServerRoomManagerFactory(CreateFn create)
    : create_(std::move(create))
{
}

std::unique_ptr<IServerRoomManager> ServerRoomManagerFactory::create(
    protocol::RoomId roomId) const
{
    if (!create_) {
        return nullptr;
    }
    return create_(roomId);
}

bool ServerRoomManagerIndex::bind(std::unique_ptr<IServerRoomManager> manager)
{
    if (!manager) {
        return false;
    }
    const protocol::RoomId roomId = manager->roomId();
    std::lock_guard<std::mutex> lock(mutex_);
    // 房号唯一：已存在则拒绝，不覆盖、不回收旧管家。
    auto inserted = managers_.emplace(roomId, std::move(manager));
    return inserted.second;
}

std::unique_ptr<IServerRoomManager> ServerRoomManagerIndex::unbind(protocol::RoomId roomId)
{
    std::unique_ptr<IServerRoomManager> manager;
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = managers_.find(roomId);
    if (it == managers_.end()) {
        return nullptr;
    }
    manager = std::move(it->second);
    managers_.erase(it);
    return manager;
}

IServerRoomManager* ServerRoomManagerIndex::find(protocol::RoomId roomId) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = managers_.find(roomId);
    return it == managers_.end() ? nullptr : it->second.get();
}

bool ServerRoomManagerIndex::contains(protocol::RoomId roomId) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return managers_.find(roomId) != managers_.end();
}

std::vector<protocol::RoomId> ServerRoomManagerIndex::roomIds() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<protocol::RoomId> ids;
    ids.reserve(managers_.size());
    for (const auto& entry : managers_) {
        ids.push_back(entry.first);
    }
    return ids;
}

std::size_t ServerRoomManagerIndex::count() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return managers_.size();
}

} // namespace syncplayer::servercatalog
