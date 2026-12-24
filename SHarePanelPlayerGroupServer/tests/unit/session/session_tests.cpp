#include <cstdint>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

#include "syncplayer/protocol/WireCodec.h"
#include "syncplayer/session/HeartbeatScheduler.h"
#include "syncplayer/session/SessionRegistry.h"
#include "syncplayer/session/SessionService.h"

using namespace syncplayer;
using namespace syncplayer::protocol;
using namespace syncplayer::session;
using namespace syncplayer::transport;

namespace {

int g_failures = 0;

void check(bool condition, const char* expression, int line)
{
    if (!condition) {
        std::printf("FAIL line %d: %s\n", line, expression);
        ++g_failures;
    }
}

#define CHECK(expr) check((expr), #expr, __LINE__)

constexpr RoomId kRoom = 42;

JoinRequest makeJoin(Role role, const std::string& mac, RoomId roomId = kRoom)
{
    JoinRequest request;
    request.roomId = roomId;
    request.role = role;
    request.sessionId = kUnassignedSessionId;
    request.mac = mac;
    request.name = mac;
    return request;
}

ResumeRequest makeResume(Role role, SessionId sessionId, Token token, Epoch epoch = 1)
{
    ResumeRequest request;
    request.auth = AuthBlock{kRoom, role, sessionId, token};
    request.epoch = epoch;
    return request;
}

LeaveRequest makeLeave(Role role, SessionId sessionId, Token token)
{
    LeaveRequest request;
    request.auth = AuthBlock{kRoom, role, sessionId, token};
    return request;
}

void registryCapacityAndNamespace()
{
    SessionRegistry registry(8, 0x12345678ULL, nullptr);

    const JoinDecision host = registry.join(makeJoin(Role::Host, "host"), 1, 1000);
    CHECK(host.error == SessionError::Ok);
    CHECK(host.session.key.sessionId == 0);
    CHECK(host.token != 0);
    CHECK(host.session.tokenHash == registry.hashToken(host.token));
    CHECK(registry.onlineReplicaMask(kRoom) == 0);

    for (std::uint8_t index = 0; index < 8; ++index) {
        const JoinDecision replica = registry.join(
            makeJoin(Role::Replica, "replica-" + std::to_string(index)),
            static_cast<std::uint64_t>(index) + 2,
            1000);
        CHECK(replica.error == SessionError::Ok);
        CHECK(replica.session.key.sessionId == index);
        CHECK(replica.token != 0);
    }
    CHECK(registry.onlineReplicaMask(kRoom) == 0xFF);
    CHECK(registry.memberReplicaMask(kRoom) == 0xFF);
    CHECK(registry.replicaCount(kRoom) == 8);
    CHECK(registry.find(kRoom, Role::Replica, 7) != nullptr);
    CHECK(registry.find(kRoom, Role::Host, 0) != nullptr);

    const JoinDecision overflow = registry.join(makeJoin(Role::Replica, "replica-9"), 10, 1000);
    CHECK(overflow.error == SessionError::SessionFull);

    const JoinDecision hostDuplicate = registry.join(makeJoin(Role::Host, "host"), 11, 1000);
    CHECK(hostDuplicate.error == SessionError::ResumeRequired);
    CHECK(hostDuplicate.session.key.sessionId == 0);

    const JoinDecision hostOtherMac = registry.join(makeJoin(Role::Host, "host-2"), 12, 1000);
    CHECK(hostOtherMac.error == SessionError::SessionFull);
}

void registryMacDedupAndResume()
{
    SessionRegistry registry(8, 0xABCDEF01ULL, nullptr);
    const JoinDecision first = registry.join(makeJoin(Role::Replica, "mac-a"), 3, 500);
    CHECK(first.error == SessionError::Ok);
    CHECK(first.session.key.sessionId == 0);

    const JoinDecision repeated = registry.join(makeJoin(Role::Replica, "mac-a"), 4, 600);
    CHECK(repeated.error == SessionError::ResumeRequired);
    CHECK(repeated.session.key.sessionId == 0);
    CHECK(registry.sessionCount() == 1);

    const ResumeRequest wrongToken = makeResume(Role::Replica, 0, first.token + 1);
    CHECK(registry.resume(wrongToken, 5, 700).error == SessionError::TokenInvalid);

    const ResumeRequest good = makeResume(Role::Replica, 0, first.token, 5);
    const ResumeDecision resumed = registry.resume(good, 5, 700);
    CHECK(resumed.error == SessionError::Ok);
    CHECK(resumed.previousGeneration == 3);
    CHECK(resumed.token == first.token);
    CHECK(registry.find(kRoom, Role::Replica, 0)->generation == 5);
    CHECK(registry.authenticate(good.auth, 5) == SessionError::Ok);
    CHECK(registry.authenticate(good.auth, 3) == SessionError::GenerationMismatch);

    CHECK(registry.leave(makeLeave(Role::Replica, 0, first.token), 3) ==
          SessionError::GenerationMismatch);
    CHECK(registry.leave(makeLeave(Role::Replica, 0, first.token), 5) == SessionError::Ok);
    CHECK(registry.find(kRoom, Role::Replica, 0) == nullptr);
    CHECK(registry.leave(makeLeave(Role::Replica, 0, first.token), 5) ==
          SessionError::NotFound);
}

void registryOfflineExpiry()
{
    SessionRegistry registry(8, 7, nullptr);
    JoinDecision joined = registry.join(makeJoin(Role::Replica, "offline"), 9, 100);
    CHECK(joined.error == SessionError::Ok);
    CHECK(registry.unbind(kRoom, Role::Replica, 0, 8) == false);
    CHECK(registry.unbind(kRoom, Role::Replica, 0, 9) == true);
    CHECK(registry.onlineReplicaMask(kRoom) == 0);
    CHECK(registry.memberReplicaMask(kRoom) == 0x01);

    CHECK(registry.expireOffline(100 + 89, 90).empty());
    const std::vector<SessionKey> expired = registry.expireOffline(100 + 90, 90);
    CHECK(expired.size() == 1);
    CHECK(expired[0].sessionId == 0);
    CHECK(registry.sessionCount() == 0);
}

struct HeartbeatSink : IHeartbeatSink {
    std::uint8_t active = 0;
    std::vector<std::pair<std::uint32_t, std::uint8_t>> queries;
    std::vector<SessionId> evicted;
    std::vector<std::uint8_t> missing;

