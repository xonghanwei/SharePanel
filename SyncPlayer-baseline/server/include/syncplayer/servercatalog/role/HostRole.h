#pragma once

#include <cstdint>

#include "syncplayer/servercatalog/RoomContracts.h"

namespace syncplayer::servercatalog {

// 主播侧角色实现（P0 只做记录，不执行任何动作）。
class HostRole final : public IRoomRoleHandler {
public:
    explicit HostRole(IRoomContext* context = nullptr);

    protocol::Role role() const noexcept override;
    const char* handlerName() const noexcept override;
    ExpectedAction businessAction() const noexcept override { return ExpectedAction::HostBusiness; }
    bool accepts(const protocol::Message& message) const override;
    RoleAction plan(const protocol::Message& message) const override;
    void onBound(const SessionRef& session) override;
    void onMessage(const SessionRef& session, const protocol::Message& message) override;
    void execute(const SessionRef& session,
                 const protocol::Message& message,
                 IRoomContext& context) override;
    void onClosed(const SessionRef& session, TeardownReason reason) override;
    // 主播离房即房间会话结束：本房镜像必须复位，不能继续下发旧位置。
    bool resetsRoomMirrorOnClose() const noexcept override { return true; }

    std::uint64_t handledMessages() const noexcept override { return handledMessages_; }
    RoleAction lastAction() const noexcept override { return lastAction_; }

private:
    IRoomContext* context_ = nullptr;
    std::uint64_t handledMessages_ = 0;
    RoleAction lastAction_ = RoleAction::None;
};

} // namespace syncplayer::servercatalog
