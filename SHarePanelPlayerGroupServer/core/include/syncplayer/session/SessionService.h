#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>

#include "syncplayer/session/HeartbeatScheduler.h"
#include "syncplayer/session/SessionRegistry.h"
#include "syncplayer/transport/Connection.h"

namespace syncplayer::session {

// 房间层上行动作；SessionService 不直接触碰 RoomActor。
class IRoomSessionHost {
public:
    virtual ~IRoomSessionHost() = default;

    virtual bool isLeader(RoomId roomId) const = 0;
    virtual Epoch epoch(RoomId roomId) const = 0;
    virtual protocol::RoomSnapshot snapshot(RoomId roomId) const = 0;
    virtual bool addReplica(RoomId roomId, SessionId sessionId) = 0;
    virtual bool removeReplica(RoomId roomId, SessionId sessionId) = 0;
    virtual bool removeHost(RoomId roomId) = 0;

    // 已认证的会话消息（Ready/Stopped/HostCommand 等）交给房间层；默认忽略。
    virtual void onSessionMessage(RoomId roomId,
                                  Role role,
                                  SessionId sessionId,
                                  const protocol::Message& message)
    {
        (void)roomId;
        (void)role;
        (void)sessionId;
        (void)message;
    }

    // Join/Resume 成功发送快照后回调；房间层可补发 Prepare 等阶段消息。
    virtual void onSessionBound(RoomId roomId, Role role, SessionId sessionId)
    {
        (void)roomId;
        (void)role;
        (void)sessionId;
    }

    // 会话层周期推进；房间层据此驱动屏障超时。
    virtual void onTick(protocol::MonoUs nowMonoUs)
    {
        (void)nowMonoUs;
    }
};

struct SessionServiceConfig {
    HeartbeatConfig heartbeat;
    transport::ConnectionConfig connection;
    std::size_t maxReplicas = 8;
    protocol::MonoUs offlineRetentionUs = 90'000'000;
};

struct SessionMetrics {
    std::uint64_t joins = 0;
    std::uint64_t resumes = 0;
    std::uint64_t leaves = 0;
    std::uint64_t joinRejected = 0;
    std::uint64_t resumeRejected = 0;
    std::uint64_t heartbeatRounds = 0;
    std::uint64_t heartbeatReplies = 0;
    std::uint64_t heartbeatMisses = 0;
    std::uint64_t evictions = 0;
    std::uint64_t offlineExpired = 0;
    std::uint64_t queueHighWatermarkEvents = 0;
    std::uint64_t queueRejected = 0;
    std::uint64_t slowConnectionCloses = 0;
    std::uint64_t staleConnectionEvents = 0;
};

using ClockFn = std::function<protocol::MonoUs()>;

// 单线程串行调用；每房间一个 SessionRegistry 与 HeartbeatScheduler。
class SessionService final : public transport::IConnectionSink {
public:
    explicit SessionService(IRoomSessionHost& host,
                            SessionServiceConfig config = {},
                            ClockFn clock = {});
    ~SessionService() override;

    SessionService(const SessionService&) = delete;
    SessionService& operator=(const SessionService&) = delete;

    // 每次 attach 递增连接代际；重复 connectionId 返回 nullptr。
    transport::Connection* attach(std::uint64_t connectionId);
    transport::Connection* findConnection(std::uint64_t connectionId);
    void detach(std::uint64_t connectionId);
    void tick(protocol::MonoUs nowMonoUs);
    void stopAll(transport::CloseReason reason = transport::CloseReason::ServerShutdown);

    SessionMetrics metrics() const noexcept { return metrics_; }
    bool hasSession(RoomId roomId, Role role, SessionId sessionId) const;
    std::size_t connectionCount() const noexcept { return connections_.size(); }

    // 房间层下行出口：只投递给当前绑定且 Open、已认证的连接。
    bool sendToSession(RoomId roomId,
                       Role role,
                       SessionId sessionId,
                       const protocol::Message& message);
    bool sendSnapshotToSession(RoomId roomId,
                               Role role,
                               SessionId sessionId,
                               const protocol::RoomSnapshot& snapshot,
                               bool supersedePending);

    // 主动踢出房间：关闭该会话连接，onClosed 会同步解绑并通知房间层移除成员。
    bool kickSession(RoomId roomId,
                     Role role,
                     SessionId sessionId,
                     transport::CloseReason reason = transport::CloseReason::LocalClose);
    std::size_t broadcastToRoom(RoomId roomId,
                                const protocol::Message& message,
                                bool includeHost);
    // 时间码只发给分播，并按 (epoch, playbackId) 合并为最新槽位。
    std::size_t broadcastTimecode(RoomId roomId, const protocol::Timecode& timecode);

    void onMessage(transport::Connection& connection,
                   const protocol::Message& message) override;
    void onClosed(transport::Connection& connection,
                  transport::CloseReason reason) override;
    void onQueueHighWatermark(transport::Connection& connection) override;
    void onQueueRejected(transport::Connection& connection) override;

private:
    struct RoomRuntime;

    struct Binding {
        std::uint64_t connectionId = 0;
        std::uint64_t generation = 0;
    };

    struct RoomSink final : IHeartbeatSink {
        RoomSink(SessionService& service, RoomId roomId)
            : service(service)
            , roomId(roomId)
        {
        }

        std::uint8_t activeReplicaMask() const override;
        void onHeartbeatQuery(std::uint32_t roundId, std::uint8_t queryMask) override;
        void evictReplica(SessionId sessionId) override;
        void onHeartbeatRoundFinished(std::uint32_t roundId,
                                      std::uint8_t expectedMask,
                                      std::uint8_t receivedMask,
                                      std::uint8_t missingMask) override;

        SessionService& service;
        RoomId roomId;
    };

    RoomRuntime& roomFor(RoomId roomId);
    std::uint8_t onlineReplicaMask(RoomId roomId) const;
    void sendHeartbeat(RoomId roomId, std::uint32_t roundId, std::uint8_t queryMask);
    void evictReplica(RoomId roomId, SessionId sessionId);
    void recordHeartbeatRound(std::uint8_t missingMask);

    void handleJoin(transport::Connection& connection, const protocol::JoinRequest& request);
    void handleResume(transport::Connection& connection, const protocol::ResumeRequest& request);
    void handleLeave(transport::Connection& connection, const protocol::LeaveRequest& request);
    void handleHeartbeat(transport::Connection& connection,
                         const protocol::HeartbeatReply& reply);
    void handleClockSync(transport::Connection& connection,
                         const protocol::ClockSyncRequest& request);
    // Timecode 无 auth 字段，按连接已认证身份接收，且仅限主播。
    void handleTimecode(transport::Connection& connection,
                        const protocol::Timecode& timecode);
    transport::Connection* boundConnection(RoomId roomId,
                                           Role role,
                                           SessionId sessionId) const;
    bool authenticateMessage(transport::Connection& connection,
                             const protocol::Message& message);
    void sendSnapshot(transport::Connection& connection, RoomId roomId, bool supersede);
    void sendUnauthorized(transport::Connection& connection);

    IRoomSessionHost& host_;
    SessionServiceConfig config_;
    ClockFn clock_;
    std::uint64_t nextGeneration_ = 0;
    std::map<std::uint64_t, std::unique_ptr<transport::Connection>> connections_;
    std::map<RoomId, std::unique_ptr<RoomRuntime>> rooms_;
    std::map<SessionKey, Binding> bindings_;
    SessionMetrics metrics_;
};

} // namespace syncplayer::session