    std::uint8_t activeReplicaMask() const override { return active; }

    void onHeartbeatQuery(std::uint32_t roundId, std::uint8_t queryMask) override
    {
        queries.emplace_back(roundId, queryMask);
    }

    void evictReplica(SessionId sessionId) override
    {
        evicted.push_back(sessionId);
        active = static_cast<std::uint8_t>(active & ~(1u << sessionId));
    }

    void onHeartbeatRoundFinished(std::uint32_t,
                                  std::uint8_t,
                                  std::uint8_t,
                                  std::uint8_t missingMask) override
    {
        missing.push_back(missingMask);
    }
};

HeartbeatConfig fastConfig()
{
    HeartbeatConfig config;
    config.roundIntervalUs = 10;
    config.responseWindowUs = 10;
    config.maxMissedRounds = 3;
    return config;
}

void heartbeatXorCompletion()
{
    HeartbeatSink sink;
    sink.active = 0x03;
    HeartbeatScheduler scheduler(sink, fastConfig());

    scheduler.tick(0);
    CHECK(scheduler.roundActive());
    CHECK(scheduler.roundId() == 1);
    CHECK(scheduler.expectedMask() == 0x03);
    CHECK(scheduler.missingMask() == 0x03);
    CHECK(!scheduler.complete());
    CHECK(sink.queries.size() == 1);
    CHECK(sink.queries[0].first == 1);
    CHECK(sink.queries[0].second == 0);

    CHECK(scheduler.onReply(HeartbeatReply{1, 0x01}));
    CHECK(scheduler.receivedMask() == 0x01);
    CHECK(scheduler.missingMask() == 0x02);
    CHECK(!scheduler.complete());
    CHECK(!scheduler.onReply(HeartbeatReply{1, 0x01}));
    CHECK(scheduler.onReply(HeartbeatReply{1, 0x03}));
    CHECK(scheduler.complete());
    CHECK(scheduler.receivedMask() == 0x03);
    CHECK(!scheduler.onReply(HeartbeatReply{2, 0x02}));

    scheduler.tick(10);
    CHECK(sink.missing.back() == 0);
    CHECK(sink.evicted.empty());
    CHECK(scheduler.roundId() == 2);
    CHECK(sink.queries.size() == 2);
    CHECK(sink.queries[1].second == 0);
}

void heartbeatMissingAndEviction()
{
    HeartbeatSink sink;
    sink.active = 0x03;
    HeartbeatScheduler scheduler(sink, fastConfig());

    scheduler.tick(0);
    CHECK(scheduler.onReply(HeartbeatReply{1, 0x01}));

    scheduler.tick(10);
    CHECK(sink.queries.size() == 2);
    CHECK(sink.queries[1].first == 2);
    CHECK(sink.queries[1].second == 0x02);
    CHECK(scheduler.expectedMask() == 0x02);
    CHECK(scheduler.missedRounds(1) == 1);

    scheduler.tick(20);
    CHECK(scheduler.missedRounds(1) == 2);
    CHECK(sink.queries.back().second == 0x02);

    scheduler.tick(30);
    CHECK(scheduler.missedRounds(1) == 0);
    CHECK(sink.evicted.size() == 1);
    CHECK(sink.evicted[0] == 1);
    CHECK(sink.active == 0x01);
    CHECK(sink.missing.back() == 0x02);
}

void heartbeatMidRoundJoinAndRemoval()
{
    HeartbeatSink sink;
    sink.active = 0x01;
    HeartbeatScheduler scheduler(sink, fastConfig());

    scheduler.tick(0);
    CHECK(scheduler.onReply(HeartbeatReply{1, 0x01}));

    sink.active = 0x05;
    scheduler.tick(10);
    CHECK(sink.queries.size() == 2);
    CHECK(sink.queries[1].second == 0x04);
    CHECK(scheduler.expectedMask() == 0x04);
    CHECK(scheduler.onReply(HeartbeatReply{2, 0x04}));
    CHECK(scheduler.complete());

    sink.active = 0x01;
    scheduler.tick(20);
    scheduler.onSessionRemoved(0);
    CHECK((scheduler.expectedMask() & 0x01) == 0);
    CHECK(scheduler.complete());
}

class FakeHost : public IRoomSessionHost {
public:
    FakeHost()
    {
        snapshot_.epoch = 1;
        snapshot_.phase = Phase::Idle;
    }

