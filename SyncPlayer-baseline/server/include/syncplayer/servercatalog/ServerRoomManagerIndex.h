#pragma once

#include <cstddef>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

#include "syncplayer/protocol/WireTypes.h"

namespace syncplayer::servercatalog {

// 管家最小接口：索引只需要身份，不暴露房内业务。
class IServerRoomManager {
public:
    virtual ~IServerRoomManager() = default;
    virtual protocol::RoomId roomId() const noexcept = 0;
};

// 管家工厂：由 Catalog 内部持有并调用。索引不持有、不调用它，避免隐式建房。
class ServerRoomManagerFactory final {
public:
    using CreateFn = std::function<std::unique_ptr<IServerRoomManager>(protocol::RoomId)>;

    ServerRoomManagerFactory() = default;
    explicit ServerRoomManagerFactory(CreateFn create);

    bool configured() const noexcept { return static_cast<bool>(create_); }

    // 只在 Catalog 明确要求时创建；未注入创建函数返回 nullptr。
    std::unique_ptr<IServerRoomManager> create(protocol::RoomId roomId) const;

private:
    CreateFn create_;
};

// 按房索引：只做 bind / lookup / unbind / roomIds / count。
// 没有 create 入口，未知房号查不到就是查不到，不会触发懒创建。
class ServerRoomManagerIndex final {
public:
    ServerRoomManagerIndex() = default;

    ServerRoomManagerIndex(const ServerRoomManagerIndex&) = delete;
    ServerRoomManagerIndex& operator=(const ServerRoomManagerIndex&) = delete;

    // v5.8：房间索引身份 GUID（索引创建时生成，与目录层同生命周期）。
    const protocol::Guid& indexGuid() const noexcept { return indexGuid_; }

    // 绑定由 Catalog 创建好的管家；房号重复则拒绝，返回 false。
    bool bind(std::unique_ptr<IServerRoomManager> manager);
    // 解绑并交还所有权；不存在返回 nullptr。
    std::unique_ptr<IServerRoomManager> unbind(protocol::RoomId roomId);

    // 只查不建：不存在返回 nullptr。
    IServerRoomManager* find(protocol::RoomId roomId) const;
    bool contains(protocol::RoomId roomId) const;

    std::vector<protocol::RoomId> roomIds() const;
    std::size_t count() const;

private:
    mutable std::mutex mutex_;
    // v5.8：索引身份 GUID，创建即固定。
    protocol::Guid indexGuid_ = protocol::newGuid();
    std::map<protocol::RoomId, std::unique_ptr<IServerRoomManager>> managers_;
};

} // namespace syncplayer::servercatalog
