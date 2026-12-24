#include "syncplayer/session/SessionService.h"

#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "syncplayer/transport/MonoClock.h"

namespace syncplayer::session {
namespace {

using protocol::Message;

template <typename T, typename = void>
struct HasAuth : std::false_type {
};

template <typename T>
struct HasAuth<T, std::void_t<decltype(std::declval<T>().auth)>> : std::true_type {
};

const protocol::AuthBlock* authOf(const Message& message)
{
    return std::visit(
        [](const auto& value) -> const protocol::AuthBlock* {
            using Value = std::decay_t<decltype(value)>;
            if constexpr (HasAuth<Value>::value) {
                return &value.auth;
            } else {
                return nullptr;
            }
        },
        message);
}

int bitCount(std::uint8_t mask) noexcept
{
    int count = 0;
    while (mask != 0) {
        count += mask & 1u;
        mask = static_cast<std::uint8_t>(mask >> 1);
    }
    return count;
}

std::uint8_t ownBit(protocol::SessionId sessionId) noexcept
{
    return static_cast<std::uint8_t>(1u << sessionId);
}

} // namespace

struct SessionService::RoomRuntime {
    RoomRuntime(SessionService& service, RoomId roomId, const SessionServiceConfig& config)
        : roomId(roomId)
        , registry(config.maxReplicas)
        , sink(service, roomId)
        , heartbeat(sink, config.heartbeat)
    {
    }