    bool isLeader(RoomId) const override { return leader; }
    Epoch epoch(RoomId) const override { return currentEpoch; }
    RoomSnapshot snapshot(RoomId) const override { return snapshot_; }
    bool addReplica(RoomId, SessionId sessionId) override
    {
        if (!allowAdd) {
            return false;
        }
        added.push_back(sessionId);
        return true;
    }
    bool removeReplica(RoomId, SessionId sessionId) override
    {
        removed.push_back(sessionId);
        return true;
    }
    bool removeHost(RoomId) override { return true; }
    void onSessionMessage(RoomId, Role, SessionId, const Message& message) override
    {
        messages.push_back(std::holds_alternative<ClockSyncRequest>(message) ? "clock"
                                                                            : "other");
    }

    bool leader = true;
    bool allowAdd = true;
    Epoch currentEpoch = 1;
    RoomSnapshot snapshot_;
    std::vector<SessionId> added;
    std::vector<SessionId> removed;
    std::vector<std::string> messages;
};

bool feedMessage(Connection& connection, const Message& message)
{
    std::vector<std::uint8_t> frame;
    if (!encodeMessage(message, frame).ok()) {
        return false;
    }
    connection.feed(ByteView(frame));
    return true;
}

bool popMessage(Connection& connection, Message& message)
{
    std::vector<std::uint8_t> frame;
    if (!connection.popFrame(frame)) {
        return false;
    }
    MessageDecodeResult decoded = decodeMessage(ByteView(frame));
    if (!decoded.message.has_value()) {
        return false;
    }
    message = std::move(*decoded.message);
    return true;
}

Message popOrEmpty(Connection& connection)
{
    Message message = ErrorReply{};
    if (!popMessage(connection, message)) {
        std::printf("FAIL: expected outbound message\n");
        ++g_failures;
    }
    return message;
}

SessionServiceConfig serviceConfig(MonoUs roundUs = 1000, MonoUs windowUs = 1000)
{
    SessionServiceConfig config;
    config.heartbeat.roundIntervalUs = roundUs;
    config.heartbeat.responseWindowUs = windowUs;
    config.heartbeat.maxMissedRounds = 3;
    config.offlineRetentionUs = 100000;
    return config;
}

struct ServiceFixture {
    explicit ServiceFixture(SessionServiceConfig config = serviceConfig())
        : service(host, config, [this] { return now; })
    {
    }

