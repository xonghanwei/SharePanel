#include "syncplayer/servercatalog/role/ReplicaRole.h"

#include <variant>

namespace syncplayer::servercatalog {

ReplicaRole::ReplicaRole(IRoomContext* context)
    : context_(context)
{
}

protocol::Role ReplicaRole::role() const noexcept
{
    return protocol::Role::Replica;
}

const char* ReplicaRole::handlerName() const noexcept
{
    return "ReplicaRole";
}

bool ReplicaRole::accepts(const protocol::Message& message) const
{
    return std::holds_alternative<protocol::Ready>(message)
        || std::holds_alternative<protocol::Stopped>(message)
        || std::holds_alternative<protocol::ResyncRequest>(message)
        || std::holds_alternative<protocol::Timecode>(message);
}

void ReplicaRole::onBound(const SessionRef& session)
{
    (void)session;
}

RoleAction ReplicaRole::plan(const protocol::Message& message) const
{
    if (std::holds_alternative<protocol::Ready>(message)) {
        return RoleAction::MarkReady;
    }
    if (std::holds_alternative<protocol::Stopped>(message)) {
        return RoleAction::AckStopped;
    }
    if (std::holds_alternative<protocol::ResyncRequest>(message)) {
        return RoleAction::RequestResync;
    }
    // 跨角色消息也给出“本应触发”的动作，便于比对时区分"角色门禁拒绝"与"消息未识别"。
    if (std::holds_alternative<protocol::HostCommand>(message)) {
        return RoleAction::ApplyHostCommand;
    }
    if (std::holds_alternative<protocol::HostPlaybackSnapshot>(message)) {
        return RoleAction::ApplyHostSnapshot;
    }
    if (std::holds_alternative<protocol::Timecode>(message)) {
        return RoleAction::ApplyTimecode;
    }
    return RoleAction::None;
}

void ReplicaRole::onMessage(const SessionRef& session, const protocol::Message& message)
{
    (void)session;
    lastAction_ = plan(message);
    ++handledMessages_;
}

void ReplicaRole::execute(const SessionRef& session,
                          const protocol::Message& message,
                          IRoomContext& context)
{
    // 只经由窄接口交给旧业务执行器；不直接改状态、不广播、不关连接。
    (void)context.executeReplicaMessage(session, message);
}

void ReplicaRole::onClosed(const SessionRef& session, TeardownReason reason)
{
    (void)session;
    (void)reason;
}

} // namespace syncplayer::servercatalog
