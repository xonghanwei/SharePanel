#include "syncplayer/servercatalog/role/HostRole.h"

#include <variant>

namespace syncplayer::servercatalog {

HostRole::HostRole(IRoomContext* context)
    : context_(context)
{
}

protocol::Role HostRole::role() const noexcept
{
    return protocol::Role::Host;
}

const char* HostRole::handlerName() const noexcept
{
    return "HostRole";
}

bool HostRole::accepts(const protocol::Message& message) const
{
    return std::holds_alternative<protocol::Ready>(message)
        || std::holds_alternative<protocol::Stopped>(message)
        || std::holds_alternative<protocol::Timecode>(message)
        || std::holds_alternative<protocol::HostCommand>(message)
        || std::holds_alternative<protocol::HostPlaybackSnapshot>(message)
        || std::holds_alternative<protocol::ResyncRequest>(message)
        || std::holds_alternative<protocol::PlaybackFinished>(message)
        || std::holds_alternative<protocol::HostAck>(message);
}

void HostRole::onBound(const SessionRef& session)
{
    (void)session;
}

RoleAction HostRole::plan(const protocol::Message& message) const
{
    if (std::holds_alternative<protocol::HostCommand>(message)) {
        return RoleAction::ApplyHostCommand;
    }
    if (std::holds_alternative<protocol::HostPlaybackSnapshot>(message)) {
        return RoleAction::ApplyHostSnapshot;
    }
    if (std::holds_alternative<protocol::Timecode>(message)) {
        return RoleAction::ApplyTimecode;
    }
    if (std::holds_alternative<protocol::Ready>(message)) {
        return RoleAction::MarkReady;
    }
    if (std::holds_alternative<protocol::Stopped>(message)) {
        return RoleAction::AckStopped;
    }
    if (std::holds_alternative<protocol::ResyncRequest>(message)) {
        return RoleAction::RequestResync;
    }
    if (std::holds_alternative<protocol::PlaybackFinished>(message)) {
        // 播完通知：由房间编排层回执并推进下一首，不映射到旧动作。
        return RoleAction::None;
    }
    return RoleAction::None;
}

void HostRole::onMessage(const SessionRef& session, const protocol::Message& message)
{
    (void)session;
    lastAction_ = plan(message);
    ++handledMessages_;
}

void HostRole::execute(const SessionRef& session,
                       const protocol::Message& message,
                       IRoomContext& context)
{
    // 只经由窄接口交给旧业务执行器；不直接改状态、不广播、不关连接。
    (void)context.executeHostMessage(session, message);
}

void HostRole::onClosed(const SessionRef& session, TeardownReason reason)
{
    (void)session;
    (void)reason;
}

} // namespace syncplayer::servercatalog