    FakeHost host;
    MonoUs now = 1000;
    SessionService service;
};

struct Joined {
    Connection* connection = nullptr;
    SessionId sessionId = 0;
    Token token = 0;
};

Joined joinSession(SessionService& service,
                   std::uint64_t connectionId,
                   Role role,
                   const std::string& mac)
{
    Connection* connection = service.attach(connectionId);
    CHECK(connection != nullptr);
    Joined joined;
    joined.connection = connection;
    if (connection == nullptr) {
        return joined;
    }
    CHECK(feedMessage(*connection, makeJoin(role, mac)));
    const Message replyMessage = popOrEmpty(*connection);
    const JoinReply* reply = std::get_if<JoinReply>(&replyMessage);
    CHECK(reply != nullptr);
    if (reply == nullptr || reply->result != JoinResultCode::Ok) {
        return joined;
    }
    joined.sessionId = reply->sessionId;
    joined.token = reply->token;

    Message snapshot;
    CHECK(popMessage(*connection, snapshot));
    CHECK(std::holds_alternative<RoomSnapshot>(snapshot));
    return joined;
}

void serviceJoinResumeLeave()
{
    ServiceFixture fixture;
    const Joined host = joinSession(fixture.service, 1, Role::Host, "host-mac");
    CHECK(host.sessionId == 0);
    CHECK(host.token != 0);
    CHECK(fixture.service.metrics().joins == 1);

    const Joined replica = joinSession(fixture.service, 2, Role::Replica, "replica-0");
    CHECK(replica.sessionId == 0);
    CHECK(replica.token != 0);
    CHECK(fixture.host.added == std::vector<SessionId>{0});

    Connection* duplicate = fixture.service.attach(3);
    CHECK(duplicate != nullptr);
    CHECK(feedMessage(*duplicate, makeJoin(Role::Replica, "replica-0")));
    const Message duplicateMessage = popOrEmpty(*duplicate);
    const JoinReply* duplicateReply = std::get_if<JoinReply>(&duplicateMessage);
    CHECK(duplicateReply != nullptr);
    CHECK(duplicateReply != nullptr &&
          duplicateReply->result == JoinResultCode::ResumeRequired);
    CHECK(duplicateReply != nullptr && duplicateReply->sessionId == 0);
    CHECK(duplicate->state() == ConnectionState::Open);

    CHECK(feedMessage(*duplicate, makeResume(Role::Replica, 0, replica.token)));
    const Message resumeMessage = popOrEmpty(*duplicate);
    const ResumeReply* resumeReply = std::get_if<ResumeReply>(&resumeMessage);
    CHECK(resumeReply != nullptr);
    CHECK(resumeReply != nullptr && resumeReply->result == JoinResultCode::Ok);
    CHECK(resumeReply != nullptr && resumeReply->sessionId == 0);
    CHECK(resumeReply != nullptr && resumeReply->token == replica.token);

    Message resumeSnapshot;
    CHECK(popMessage(*duplicate, resumeSnapshot));
    CHECK(std::holds_alternative<RoomSnapshot>(resumeSnapshot));
    CHECK(replica.connection->state() == ConnectionState::Closed);
    CHECK(replica.connection->closeReason() == CloseReason::ReplacedByNewConnection);
    CHECK(fixture.service.metrics().resumes == 1);
    CHECK(fixture.service.metrics().staleConnectionEvents == 1);
    CHECK(fixture.host.added.size() == 2);

    CHECK(feedMessage(*duplicate, makeLeave(Role::Replica, 0, replica.token)));
    const Message leaveMessage = popOrEmpty(*duplicate);
    const LeaveReply* leaveReply = std::get_if<LeaveReply>(&leaveMessage);
    CHECK(leaveReply != nullptr);
    CHECK(leaveReply != nullptr && leaveReply->result == LeaveResultCode::Ok);
    CHECK(duplicate->state() == ConnectionState::Closed);
    CHECK(duplicate->closeReason() == CloseReason::LocalClose);
    CHECK(fixture.host.removed == std::vector<SessionId>{0});
    CHECK(!fixture.service.hasSession(kRoom, Role::Replica, 0));
    CHECK(fixture.service.metrics().leaves == 1);

    Connection* late = fixture.service.attach(4);
    CHECK(late != nullptr);
    CHECK(feedMessage(*late, makeResume(Role::Replica, 0, replica.token)));
    const Message lateMessage = popOrEmpty(*late);
    const ResumeReply* lateReply = std::get_if<ResumeReply>(&lateMessage);
    CHECK(lateReply != nullptr);
    CHECK(lateReply != nullptr && lateReply->result != JoinResultCode::Ok);
    CHECK(late->state() == ConnectionState::Closed);
    CHECK(fixture.service.metrics().resumeRejected == 1);
}

void serviceCapacity()
{
    ServiceFixture fixture;
    const Joined host = joinSession(fixture.service, 1, Role::Host, "host");
    CHECK(host.sessionId == 0);

    for (std::uint8_t index = 0; index < 8; ++index) {
        const Joined replica = joinSession(
            fixture.service, static_cast<std::uint64_t>(index) + 10, Role::Replica,
            "replica-" + std::to_string(index));
        CHECK(replica.sessionId == index);
    }
    CHECK(fixture.service.metrics().joins == 9);

    Connection* overflow = fixture.service.attach(30);
    CHECK(overflow != nullptr);
    CHECK(feedMessage(*overflow, makeJoin(Role::Replica, "replica-9")));
    const Message message = popOrEmpty(*overflow);
    const JoinReply* reply = std::get_if<JoinReply>(&message);
    CHECK(reply != nullptr);
    CHECK(reply != nullptr && reply->result == JoinResultCode::SessionFull);
    CHECK(overflow->state() == ConnectionState::Closed);
    CHECK(fixture.service.metrics().joinRejected == 1);
}

void serviceHeartbeatEviction()
{
    ServiceFixture fixture(serviceConfig(100, 100));
    const Joined replica = joinSession(fixture.service, 1, Role::Replica, "replica-0");
    CHECK(replica.sessionId == 0);

    fixture.service.tick(1000);
    Message query = popOrEmpty(*replica.connection);
    const HeartbeatQuery* first = std::get_if<HeartbeatQuery>(&query);
    CHECK(first != nullptr);
    CHECK(first != nullptr && first->roundId == 1);
    CHECK(first != nullptr && first->queryMask == 0);

    fixture.service.tick(1100);
    query = popOrEmpty(*replica.connection);
    const HeartbeatQuery* second = std::get_if<HeartbeatQuery>(&query);
    CHECK(second != nullptr && second->roundId == 2);
    CHECK(second != nullptr && second->queryMask == 0x01);

    fixture.service.tick(1200);
    query = popOrEmpty(*replica.connection);
    const HeartbeatQuery* third = std::get_if<HeartbeatQuery>(&query);
    CHECK(third != nullptr && third->roundId == 3);
    CHECK(third != nullptr && third->queryMask == 0x01);

    fixture.service.tick(1300);
    CHECK(replica.connection->state() == ConnectionState::Closed);
    CHECK(replica.connection->closeReason() == CloseReason::HeartbeatTimeout);
    CHECK(!fixture.service.hasSession(kRoom, Role::Replica, 0));
    CHECK(fixture.host.removed == std::vector<SessionId>{0});
    CHECK(fixture.service.metrics().evictions == 1);
    CHECK(fixture.service.metrics().heartbeatMisses == 3);
    CHECK(fixture.service.metrics().heartbeatRounds == 3);
}

void serviceHeartbeatReply()
{
    ServiceFixture fixture(serviceConfig(100, 100));
    const Joined replica = joinSession(fixture.service, 1, Role::Replica, "replica-0");

    fixture.service.tick(1000);
    Message query = popOrEmpty(*replica.connection);
    CHECK(std::holds_alternative<HeartbeatQuery>(query));

    CHECK(feedMessage(*replica.connection, HeartbeatReply{1, 0x01}));
    CHECK(fixture.service.metrics().heartbeatReplies == 1);
    CHECK(fixture.service.metrics().heartbeatMisses == 0);

    fixture.service.tick(1100);
    query = popOrEmpty(*replica.connection);
    const HeartbeatQuery* next = std::get_if<HeartbeatQuery>(&query);
    CHECK(next != nullptr && next->roundId == 2);
    CHECK(next != nullptr && next->queryMask == 0);
    CHECK(replica.connection->state() == ConnectionState::Open);
}

void serviceRejectsSpoofedHeartbeat()
{
    ServiceFixture fixture(serviceConfig(100, 100));
    const Joined replica = joinSession(fixture.service, 1, Role::Replica, "replica-0");

    fixture.service.tick(1000);
    Message query = popOrEmpty(*replica.connection);
    CHECK(std::holds_alternative<HeartbeatQuery>(query));

    CHECK(feedMessage(*replica.connection, HeartbeatReply{1, 0x03}));
    CHECK(replica.connection->state() == ConnectionState::Closed);
    CHECK(replica.connection->closeReason() == CloseReason::ProtocolError);
}

void serviceClockSyncAndRejection()
{
    ServiceFixture fixture;
    const Joined replica = joinSession(fixture.service, 1, Role::Replica, "replica-0");
    fixture.now = 5000;

    CHECK(feedMessage(*replica.connection, ClockSyncRequest{123}));
    const Message replyMessage = popOrEmpty(*replica.connection);
    const ClockSyncReply* reply = std::get_if<ClockSyncReply>(&replyMessage);
    CHECK(reply != nullptr);
    CHECK(reply != nullptr && reply->t0 == 123);
    CHECK(reply != nullptr && reply->t1 == 5000);
    CHECK(reply != nullptr && reply->t2 == 5000);
    CHECK(fixture.host.messages.empty());

    ServiceFixture rejected;
    rejected.host.leader = false;
    Connection* connection = rejected.service.attach(1);
    CHECK(connection != nullptr);
    CHECK(feedMessage(*connection, makeJoin(Role::Replica, "replica-0")));
    const Message message = popOrEmpty(*connection);
    const JoinReply* joinReply = std::get_if<JoinReply>(&message);
    CHECK(joinReply != nullptr);
    CHECK(joinReply != nullptr && joinReply->result == JoinResultCode::NotLeader);
    CHECK(connection->state() == ConnectionState::Closed);
    CHECK(rejected.service.metrics().joinRejected == 1);
}

} // namespace

int main()
{
    registryCapacityAndNamespace();
    registryMacDedupAndResume();
    registryOfflineExpiry();
    heartbeatXorCompletion();
    heartbeatMissingAndEviction();
    heartbeatMidRoundJoinAndRemoval();
    serviceJoinResumeLeave();
    serviceCapacity();
    serviceHeartbeatEviction();
    serviceHeartbeatReply();
    serviceRejectsSpoofedHeartbeat();
    serviceClockSyncAndRejection();

    if (g_failures == 0) {
        std::printf("session tests passed\n");
        return 0;
    }
    std::printf("session tests failed: %d\n", g_failures);
    return 1;
}