    RoomId roomId;
    SessionRegistry registry;
    RoomSink sink;
    HeartbeatScheduler heartbeat;
};

SessionService::SessionService(IRoomSessionHost& host,
                               SessionServiceConfig config,
                               ClockFn clock)
    : host_(host)
    , config_(config)
    , clock_(std::move(clock))
{
    if (!clock_) {
        clock_ = [] { return transport::steadyNowMonoUs(); };
    }
    if (config_.maxReplicas == 0) {
        config_.maxReplicas = 8;
    }
    if (config_.maxReplicas > protocol::kMaxReplicaSessionId + 1) {
        config_.maxReplicas = protocol::kMaxReplicaSessionId + 1;
    }
    if (config_.offlineRetentionUs == 0) {
        config_.offlineRetentionUs = 90'000'000;
    }
}

SessionService::~SessionService() = default;

SessionService::RoomRuntime& SessionService::roomFor(RoomId roomId)
{
    const auto entry = rooms_.find(roomId);
    if (entry != rooms_.end()) {
        return *entry->second;
    }
    auto runtime = std::make_unique<RoomRuntime>(*this, roomId, config_);
    RoomRuntime& reference = *runtime;
    rooms_.emplace(roomId, std::move(runtime));
    return reference;
}

transport::Connection* SessionService::attach(std::uint64_t connectionId)
{
    if (connections_.find(connectionId) != connections_.end()) {
        return nullptr;
    }
    ++nextGeneration_;
    auto connection = std::make_unique<transport::Connection>(
        connectionId, nextGeneration_, *this, config_.connection);
    transport::Connection* raw = connection.get();
    connections_.emplace(connectionId, std::move(connection));
    return raw;
}

transport::Connection* SessionService::findConnection(std::uint64_t connectionId)
{
    const auto entry = connections_.find(connectionId);
    return entry == connections_.end() ? nullptr : entry->second.get();
}

void SessionService::detach(std::uint64_t connectionId)
{
    const auto entry = connections_.find(connectionId);
    if (entry == connections_.end()) {
        return;
    }
    if (entry->second->state() != transport::ConnectionState::Closed) {
        entry->second->close(transport::CloseReason::PeerClosed);
    }
    connections_.erase(entry);
}

void SessionService::tick(protocol::MonoUs nowMonoUs)
{
    for (auto& entry : rooms_) {
        RoomRuntime& runtime = *entry.second;
        const std::vector<SessionKey> expired = runtime.registry.expireOffline(
            nowMonoUs, config_.offlineRetentionUs);
        for (const SessionKey& key : expired) {
            if (key.role == Role::Replica) {
                runtime.heartbeat.onSessionRemoved(key.sessionId);
                host_.removeReplica(key.roomId, key.sessionId);
            }
            bindings_.erase(key);
            ++metrics_.offlineExpired;
        }
        runtime.heartbeat.tick(nowMonoUs);
    }
    host_.onTick(nowMonoUs);
}

void SessionService::stopAll(transport::CloseReason reason)
{
    for (auto& entry : connections_) {
        entry.second->close(reason);
    }
}

bool SessionService::hasSession(RoomId roomId, Role role, SessionId sessionId) const
{
    const auto entry = rooms_.find(roomId);
    if (entry == rooms_.end()) {
        return false;
    }
    return entry->second->registry.find(roomId, role, sessionId) != nullptr;
}

void SessionService::onMessage(transport::Connection& connection, const Message& message)
{
    if (std::holds_alternative<protocol::JoinRequest>(message)) {
        handleJoin(connection, std::get<protocol::JoinRequest>(message));
        return;
    }
    if (std::holds_alternative<protocol::ResumeRequest>(message)) {
        handleResume(connection, std::get<protocol::ResumeRequest>(message));
        return;
    }
    if (std::holds_alternative<protocol::LeaveRequest>(message)) {
        handleLeave(connection, std::get<protocol::LeaveRequest>(message));
        return;
    }
    if (std::holds_alternative<protocol::HeartbeatReply>(message)) {
        handleHeartbeat(connection, std::get<protocol::HeartbeatReply>(message));
        return;
    }
    if (std::holds_alternative<protocol::ClockSyncRequest>(message)) {
        handleClockSync(connection, std::get<protocol::ClockSyncRequest>(message));
        return;
    }
    // Timecode 没有 auth 字段，必须按已认证连接身份处理。
    if (std::holds_alternative<protocol::Timecode>(message)) {
        handleTimecode(connection, std::get<protocol::Timecode>(message));
        return;
    }

    if (!authenticateMessage(connection, message)) {
        return;
    }
    const transport::ConnectionIdentity& identity = connection.identity();
    host_.onSessionMessage(identity.roomId,
                           identity.role,
                           identity.sessionId,
                           message);
}

void SessionService::handleJoin(transport::Connection& connection,
                                const protocol::JoinRequest& request)
{
    if (connection.authenticated()) {
        connection.close(transport::CloseReason::ProtocolError);
        return;
    }

    const Epoch currentEpoch = host_.epoch(request.roomId);
    if (!host_.isLeader(request.roomId)) {
        protocol::JoinReply reply;
        reply.result = protocol::JoinResultCode::NotLeader;
        reply.roomId = request.roomId;
        reply.sessionId = 0;
        reply.epoch = currentEpoch;
        connection.send(reply);
        connection.close(transport::CloseReason::LocalClose);
        ++metrics_.joinRejected;
        return;
    }

    RoomRuntime& runtime = roomFor(request.roomId);
    JoinDecision decision = runtime.registry.join(request, connection.generation(), clock_());
    if (decision.error == SessionError::ResumeRequired) {
        protocol::JoinReply reply;
        reply.result = protocol::JoinResultCode::ResumeRequired;
        reply.roomId = request.roomId;
        reply.sessionId = decision.session.key.sessionId;
        reply.epoch = currentEpoch;
        connection.send(reply);
        ++metrics_.joinRejected;
        return;
    }
    if (decision.error != SessionError::Ok) {
        protocol::JoinReply reply;
        reply.result = decision.error == SessionError::SessionFull
            ? protocol::JoinResultCode::SessionFull
            : protocol::JoinResultCode::Rejected;
        reply.roomId = request.roomId;
        reply.sessionId = 0;
        reply.epoch = currentEpoch;
        connection.send(reply);
        connection.close(transport::CloseReason::LocalClose);
        ++metrics_.joinRejected;
        return;
    }

    if (request.role == Role::Replica &&
        !host_.addReplica(request.roomId, decision.session.key.sessionId)) {
        runtime.registry.evict(request.roomId, Role::Replica, decision.session.key.sessionId);
        protocol::JoinReply reply;
        reply.result = protocol::JoinResultCode::Rejected;
        reply.roomId = request.roomId;
        reply.sessionId = decision.session.key.sessionId;
        reply.epoch = currentEpoch;
        connection.send(reply);
        connection.close(transport::CloseReason::LocalClose);
        ++metrics_.joinRejected;
        return;
    }

    SessionKey key{request.roomId, request.role, decision.session.key.sessionId};
    bindings_[key] = Binding{connection.connectionId(), connection.generation()};
    connection.bindIdentity(key.roomId, key.role, key.sessionId);
    if (key.role == Role::Replica) {
        runtime.heartbeat.onSessionOnline(key.sessionId);
    }
    ++metrics_.joins;

    protocol::JoinReply reply;
    reply.result = protocol::JoinResultCode::Ok;
    reply.roomId = key.roomId;
    reply.sessionId = key.sessionId;
    reply.token = decision.token;
    reply.epoch = currentEpoch;
    if (connection.send(reply) == transport::SendStatus::Closed) {
        return;
    }
    sendSnapshot(connection, key.roomId, false);
    host_.onSessionBound(key.roomId, key.role, key.sessionId);
}

void SessionService::handleResume(transport::Connection& connection,
                                  const protocol::ResumeRequest& request)
{
    if (connection.authenticated()) {
        connection.close(transport::CloseReason::ProtocolError);
        return;
    }

    const Epoch currentEpoch = host_.epoch(request.auth.roomId);
    if (!host_.isLeader(request.auth.roomId) || request.epoch > currentEpoch) {
        protocol::ResumeReply reply;
        reply.result = protocol::JoinResultCode::NotLeader;
        reply.roomId = request.auth.roomId;
        reply.sessionId = request.auth.sessionId;
        reply.epoch = currentEpoch;
        connection.send(reply);
        connection.close(transport::CloseReason::LocalClose);
        ++metrics_.resumeRejected;
        return;
    }

    RoomRuntime& runtime = roomFor(request.auth.roomId);
    ResumeDecision decision = runtime.registry.resume(
        request, connection.generation(), clock_());
    if (decision.error != SessionError::Ok) {
        protocol::ResumeReply reply;
        reply.result = decision.error == SessionError::TokenInvalid
            ? protocol::JoinResultCode::TokenInvalid
            : protocol::JoinResultCode::ResumeRequired;
        reply.roomId = request.auth.roomId;
        reply.sessionId = request.auth.sessionId;
        reply.epoch = currentEpoch;
        connection.send(reply);
        connection.close(transport::CloseReason::LocalClose);
        ++metrics_.resumeRejected;
        return;
    }

    const SessionKey key{request.auth.roomId, request.auth.role, request.auth.sessionId};
    if (request.auth.role == Role::Replica &&
        !host_.addReplica(key.roomId, key.sessionId)) {
        runtime.registry.evict(key.roomId, Role::Replica, key.sessionId);
        protocol::ResumeReply reply;
        reply.result = protocol::JoinResultCode::Rejected;
        reply.roomId = key.roomId;
        reply.sessionId = key.sessionId;
        reply.epoch = currentEpoch;
        connection.send(reply);
        connection.close(transport::CloseReason::LocalClose);
        ++metrics_.resumeRejected;
        return;
    }

    std::uint64_t replacedConnectionId = 0;
    const auto previous = bindings_.find(key);
    if (previous != bindings_.end() &&
        previous->second.connectionId != connection.connectionId()) {
        replacedConnectionId = previous->second.connectionId;
    }

    bindings_[key] = Binding{connection.connectionId(), connection.generation()};
    connection.bindIdentity(key.roomId, key.role, key.sessionId);
    if (key.role == Role::Replica) {
        runtime.heartbeat.onSessionOnline(key.sessionId);
    }
    ++metrics_.resumes;

    const protocol::RoomSnapshot snapshot = host_.snapshot(key.roomId);
    protocol::ResumeReply reply;
    reply.result = protocol::JoinResultCode::Ok;
    reply.roomId = key.roomId;
    reply.sessionId = key.sessionId;
    reply.token = request.auth.token;
    reply.epoch = snapshot.epoch == 0 ? currentEpoch : snapshot.epoch;
    reply.controlRev = snapshot.controlRev;
    reply.playbackId = snapshot.playbackId;
    reply.phase = snapshot.phase;

    if (replacedConnectionId != 0) {
        const auto old = connections_.find(replacedConnectionId);
        if (old != connections_.end()) {
            old->second->close(transport::CloseReason::ReplacedByNewConnection);
        }
    }

    if (connection.send(reply) == transport::SendStatus::Closed) {
        return;
    }
    sendSnapshot(connection, key.roomId, false);
    host_.onSessionBound(key.roomId, key.role, key.sessionId);
}

void SessionService::handleLeave(transport::Connection& connection,
                                 const protocol::LeaveRequest& request)
{
    const transport::ConnectionIdentity& identity = connection.identity();
    if (!identity.authenticated ||
        request.auth.roomId != identity.roomId ||
        request.auth.role != identity.role ||
        request.auth.sessionId != identity.sessionId) {
        sendUnauthorized(connection);
        return;
    }

    RoomRuntime& runtime = roomFor(identity.roomId);
    const SessionError error = runtime.registry.leave(request, connection.generation());
    protocol::LeaveReply reply;
    switch (error) {
    case SessionError::Ok:
        if (identity.role == Role::Replica) {
            host_.removeReplica(identity.roomId, identity.sessionId);
        }
        bindings_.erase(SessionKey{identity.roomId, identity.role, identity.sessionId});
        reply.result = protocol::LeaveResultCode::Ok;
        ++metrics_.leaves;
        break;
    case SessionError::TokenInvalid:
    case SessionError::InvalidRequest:
        reply.result = protocol::LeaveResultCode::TokenInvalid;
        break;
    default:
        reply.result = protocol::LeaveResultCode::NotFound;
        break;
    }
    connection.send(reply);
    connection.close(transport::CloseReason::LocalClose);
}

void SessionService::handleHeartbeat(transport::Connection& connection,
                                     const protocol::HeartbeatReply& reply)
{
    const transport::ConnectionIdentity& identity = connection.identity();
    if (!identity.authenticated || identity.role != Role::Replica) {
        connection.close(transport::CloseReason::ProtocolError);
        return;
    }
    // 每个分播只能上报自己的位，禁止代答其他分播。
    if (reply.replyMask != ownBit(identity.sessionId)) {
        connection.close(transport::CloseReason::ProtocolError);
        return;
    }

    RoomRuntime& runtime = roomFor(identity.roomId);
    if (runtime.heartbeat.onReply(reply)) {
        ++metrics_.heartbeatReplies;
    }
    runtime.registry.touch(SessionKey{identity.roomId, identity.role, identity.sessionId},
                           clock_());
}

void SessionService::handleClockSync(transport::Connection& connection,
                                     const protocol::ClockSyncRequest& request)
{
    if (!connection.authenticated()) {
        connection.close(transport::CloseReason::ProtocolError);
        return;
    }
    protocol::ClockSyncReply reply;
    reply.t0 = request.t0;
    reply.t1 = clock_();
    reply.t2 = reply.t1;
    connection.send(reply);
}

void SessionService::handleTimecode(transport::Connection& connection,
                                    const protocol::Timecode& timecode)
{
    const transport::ConnectionIdentity& identity = connection.identity();
    if (!identity.authenticated || identity.role != Role::Host) {
        connection.close(transport::CloseReason::ProtocolError);
        return;
    }

    const auto room = rooms_.find(identity.roomId);
    if (room == rooms_.end()) {
        connection.close(transport::CloseReason::ProtocolError);
        return;
    }
    room->second->registry.touch(
        SessionKey{identity.roomId, identity.role, identity.sessionId}, clock_());

    const protocol::Message message = timecode;
    host_.onSessionMessage(identity.roomId, identity.role, identity.sessionId, message);
}

transport::Connection* SessionService::boundConnection(RoomId roomId,
                                                       Role role,
                                                       SessionId sessionId) const
{
    const auto binding = bindings_.find(SessionKey{roomId, role, sessionId});
    if (binding == bindings_.end()) {
        return nullptr;
    }
    const auto connection = connections_.find(binding->second.connectionId);
    if (connection == connections_.end()) {
        return nullptr;
    }
    transport::Connection* raw = connection->second.get();
    if (raw->generation() != binding->second.generation) {
        return nullptr;
    }
    if (raw->state() != transport::ConnectionState::Open || !raw->authenticated()) {
        return nullptr;
    }
    return raw;
}

bool SessionService::sendToSession(RoomId roomId,
                                   Role role,
                                   SessionId sessionId,
                                   const protocol::Message& message)
{
    transport::Connection* connection = boundConnection(roomId, role, sessionId);
    return connection != nullptr && connection->send(message) == transport::SendStatus::Sent;
}

bool SessionService::kickSession(RoomId roomId,
                                 Role role,
                                 SessionId sessionId,
                                 transport::CloseReason reason)
{
    transport::Connection* connection = boundConnection(roomId, role, sessionId);
    if (connection == nullptr) {
        return false;
    }
    connection->close(reason);
    return true;
}

bool SessionService::sendSnapshotToSession(RoomId roomId,
                                           Role role,
                                           SessionId sessionId,
                                           const protocol::RoomSnapshot& snapshot,
                                           bool supersedePending)
{
    transport::Connection* connection = boundConnection(roomId, role, sessionId);
    return connection != nullptr &&
        connection->sendSnapshot(snapshot, supersedePending) == transport::SendStatus::Sent;
}

std::size_t SessionService::broadcastToRoom(RoomId roomId,
                                            const protocol::Message& message,
                                            bool includeHost)
{
    std::vector<transport::Connection*> targets;
    for (const auto& entry : bindings_) {
        if (entry.first.roomId != roomId) {
            continue;
        }
        if (!includeHost && entry.first.role == Role::Host) {
            continue;
        }
        transport::Connection* connection =
            boundConnection(entry.first.roomId, entry.first.role, entry.first.sessionId);
        if (connection != nullptr) {
            targets.push_back(connection);
        }
    }

    std::size_t sent = 0;
    for (transport::Connection* connection : targets) {
        if (connection->state() == transport::ConnectionState::Open &&
            connection->send(message) == transport::SendStatus::Sent) {
            ++sent;
        }
    }
    return sent;
}

std::size_t SessionService::broadcastTimecode(RoomId roomId,
                                              const protocol::Timecode& timecode)
{
    std::vector<transport::Connection*> targets;
    for (const auto& entry : bindings_) {
        if (entry.first.roomId != roomId || entry.first.role != Role::Replica) {
            continue;
        }
        transport::Connection* connection =
            boundConnection(entry.first.roomId, entry.first.role, entry.first.sessionId);
        if (connection != nullptr) {
            targets.push_back(connection);
        }
    }

    std::size_t sent = 0;
    for (transport::Connection* connection : targets) {
        if (connection->state() == transport::ConnectionState::Open &&
            connection->sendTimecode(timecode) == transport::SendStatus::Sent) {
            ++sent;
        }
    }
    return sent;
}

bool SessionService::authenticateMessage(transport::Connection& connection,
                                         const Message& message)
{
    const protocol::AuthBlock* auth = authOf(message);
    const transport::ConnectionIdentity& identity = connection.identity();
    if (auth == nullptr || !identity.authenticated) {
        sendUnauthorized(connection);
        return false;
    }
    if (auth->roomId != identity.roomId || auth->role != identity.role ||
        auth->sessionId != identity.sessionId) {
        sendUnauthorized(connection);
        return false;
    }
    const auto room = rooms_.find(identity.roomId);
    if (room == rooms_.end()) {
        sendUnauthorized(connection);
        return false;
    }
    const SessionError status = room->second->registry.authenticate(
        *auth, connection.generation());
    if (status != SessionError::Ok) {
        sendUnauthorized(connection);
        return false;
    }
    room->second->registry.touch(
        SessionKey{identity.roomId, identity.role, identity.sessionId}, clock_());
    return true;
}

void SessionService::sendUnauthorized(transport::Connection& connection)
{
    protocol::ErrorReply reply;
    reply.code = protocol::ErrorCode::Unauthorized;
    reply.retryable = false;
    reply.message = "session authentication failed";
    connection.send(reply);
    connection.close(transport::CloseReason::LocalClose);
}

void SessionService::sendSnapshot(transport::Connection& connection,
                                  RoomId roomId,
                                  bool supersede)
{
    const protocol::RoomSnapshot snapshot = host_.snapshot(roomId);
    if (snapshot.epoch == 0) {
        return;
    }
    connection.sendSnapshot(snapshot, supersede);
}

void SessionService::onClosed(transport::Connection& connection,
                              transport::CloseReason reason)
{
    if (reason == transport::CloseReason::QueueOverflow) {
        ++metrics_.slowConnectionCloses;
    }

    const transport::ConnectionIdentity& identity = connection.identity();
    if (!identity.authenticated) {
        return;
    }

    const SessionKey key{identity.roomId, identity.role, identity.sessionId};
    const auto binding = bindings_.find(key);
    if (binding == bindings_.end()) {
        return;
    }
    if (binding->second.connectionId != connection.connectionId() ||
        binding->second.generation != connection.generation()) {
        ++metrics_.staleConnectionEvents;
        return;
    }

    bindings_.erase(binding);
    const auto room = rooms_.find(identity.roomId);
    if (room != rooms_.end()) {
        room->second->registry.unbind(identity.roomId,
                                      identity.role,
                                      identity.sessionId,
                                      connection.generation());
        if (identity.role == Role::Replica) {
            room->second->heartbeat.onSessionRemoved(identity.sessionId);
            host_.removeReplica(identity.roomId, identity.sessionId);
        } else if (identity.role == Role::Host) {
            host_.removeHost(identity.roomId);
        }
    }
}

void SessionService::onQueueHighWatermark(transport::Connection&)
{
    ++metrics_.queueHighWatermarkEvents;
}

void SessionService::onQueueRejected(transport::Connection&)
{
    ++metrics_.queueRejected;
}

std::uint8_t SessionService::onlineReplicaMask(RoomId roomId) const
{
    std::uint8_t mask = 0;
    for (const auto& entry : bindings_) {
        const SessionKey& key = entry.first;
        if (key.roomId != roomId || key.role != Role::Replica) {
            continue;
        }
        const auto connection = connections_.find(entry.second.connectionId);
        if (connection == connections_.end()) {
            continue;
        }
        if (connection->second->state() != transport::ConnectionState::Open ||
            !connection->second->authenticated()) {
            continue;
        }
        mask = static_cast<std::uint8_t>(mask | ownBit(key.sessionId));
    }
    return mask;
}

void SessionService::sendHeartbeat(RoomId roomId,
                                   std::uint32_t roundId,
                                   std::uint8_t queryMask)
{
    ++metrics_.heartbeatRounds;
    const std::uint8_t online = onlineReplicaMask(roomId);
    const std::uint8_t target = queryMask == 0
        ? online
        : static_cast<std::uint8_t>(queryMask & online);
    if (target == 0) {
        return;
    }

    std::vector<std::uint64_t> targets;
    for (const auto& entry : bindings_) {
        if (entry.first.roomId != roomId || entry.first.role != Role::Replica) {
            continue;
        }
        if ((target & ownBit(entry.first.sessionId)) == 0) {
            continue;
        }
        targets.push_back(entry.second.connectionId);
    }

    protocol::HeartbeatQuery query;
    query.roundId = roundId;
    query.queryMask = queryMask;
    for (const std::uint64_t connectionId : targets) {
        const auto connection = connections_.find(connectionId);
        if (connection == connections_.end()) {
            continue;
        }
        if (connection->second->state() == transport::ConnectionState::Open) {
            connection->second->send(query);
        }
    }
}

void SessionService::evictReplica(RoomId roomId, SessionId sessionId)
{
    const auto room = rooms_.find(roomId);
    if (room == rooms_.end()) {
        return;
    }
    room->second->registry.evict(roomId, Role::Replica, sessionId);
    host_.removeReplica(roomId, sessionId);
    ++metrics_.evictions;

    const SessionKey key{roomId, Role::Replica, sessionId};
    const auto binding = bindings_.find(key);
    if (binding == bindings_.end()) {
        return;
    }
    const std::uint64_t connectionId = binding->second.connectionId;
    bindings_.erase(binding);
    const auto connection = connections_.find(connectionId);
    if (connection != connections_.end()) {
        connection->second->close(transport::CloseReason::HeartbeatTimeout);
    }
}

void SessionService::recordHeartbeatRound(std::uint8_t missingMask)
{
    metrics_.heartbeatMisses += static_cast<std::uint64_t>(bitCount(missingMask));
}

std::uint8_t SessionService::RoomSink::activeReplicaMask() const
{
    return service.onlineReplicaMask(roomId);
}

void SessionService::RoomSink::onHeartbeatQuery(std::uint32_t roundId,
                                                std::uint8_t queryMask)
{
    service.sendHeartbeat(roomId, roundId, queryMask);
}

void SessionService::RoomSink::evictReplica(SessionId sessionId)
{
    service.evictReplica(roomId, sessionId);
}

void SessionService::RoomSink::onHeartbeatRoundFinished(std::uint32_t roundId,
                                                        std::uint8_t expectedMask,
                                                        std::uint8_t receivedMask,
                                                        std::uint8_t missingMask)
{
    (void)roundId;
    (void)expectedMask;
    (void)receivedMask;
    service.recordHeartbeatRound(missingMask);
}

} // namespace syncplayer::session
