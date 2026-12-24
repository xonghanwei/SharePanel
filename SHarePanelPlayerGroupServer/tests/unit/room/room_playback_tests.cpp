#include <cstdint>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

#include "syncplayer/protocol/WireCodec.h"
#include "syncplayer/lighting/LightingAssetStore.h"
#include "syncplayer/lighting/LightingBindingStore.h"
#include "syncplayer/room/RoomPlaybackService.h"
#include "syncplayer/storage/MemoryRoomStateStore.h"

using namespace syncplayer;
using namespace syncplayer::protocol;
using namespace syncplayer::room;
using namespace syncplayer::session;
using namespace syncplayer::storage;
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

constexpr RoomId kRoom = 500;
const std::string kHash(64, 'a');

SessionServiceConfig makeConfig()
{
    SessionServiceConfig config;
    config.heartbeat.roundIntervalUs = 10'000'000;
    config.heartbeat.responseWindowUs = 10'000'000;
    config.heartbeat.maxMissedRounds = 3;
    config.offlineRetentionUs = 90'000'000;
    return config;
}

struct Fixture {
    Fixture()
        : rooms(store, kDefaultDedupCapacity, [this] { return now; })
        , service(rooms, makeConfig(), [this] { return now; })
    {
        rooms.attachSessions(service);
    }

    MemoryRoomStateStore store;
    MonoUs now = 1'000;
    RoomPlaybackService rooms;
    SessionService service;
};

struct Joined {
    Connection* connection = nullptr;
    SessionId sessionId = 0;
    Token token = 0;
    RoomSnapshot snapshot;
};

JoinRequest makeJoin(Role role, const std::string& mac)
{
    JoinRequest request;
    request.roomId = kRoom;
    request.role = role;
    request.sessionId = kUnassignedSessionId;
    request.mac = mac;
    request.name = mac;
    return request;
}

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

std::vector<Message> drain(Connection& connection)
{
    std::vector<Message> messages;
    Message message = ErrorReply{};
    while (popMessage(connection, message)) {
        messages.push_back(std::move(message));
    }
    return messages;
}

template <typename T>
const T* findMessage(const std::vector<Message>& messages)
{
    for (const Message& message : messages) {
        if (const auto* value = std::get_if<T>(&message)) {
            return value;
        }
    }
    return nullptr;
}

template <typename T>
int countMessages(const std::vector<Message>& messages)
{
    int count = 0;
    for (const Message& message : messages) {
        if (std::holds_alternative<T>(message)) {
            ++count;
        }
    }
    return count;
}

Joined joinSession(Fixture& fixture,
                   std::uint64_t connectionId,
                   Role role,
                   const std::string& mac)
{
    Joined joined;
    joined.connection = fixture.service.attach(connectionId);
    CHECK(joined.connection != nullptr);
    if (joined.connection == nullptr) {
        return joined;
    }
    CHECK(feedMessage(*joined.connection, makeJoin(role, mac)));

    const Message replyMessage = popOrEmpty(*joined.connection);
    const JoinReply* reply = std::get_if<JoinReply>(&replyMessage);
    CHECK(reply != nullptr);
    if (reply == nullptr || reply->result != JoinResultCode::Ok) {
        return joined;
    }
    joined.sessionId = reply->sessionId;
    joined.token = reply->token;

    Message snapshot;
    CHECK(popMessage(*joined.connection, snapshot));
    CHECK(std::holds_alternative<RoomSnapshot>(snapshot));
    if (const auto* value = std::get_if<RoomSnapshot>(&snapshot)) {
        joined.snapshot = *value;
    }
    return joined;
}

std::string tempFilePath(const std::string& name)
{
#ifdef _WIN32
    const char* root = std::getenv("TEMP");
    return std::string(root != nullptr ? root : ".") + "/" + name;
#else
    return "/tmp/" + name;
#endif
}

void appendLe16(std::string& out, std::uint16_t value)
{
    out.push_back(static_cast<char>(value & 0xFFu));
    out.push_back(static_cast<char>((value >> 8) & 0xFFu));
}

void appendLe32(std::string& out, std::uint32_t value)
{
    for (int shift = 0; shift < 32; shift += 8) {
        out.push_back(static_cast<char>((value >> shift) & 0xFFu));
    }
}

void appendLe64(std::string& out, std::uint64_t value)
{
    for (int shift = 0; shift < 64; shift += 8) {
        out.push_back(static_cast<char>((value >> shift) & 0xFFu));
    }
}

std::string minimalArtRec()
{
    std::string data;
    data.append("ARTREC", 6);
    data.append(2, '\0');
    appendLe16(data, 0x0100);
    appendLe16(data, 30);
    data.push_back(0);
    data.push_back(0);
    appendLe16(data, 1);       // universeCount
    appendLe32(data, 30);      // totalFrames
    appendLe64(data, 1000000); // durationUs
    appendLe64(data, 0);       // createTimestamp
    appendLe32(data, 68);      // mediaFileOffset
    appendLe32(data, 0);       // mediaFileLen
    data.append(20, '\0');
    data.push_back(0); // net
    data.push_back(0); // subNet
    data.push_back(1); // universe
    data.push_back(0); // channels
    data.append(16, '\0');
    return data;
}

void writeBinaryFile(const std::string& path, const std::string& content)
{
    std::FILE* file = std::fopen(path.c_str(), "wb");
    if (file == nullptr) {
        return;
    }
    (void)std::fwrite(content.data(), 1, content.size(), file);
    std::fclose(file);
}

void removeFileIfExists(const std::string& path)
{
    (void)std::remove(path.c_str());
}

Prepare makePrepare(Epoch epoch,
                    PlaybackId playbackId,
                    std::uint8_t expectedMask = 0,
                    const std::string& lightingHash = {},
                    const std::string& lightingId = {})
{
    Prepare prepare;
    prepare.epoch = epoch;
    prepare.playbackId = playbackId;
    prepare.materialId = "material-1";
    prepare.materialHash = kHash;
    prepare.lightingHash = lightingHash;
    prepare.lightingId = lightingId;
    prepare.playlistRevision = 1;
    prepare.startPositionUs = 0;
    prepare.expectedMask = expectedMask;
    return prepare;
}

Ready makeReady(Epoch epoch,
                PlaybackId playbackId,
                SessionId sessionId,
                Token token,
                const std::string& hash = kHash,
                const std::string& lightingHash = {},
                const std::string& lightingId = {})
{
    Ready ready;
    ready.auth = AuthBlock{kRoom, Role::Replica, sessionId, token};
    ready.epoch = epoch;
    ready.playbackId = playbackId;
    ready.materialHash = hash;
    ready.lightingHash = lightingHash;
    ready.lightingId = lightingId;
    ready.ready = true;
    return ready;
}

Stopped makeStopped(Epoch epoch, PlaybackId playbackId, SessionId sessionId, Token token)
{
    Stopped stopped;
    stopped.auth = AuthBlock{kRoom, Role::Replica, sessionId, token};
    stopped.epoch = epoch;
    stopped.playbackId = playbackId;
    stopped.reason = StopReason::Normal;
    return stopped;
}

Scheduled makeScheduled(Epoch epoch, PlaybackId playbackId, MonoUs startAtHostMonoUs)
{
    Scheduled scheduled;
    scheduled.epoch = epoch;
    scheduled.playbackId = playbackId;
    scheduled.startAtHostMonoUs = startAtHostMonoUs;
    scheduled.startPositionUs = 0;
    return scheduled;
}

HostCommand makeCommand(Epoch epoch,
                        PlaybackId playbackId,
                        Token token,
                        OperationId operationId,
                        HostSeq hostSeq,
                        CommandType command)
{
    HostCommand message;
    message.auth = AuthBlock{kRoom, Role::Host, 0, token};
    message.epoch = epoch;
    message.playbackId = playbackId;
    message.operationId = operationId;
    message.hostSeq = hostSeq;
    message.command = command;
    message.value = 0;
    return message;
}

Timecode makeTimecode(Epoch epoch, PlaybackId playbackId, std::uint32_t sampleSeq)
{
    Timecode timecode;
    timecode.epoch = epoch;
    timecode.playbackId = playbackId;
    timecode.sampleSeq = sampleSeq;
    timecode.hostMonoUs = 10'000;
    timecode.positionUs = 1'000;
    timecode.playing = true;
    return timecode;
}

struct BasicRoom {
    Joined host;
    Joined replica0;
    Joined replica1;
    Epoch epoch = 0;
    PlaybackId playbackId = 1;
};

BasicRoom setupPrepared(Fixture& fixture, bool allReady = false)
{
    BasicRoom room;
    room.host = joinSession(fixture, 1, Role::Host, "host");
    room.replica0 = joinSession(fixture, 2, Role::Replica, "replica-0");
    room.replica1 = joinSession(fixture, 3, Role::Replica, "replica-1");
    room.epoch = fixture.rooms.epoch(kRoom);

    CHECK(fixture.rooms.prepare(kRoom, makePrepare(room.epoch, room.playbackId)).ok());

    if (allReady) {
        CHECK(feedMessage(*room.replica0.connection,
                          makeReady(room.epoch, room.playbackId, 0, room.replica0.token)));
        CHECK(feedMessage(*room.replica1.connection,
                          makeReady(room.epoch, room.playbackId, 1, room.replica1.token)));
    }
    return room;
}

void roomLazyLoadAndEpoch()
{
    MemoryRoomStateStore store;
    {
        RoomPlaybackService rooms(store);
        CHECK(rooms.isLeader(kRoom));
        CHECK(rooms.epoch(kRoom) == 1);
        const RoomSnapshot snapshot = rooms.snapshot(kRoom);
        CHECK(snapshot.epoch == 1);
        CHECK(snapshot.phase == Phase::Idle);
        CHECK(snapshot.playbackId == 0);
        CHECK(rooms.epoch(kRoom) == 1);
    }

    RoomPlaybackService restarted(store);
    CHECK(restarted.isLeader(kRoom));
    CHECK(restarted.epoch(kRoom) == 2);
}

void downlinkRequiresBinding()
{
    Fixture fixture;
    CHECK(fixture.rooms.isLeader(kRoom));

    protocol::AllReady allReady;
    allReady.epoch = 1;
    allReady.playbackId = 1;
    allReady.readyMask = 0x01;
    CHECK(!fixture.service.sendToSession(kRoom, Role::Host, 0, allReady));
    CHECK(fixture.service.broadcastToRoom(kRoom, allReady, true) == 0);

    const Joined host = joinSession(fixture, 1, Role::Host, "host");
    CHECK(host.connection != nullptr);
    CHECK(fixture.service.sendToSession(kRoom, Role::Host, 0, allReady));
    CHECK(fixture.service.broadcastToRoom(kRoom, allReady, false) == 0);
    CHECK(fixture.service.broadcastToRoom(kRoom, allReady, true) == 1);
    (void)drain(*host.connection);
}

void prepareAndReadyBarrier()
{
    Fixture fixture;
    BasicRoom room = setupPrepared(fixture, false);

    const std::vector<Message> hostMessages = drain(*room.host.connection);
    const std::vector<Message> replica0Messages = drain(*room.replica0.connection);
    const std::vector<Message> replica1Messages = drain(*room.replica1.connection);

    const Prepare* hostPrepare = findMessage<Prepare>(hostMessages);
    const Prepare* replicaPrepare = findMessage<Prepare>(replica0Messages);
    CHECK(hostPrepare != nullptr);
    CHECK(replicaPrepare != nullptr);
    CHECK(hostPrepare != nullptr && hostPrepare->expectedMask == 0x03);
    CHECK(replicaPrepare != nullptr && replicaPrepare->materialHash == kHash);
    CHECK(findMessage<Prepare>(replica1Messages) != nullptr);
    CHECK(fixture.rooms.metrics().prepares == 1);
    CHECK(fixture.rooms.metrics().prepareBroadcasts == 1);

    CHECK(feedMessage(*room.replica0.connection,
                      makeReady(room.epoch, room.playbackId, 0, room.replica0.token)));
    CHECK(countMessages<AllReady>(drain(*room.host.connection)) == 0);
    CHECK(fixture.rooms.metrics().readyAccepted == 1);

    CHECK(feedMessage(*room.replica1.connection,
                      makeReady(room.epoch, room.playbackId, 1, room.replica1.token)));
    const std::vector<Message> hostReady = drain(*room.host.connection);
    const std::vector<Message> replica0Ready = drain(*room.replica0.connection);
    const std::vector<Message> replica1Ready = drain(*room.replica1.connection);
    const AllReady* allReady = findMessage<AllReady>(hostReady);
    CHECK(allReady != nullptr);
    CHECK(allReady != nullptr && allReady->readyMask == 0x03);
    CHECK(findMessage<AllReady>(replica0Ready) != nullptr);
    CHECK(findMessage<AllReady>(replica1Ready) != nullptr);
    CHECK(countMessages<AllReady>(hostReady) == 1);

    CHECK(feedMessage(*room.replica1.connection,
                      makeReady(room.epoch, room.playbackId, 1, room.replica1.token)));
    CHECK(countMessages<AllReady>(drain(*room.host.connection)) == 0);
    CHECK(fixture.rooms.metrics().allReadyBroadcasts == 1);

    const RoomSnapshot snapshot = fixture.rooms.snapshot(kRoom);
    CHECK(snapshot.phase == Phase::Preparing);
    CHECK(snapshot.readyMask == 0x03);
    CHECK(snapshot.expectedMask == 0x03);
}

void scheduleRequiresBarrier()
{
    Fixture fixture;
    BasicRoom room = setupPrepared(fixture, false);
    (void)drain(*room.host.connection);
    (void)drain(*room.replica0.connection);
    (void)drain(*room.replica1.connection);

    const RoomStatus early =
        fixture.rooms.schedule(kRoom, makeScheduled(room.epoch, room.playbackId, 500'000));
    CHECK(early.code == RoomError::BarrierIncomplete);
    CHECK(fixture.rooms.metrics().scheduleRejected == 1);
    CHECK(countMessages<Scheduled>(drain(*room.host.connection)) == 0);

    CHECK(feedMessage(*room.replica0.connection,
                      makeReady(room.epoch, room.playbackId, 0, room.replica0.token)));
    CHECK(feedMessage(*room.replica1.connection,
                      makeReady(room.epoch, room.playbackId, 1, room.replica1.token)));
    (void)drain(*room.host.connection);
    (void)drain(*room.replica0.connection);
    (void)drain(*room.replica1.connection);

    CHECK(fixture.rooms.schedule(kRoom, makeScheduled(room.epoch, room.playbackId, 500'000)).ok());
    const std::vector<Message> hostMessages = drain(*room.host.connection);
    const Scheduled* scheduled = findMessage<Scheduled>(hostMessages);
    CHECK(scheduled != nullptr);
    CHECK(scheduled != nullptr && scheduled->startAtHostMonoUs == 500'000);
    CHECK(findMessage<Scheduled>(drain(*room.replica0.connection)) != nullptr);
    CHECK(findMessage<Scheduled>(drain(*room.replica1.connection)) != nullptr);
    CHECK(fixture.rooms.metrics().schedules == 1);
    CHECK(fixture.rooms.metrics().scheduledBroadcasts == 1);
    CHECK(fixture.rooms.snapshot(kRoom).phase == Phase::Scheduled);
}

void hostCommandAndControlBroadcast()
{
    Fixture fixture;
    BasicRoom room = setupPrepared(fixture, true);
    (void)drain(*room.host.connection);
    (void)drain(*room.replica0.connection);
    (void)drain(*room.replica1.connection);

    CHECK(fixture.rooms.schedule(kRoom, makeScheduled(room.epoch, room.playbackId, 500'000)).ok());
    (void)drain(*room.host.connection);
    (void)drain(*room.replica0.connection);
    (void)drain(*room.replica1.connection);

    CHECK(feedMessage(*room.host.connection,
                      makeCommand(room.epoch, room.playbackId, room.host.token, 1, 1,
                                  CommandType::Play)));

    const std::vector<Message> hostMessages = drain(*room.host.connection);
    const HostCommandResult* result = findMessage<HostCommandResult>(hostMessages);
    CHECK(result != nullptr);
    CHECK(result != nullptr && result->result == CommitResult::Committed);
    CHECK(result != nullptr && result->controlRev == 1);
    CHECK(countMessages<ControlEvent>(hostMessages) == 0);

    const ControlEvent* control = findMessage<ControlEvent>(drain(*room.replica0.connection));
    CHECK(control != nullptr);
    CHECK(control != nullptr && control->controlRev == 1);
    CHECK(control != nullptr && control->command == CommandType::Play);
    CHECK(findMessage<ControlEvent>(drain(*room.replica1.connection)) != nullptr);

    CHECK(fixture.rooms.metrics().hostCommands == 1);
    CHECK(fixture.rooms.metrics().controlBroadcasts == 1);
    CHECK(fixture.rooms.snapshot(kRoom).phase == Phase::Playing);
}

void timecodeForwardingAndDedup()
{
    Fixture fixture;
    BasicRoom room = setupPrepared(fixture, true);
    (void)drain(*room.host.connection);
    (void)drain(*room.replica0.connection);
    (void)drain(*room.replica1.connection);
    CHECK(fixture.rooms.schedule(kRoom, makeScheduled(room.epoch, room.playbackId, 500'000)).ok());
    (void)drain(*room.host.connection);
    (void)drain(*room.replica0.connection);
    (void)drain(*room.replica1.connection);
    CHECK(feedMessage(*room.host.connection,
                      makeCommand(room.epoch, room.playbackId, room.host.token, 1, 1,
                                  CommandType::Play)));
    (void)drain(*room.host.connection);
    (void)drain(*room.replica0.connection);
    (void)drain(*room.replica1.connection);

    CHECK(feedMessage(*room.host.connection,
                      makeTimecode(room.epoch, room.playbackId, 1)));
    CHECK(room.host.connection->state() == ConnectionState::Open);
    const Timecode* timecode = findMessage<Timecode>(drain(*room.replica0.connection));
    CHECK(timecode != nullptr);
    CHECK(timecode != nullptr && timecode->sampleSeq == 1);
    CHECK(findMessage<Timecode>(drain(*room.replica1.connection)) != nullptr);
    CHECK(countMessages<Timecode>(drain(*room.host.connection)) == 0);

    CHECK(feedMessage(*room.host.connection,
                      makeTimecode(room.epoch, room.playbackId, 1)));
    CHECK(countMessages<Timecode>(drain(*room.replica0.connection)) == 0);
    CHECK(fixture.rooms.metrics().staleTimecodes == 1);

    CHECK(feedMessage(*room.host.connection,
                      makeTimecode(room.epoch, room.playbackId, 2)));
    const Timecode* next = findMessage<Timecode>(drain(*room.replica0.connection));
    CHECK(next != nullptr);
    CHECK(next != nullptr && next->sampleSeq == 2);
    CHECK(fixture.rooms.metrics().timecodesForwarded == 2);

    CHECK(feedMessage(*room.replica1.connection,
                      makeTimecode(room.epoch, room.playbackId, 3)));
    CHECK(room.replica1.connection->state() == ConnectionState::Closed);
    CHECK(room.replica1.connection->closeReason() == CloseReason::ProtocolError);
}

void stopBarrierAndPrepareRejection()
{
    Fixture fixture;
    BasicRoom room = setupPrepared(fixture, true);
    (void)drain(*room.host.connection);
    (void)drain(*room.replica0.connection);
    (void)drain(*room.replica1.connection);
    CHECK(fixture.rooms.schedule(kRoom, makeScheduled(room.epoch, room.playbackId, 500'000)).ok());
    (void)drain(*room.host.connection);
    (void)drain(*room.replica0.connection);
    (void)drain(*room.replica1.connection);

    CHECK(feedMessage(*room.host.connection,
                      makeCommand(room.epoch, room.playbackId, room.host.token, 2, 2,
                                  CommandType::Stop)));
    const HostCommandResult* result = findMessage<HostCommandResult>(drain(*room.host.connection));
    CHECK(result != nullptr);
    CHECK(result != nullptr && result->result == CommitResult::Committed);
    CHECK(findMessage<ControlEvent>(drain(*room.replica0.connection)) != nullptr);
    CHECK(findMessage<ControlEvent>(drain(*room.replica1.connection)) != nullptr);
    CHECK(fixture.rooms.snapshot(kRoom).phase == Phase::Stopping);

    CHECK(feedMessage(*room.replica0.connection,
                      makeStopped(room.epoch, room.playbackId, 0, room.replica0.token)));
    CHECK(fixture.rooms.snapshot(kRoom).phase == Phase::Stopping);
    CHECK(countMessages<RoomSnapshot>(drain(*room.host.connection)) == 0);

    const RoomStatus rejected =
        fixture.rooms.prepare(kRoom, makePrepare(room.epoch, room.playbackId + 1));
    CHECK(rejected.code == RoomError::InvalidPhase);
    CHECK(fixture.rooms.metrics().prepareRejected == 1);

    CHECK(feedMessage(*room.replica1.connection,
                      makeStopped(room.epoch, room.playbackId, 1, room.replica1.token)));
    CHECK(fixture.rooms.snapshot(kRoom).phase == Phase::Idle);
    CHECK(fixture.rooms.metrics().stoppedAccepted == 2);

    const RoomSnapshot* hostSnapshot = findMessage<RoomSnapshot>(drain(*room.host.connection));
    CHECK(hostSnapshot != nullptr);
    CHECK(hostSnapshot != nullptr && hostSnapshot->phase == Phase::Idle);
    CHECK(findMessage<RoomSnapshot>(drain(*room.replica0.connection)) != nullptr);
    CHECK(findMessage<RoomSnapshot>(drain(*room.replica1.connection)) != nullptr);
}

void stopBarrierTimeout()
{
    Fixture fixture;
    BasicRoom room = setupPrepared(fixture, true);
    (void)drain(*room.host.connection);
    (void)drain(*room.replica0.connection);
    (void)drain(*room.replica1.connection);
    CHECK(fixture.rooms.schedule(kRoom, makeScheduled(room.epoch, room.playbackId, 500'000)).ok());
    (void)drain(*room.host.connection);
    (void)drain(*room.replica0.connection);
    (void)drain(*room.replica1.connection);

    fixture.now = 10'000;
    CHECK(feedMessage(*room.host.connection,
                      makeCommand(room.epoch, room.playbackId, room.host.token, 3, 3,
                                  CommandType::Stop)));
    (void)drain(*room.host.connection);
    (void)drain(*room.replica0.connection);
    (void)drain(*room.replica1.connection);

    fixture.now = 10'000 + kDefaultStopBarrierTimeoutUs;
    fixture.service.tick(fixture.now);

    CHECK(fixture.rooms.snapshot(kRoom).phase == Phase::Idle);
    CHECK(fixture.rooms.metrics().stopAborts == 1);
    const RoomSnapshot* hostSnapshot = findMessage<RoomSnapshot>(drain(*room.host.connection));
    CHECK(hostSnapshot != nullptr);
    CHECK(hostSnapshot != nullptr && hostSnapshot->phase == Phase::Idle);
    CHECK(findMessage<RoomSnapshot>(drain(*room.replica0.connection)) != nullptr);
}

void resyncReturnsLatestSnapshot()
{
    Fixture fixture;
    BasicRoom room = setupPrepared(fixture, false);
    CHECK(feedMessage(*room.replica0.connection,
                      makeReady(room.epoch, room.playbackId, 0, room.replica0.token)));
    (void)drain(*room.host.connection);
    (void)drain(*room.replica0.connection);
    (void)drain(*room.replica1.connection);

    ResyncRequest request;
    request.auth = AuthBlock{kRoom, Role::Replica, 0, room.replica0.token};
    request.epoch = room.epoch;
    request.lastControlRev = 0;
    CHECK(feedMessage(*room.replica0.connection, request));

    const RoomSnapshot* snapshot = findMessage<RoomSnapshot>(drain(*room.replica0.connection));
    CHECK(snapshot != nullptr);
    CHECK(snapshot != nullptr && snapshot->phase == Phase::Preparing);
    CHECK(snapshot != nullptr && snapshot->readyMask == 0x01);
    CHECK(fixture.rooms.metrics().resyncs == 1);
    CHECK(countMessages<RoomSnapshot>(drain(*room.replica1.connection)) == 0);
}

void preparingLateJoin()
{
    Fixture fixture;
    Joined host = joinSession(fixture, 1, Role::Host, "host");
    Joined replica0 = joinSession(fixture, 2, Role::Replica, "replica-0");
    const Epoch epoch = fixture.rooms.epoch(kRoom);
    const PlaybackId playbackId = 1;
    CHECK(fixture.rooms.prepare(kRoom, makePrepare(epoch, playbackId)).ok());
    CHECK(feedMessage(*replica0.connection,
                      makeReady(epoch, playbackId, 0, replica0.token)));
    (void)drain(*host.connection);
    (void)drain(*replica0.connection);

    Joined replica1 = joinSession(fixture, 3, Role::Replica, "replica-1");
    CHECK(replica1.connection != nullptr);
    if (replica1.connection == nullptr) {
        return;
    }

    const std::vector<Message> existing = drain(*replica0.connection);
    const Prepare* updated = findMessage<Prepare>(existing);
    CHECK(updated != nullptr);
    CHECK(updated != nullptr && updated->expectedMask == 0x03);
    CHECK(findMessage<AllReady>(existing) == nullptr);

    const std::vector<Message> hostMessages = drain(*host.connection);
    const Prepare* hostPrepare = findMessage<Prepare>(hostMessages);
    CHECK(hostPrepare != nullptr && hostPrepare->expectedMask == 0x03);

    CHECK(replica1.snapshot.expectedMask == 0x03);
    CHECK(replica1.snapshot.readyMask == 0x01);

    const Message prepareMessage = popOrEmpty(*replica1.connection);
    const Prepare* latePrepare = std::get_if<Prepare>(&prepareMessage);
    CHECK(latePrepare != nullptr);
    CHECK(latePrepare != nullptr && latePrepare->expectedMask == 0x03);

    CHECK(feedMessage(*replica1.connection,
                      makeReady(epoch, playbackId, 1, replica1.token)));
    const std::vector<Message> hostReady = drain(*host.connection);
    const AllReady* allReady = findMessage<AllReady>(hostReady);
    CHECK(allReady != nullptr);
    CHECK(allReady != nullptr && allReady->readyMask == 0x03);
    CHECK(fixture.rooms.metrics().allReadyBroadcasts == 2);
}

void readyWrongHashIsRejected()
{
    Fixture fixture;
    BasicRoom room = setupPrepared(fixture, false);
    (void)drain(*room.host.connection);
    (void)drain(*room.replica0.connection);
    (void)drain(*room.replica1.connection);

    CHECK(feedMessage(*room.replica0.connection,
                      makeReady(room.epoch, room.playbackId, 0, room.replica0.token,
                                std::string(64, 'b'))));
    const std::vector<Message> messages = drain(*room.replica0.connection);
    const ErrorReply* error = findMessage<ErrorReply>(messages);
    CHECK(error != nullptr);
    CHECK(error != nullptr && error->code == ErrorCode::Conflict);
    CHECK(countMessages<AllReady>(messages) == 0);
    CHECK(room.replica0.connection->state() == ConnectionState::Open);
    CHECK(fixture.rooms.metrics().readyRejected == 1);
    CHECK(fixture.rooms.snapshot(kRoom).readyMask == 0);
}

Ready makeHostReady(Epoch epoch, PlaybackId playbackId, Token token)
{
    Ready ready = makeReady(epoch, playbackId, 0, token);
    ready.auth.role = Role::Host;
    return ready;
}

// 灯光一致性：Prepare 广播带 lightingHash；分播/Host 灯光不一致时拒绝 Ready。
void readyLightingHashIsRejected()
{
    Fixture fixture;
    Joined host = joinSession(fixture, 1, Role::Host, "host");
    Joined replica0 = joinSession(fixture, 2, Role::Replica, "replica-0");
    const Epoch epoch = fixture.rooms.epoch(kRoom);
    const std::string lightingA(64, 'c');
    const std::string lightingB(64, 'd');

    CHECK(fixture.rooms.prepare(kRoom, makePrepare(epoch, 1, 0, lightingA, "lg-a")).ok());
    CHECK(fixture.rooms.snapshot(kRoom).expectedMask == 0x01);

    const std::vector<Message> prepareBroadcasts = drain(*host.connection);
    const Prepare* broadcast = findMessage<Prepare>(prepareBroadcasts);
    CHECK(broadcast != nullptr && broadcast->lightingHash == lightingA);
    CHECK(broadcast != nullptr && broadcast->lightingId == "lg-a");
    (void)drain(*replica0.connection);

    // 分播灯光不一致 → 拒绝并返回 Conflict，屏障不变。
    CHECK(feedMessage(*replica0.connection,
                      makeReady(epoch, 1, 0, replica0.token, kHash, lightingB)));
    const std::vector<Message> messages = drain(*replica0.connection);
    const ErrorReply* error = findMessage<ErrorReply>(messages);
    CHECK(error != nullptr && error->code == ErrorCode::Conflict);
    CHECK(fixture.rooms.snapshot(kRoom).readyMask == 0);
    CHECK(fixture.rooms.metrics().readyRejected == 1);

    // 分播灯光标识不一致 → 同样拒绝。
    CHECK(feedMessage(*replica0.connection,
                      makeReady(epoch, 1, 0, replica0.token, kHash, lightingA, "lg-b")));
    const std::vector<Message> idMessages = drain(*replica0.connection);
    CHECK(findMessage<ErrorReply>(idMessages) != nullptr);
    CHECK(fixture.rooms.snapshot(kRoom).readyMask == 0);

    // Host 灯光不一致 → 不置 hostReady，房间保持 Preparing。
    Ready hostReady = makeHostReady(epoch, 1, host.token);
    hostReady.lightingHash = lightingB;
    CHECK(feedMessage(*host.connection, hostReady));
    CHECK(fixture.rooms.snapshot(kRoom).phase == Phase::Preparing);

    // 与 Prepare 一致后正常 Ready。
    CHECK(feedMessage(*replica0.connection,
                      makeReady(epoch, 1, 0, replica0.token, kHash, lightingA, "lg-a")));
    CHECK(fixture.rooms.snapshot(kRoom).readyMask == 0x01);
}

// 绑定表解析：Prepare 未显式指定灯光时按素材解析；显式 id 优先。
void lightingBindingResolvedIntoPrepare()
{
    const std::string lightingHash(64, 'b');

    {
        Fixture fixture;
        lighting::LightingBindingStore bindings;
        CHECK(bindings.upsert(lighting::LightingBinding{
            "cue-1", "material-1", kHash, "lg-1", lightingHash, 0,
            lighting::MediaKind::Video, 3000}));
        fixture.rooms.attachLightingBindings(bindings);

        Joined host = joinSession(fixture, 1, Role::Host, "host");
        Joined replica0 = joinSession(fixture, 2, Role::Replica, "replica-0");
        const Epoch epoch = fixture.rooms.epoch(kRoom);

        CHECK(fixture.rooms.prepare(kRoom, makePrepare(epoch, 1)).ok());
        const std::vector<Message> hostMessages = drain(*host.connection);
        const Prepare* resolved = findMessage<Prepare>(hostMessages);
        CHECK(resolved != nullptr && resolved->lightingId == "lg-1");
        CHECK(resolved != nullptr && resolved->lightingHash == lightingHash);
        (void)drain(*replica0.connection);
    }

    // 显式 lightingId 覆盖绑定表。
    {
        Fixture fixture;
        lighting::LightingBindingStore bindings;
        CHECK(bindings.upsert(lighting::LightingBinding{
            "cue-1", "material-1", kHash, "lg-1", lightingHash, 0,
            lighting::MediaKind::Video, 3000}));
        fixture.rooms.attachLightingBindings(bindings);

        Joined host = joinSession(fixture, 1, Role::Host, "host");
        const Epoch epoch = fixture.rooms.epoch(kRoom);

        CHECK(fixture.rooms.prepare(kRoom,
                                    makePrepare(epoch, 1, 0, lightingHash, "lg-explicit"))
                  .ok());
        const std::vector<Message> explicitMessages = drain(*host.connection);
        const Prepare* explicitPrepare = findMessage<Prepare>(explicitMessages);
        CHECK(explicitPrepare != nullptr && explicitPrepare->lightingId == "lg-explicit");
    }

    // 同一素材在不同 cue 绑定不同灯光：解析歧义时保守跳过。
    {
        Fixture fixture;
        lighting::LightingBindingStore bindings;
        CHECK(bindings.upsert(lighting::LightingBinding{
            "cue-1", "material-1", kHash, "lg-1", lightingHash, 0,
            lighting::MediaKind::Video, 3000}));
        CHECK(bindings.upsert(lighting::LightingBinding{
            "cue-2", "material-1", kHash, "lg-2", std::string(64, 'd'), 0,
            lighting::MediaKind::Video, 3000}));
        fixture.rooms.attachLightingBindings(bindings);

        Joined host = joinSession(fixture, 1, Role::Host, "host");
        const Epoch epoch = fixture.rooms.epoch(kRoom);

        CHECK(fixture.rooms.prepare(kRoom, makePrepare(epoch, 1)).ok());
        const std::vector<Message> messages = drain(*host.connection);
        const Prepare* ambiguous = findMessage<Prepare>(messages);
        CHECK(ambiguous != nullptr && ambiguous->lightingId.empty());
        CHECK(ambiguous != nullptr && ambiguous->lightingHash.empty());
    }
}

// 房间级灯光输出配置与 RoomState 解耦：加入成功即下发，变更时向已绑定成员重发。
void lightingAssetMissingBlocksPrepare()
{
    const std::string root = tempFilePath("sp_room_lighting_assets");
    const std::string source = tempFilePath("sp_room_lighting_source.artrec");
    writeBinaryFile(source, minimalArtRec());
    removeFileIfExists(root + "/index.json");

    lighting::LightingAssetStore assets(root);
    std::string detail;
    CHECK(assets.load(&detail));
    const lighting::LightingImportResult imported = assets.importFile(source);
    CHECK(imported.ok);

    Fixture fixture;
    fixture.rooms.attachLightingAssets(assets);
    Joined host = joinSession(fixture, 1, Role::Host, "host");
    const Epoch epoch = fixture.rooms.epoch(kRoom);

    Prepare prepare = makePrepare(epoch, 1);
    prepare.lightingId = "lg-missing";
    prepare.lightingHash = std::string(64, 'a');
    CHECK(fixture.rooms.prepare(kRoom, prepare).code == RoomError::LightingNotFound);

    prepare.lightingId = imported.asset.lightingId;
    CHECK(fixture.rooms.prepare(kRoom, prepare).code == RoomError::LightingMismatch);

    // 索引存在但文件被删除：同样视为缺失。
    removeFileIfExists(assets.pathFor(imported.asset.lightingId));
    prepare.lightingHash = imported.asset.sha256;
    CHECK(fixture.rooms.prepare(kRoom, prepare).code == RoomError::LightingNotFound);

    const lighting::LightingImportResult restored = assets.importFile(source);
    CHECK(restored.ok);
    CHECK(restored.asset.lightingId == imported.asset.lightingId);
    CHECK(fixture.rooms.prepare(kRoom, prepare).ok());

    removeFileIfExists(assets.pathFor(imported.asset.lightingId));
    removeFileIfExists(root + "/index.json");
    removeFileIfExists(source);
}

// 视频绑定要求素材与灯光帧率一致；纯音频绑定不校验帧率。
void lightingBindingFrameRateConstraint()
{
    const std::string root = tempFilePath("sp_room_lighting_fps");
    const std::string source = tempFilePath("sp_room_lighting_fps.artrec");
    writeBinaryFile(source, minimalArtRec());
    removeFileIfExists(root + "/index.json");

    lighting::LightingAssetStore assets(root);
    std::string detail;
    CHECK(assets.load(&detail));
    const lighting::LightingImportResult imported = assets.importFile(source);
    CHECK(imported.ok);

    lighting::LightingBindingStore bindings;
    bindings.attachAssets(assets);

    // 视频帧率不一致：绑定接口直接拒绝，并给出明确原因。
    lighting::LightingBinding video{"cue-1", "material-1", "", imported.asset.lightingId,
                                    imported.asset.sha256, 0, lighting::MediaKind::Video, 2500};
    CHECK(!bindings.upsert(video, &detail));
    CHECK(detail.find("frame rate mismatch") != std::string::npos);

    // 帧率一致才允许绑定。
    video.mediaFrameRateX100 = imported.asset.frameRateX100;
    CHECK(bindings.upsert(video, &detail));

    // 纯音频：不校验帧率（0 也允许）。
    lighting::LightingBinding audio{"cue-2", "material-1", "", imported.asset.lightingId,
                                    imported.asset.sha256, 0, lighting::MediaKind::Audio, 0};
    CHECK(bindings.upsert(audio, &detail));

    // Prepare 兜底：未经绑定校验写入的条目，Prepare 仍会拒绝视频帧率不一致。
    lighting::LightingBindingStore fallback;
    CHECK(fallback.upsert(video, &detail));
    video.mediaFrameRateX100 = 2500;
    CHECK(fallback.upsert(video, &detail));  // 未接入资产仓库，绑定处无法比对

    Fixture fixture;
    fixture.rooms.attachLightingBindings(fallback);
    fixture.rooms.attachLightingAssets(assets);
    Joined host = joinSession(fixture, 1, Role::Host, "host");
    const Epoch epoch = fixture.rooms.epoch(kRoom);
    const RoomStatus rejected = fixture.rooms.prepare(kRoom, makePrepare(epoch, 1));
    CHECK(rejected.code == RoomError::LightingMismatch);
    CHECK(rejected.detail.find("帧率不一致") != std::string::npos);
    (void)host;

    removeFileIfExists(assets.pathFor(imported.asset.lightingId));
    removeFileIfExists(root + "/index.json");
    removeFileIfExists(source);
}

// 纯音频素材可以绑定灯光并随播放位置解析进 Prepare。
void audioBindingResolvesIntoPrepare()
{
    const std::string root = tempFilePath("sp_room_audio_lighting");
    const std::string source = tempFilePath("sp_room_audio_lighting.artrec");
    writeBinaryFile(source, minimalArtRec());
    removeFileIfExists(root + "/index.json");

    lighting::LightingAssetStore assets(root);
    std::string detail;
    CHECK(assets.load(&detail));
    const lighting::LightingImportResult imported = assets.importFile(source);
    CHECK(imported.ok);

    lighting::LightingBindingStore bindings;
    bindings.attachAssets(assets);
    lighting::LightingBinding audio{"cue-audio", "material-1", "", imported.asset.lightingId,
                                    imported.asset.sha256, 0, lighting::MediaKind::Audio, 0};
    CHECK(bindings.upsert(audio, &detail));

    Fixture fixture;
    fixture.rooms.attachLightingBindings(bindings);
    fixture.rooms.attachLightingAssets(assets);
    Joined host = joinSession(fixture, 1, Role::Host, "host");
    const Epoch epoch = fixture.rooms.epoch(kRoom);

    CHECK(fixture.rooms.prepare(kRoom, makePrepare(epoch, 1)).ok());
    const std::vector<Message> messages = drain(*host.connection);
    const Prepare* resolved = findMessage<Prepare>(messages);
    CHECK(resolved != nullptr && resolved->lightingId == imported.asset.lightingId);
    CHECK(resolved != nullptr && resolved->lightingHash == imported.asset.sha256);

    removeFileIfExists(assets.pathFor(imported.asset.lightingId));
    removeFileIfExists(root + "/index.json");
    removeFileIfExists(source);
}

// 房间级灯光输出配置与 RoomState 解耦：加入成功即下发，变更时向已绑定成员重发。
void lightingConfigDelivered()
{
    Fixture fixture;
    Joined host = joinSession(fixture, 1, Role::Host, "host");

    LightingConfig config;
    config.epoch = 1;
    config.defaultPort = 6454;
    config.allowLocalOverride = true;
    config.targets.push_back(LightingTarget{"192.168.1.10", 6454});

    // 配置变更 → 立即重发给已绑定成员。
    fixture.rooms.setLightingConfig(kRoom, config);
    const std::vector<Message> hostMessages = drain(*host.connection);
    const LightingConfig* hostConfig = findMessage<LightingConfig>(hostMessages);
    CHECK(hostConfig != nullptr && hostConfig->targets.size() == 1);

    // 后续加入的分播在绑定成功时收到当前配置。
    Joined replica0 = joinSession(fixture, 2, Role::Replica, "replica-0");
    const std::vector<Message> replicaMessages = drain(*replica0.connection);
    const LightingConfig* replicaConfig = findMessage<LightingConfig>(replicaMessages);
    CHECK(replicaConfig != nullptr && replicaConfig->defaultPort == 6454);

    // 再次变更 → 重发给 Host 与分播。
    config.epoch = 2;
    config.targets.push_back(LightingTarget{"10.0.0.2", 6455});
    fixture.rooms.setLightingConfig(kRoom, config);
    const std::vector<Message> hostUpdates = drain(*host.connection);
    const LightingConfig* hostUpdate = findMessage<LightingConfig>(hostUpdates);
    CHECK(hostUpdate != nullptr && hostUpdate->targets.size() == 2);
    const std::vector<Message> replicaUpdates = drain(*replica0.connection);
    const LightingConfig* replicaUpdate = findMessage<LightingConfig>(replicaUpdates);
    CHECK(replicaUpdate != nullptr && replicaUpdate->targets.size() == 2);

    // 清除：epoch=0 只作进程内 API，线上下发自增版本的空目标配置。
    LightingConfig clearRequest;
    clearRequest.epoch = 0;
    fixture.rooms.setLightingConfig(kRoom, clearRequest);
    const std::vector<Message> clearedMessages = drain(*host.connection);
    const LightingConfig* clearedConfig = findMessage<LightingConfig>(clearedMessages);
    CHECK(clearedConfig != nullptr);
    CHECK(clearedConfig != nullptr && clearedConfig->epoch == 3);
    CHECK(clearedConfig != nullptr && clearedConfig->targets.empty());
    CHECK(fixture.rooms.lightingConfigs().count(kRoom) == 1);
}

// 房间配置持久化到 <data_root>/lighting/room-config.json，重启后仍然生效。
void lightingConfigPersistsAcrossRestart()
{
    const std::string root = tempFilePath("sp_room_lighting_config");
    const std::string path = root + "/room-config.json";
    std::remove(path.c_str());

    LightingConfig config;
    config.epoch = 7;
    config.defaultPort = 6454;
    config.allowLocalOverride = true;
    config.targets.push_back(LightingTarget{"192.168.1.20", 6454});
    {
        Fixture fixture;
        CHECK(fixture.rooms.loadLightingConfigs(path));
        fixture.rooms.setLightingConfig(kRoom, config);
    }

    {
        Fixture fixture;
        CHECK(fixture.rooms.loadLightingConfigs(path));
        const auto found = fixture.rooms.lightingConfigs().find(kRoom);
        CHECK(found != fixture.rooms.lightingConfigs().end());
        CHECK(found != fixture.rooms.lightingConfigs().end() && found->second.epoch == 7);
        CHECK(found != fixture.rooms.lightingConfigs().end() &&
              found->second.targets.size() == 1);

        LightingConfig clearRequest;  // epoch=0：仅进程内 API
        fixture.rooms.setLightingConfig(kRoom, clearRequest);
        const auto cleared = fixture.rooms.lightingConfigs().find(kRoom);
        CHECK(cleared != fixture.rooms.lightingConfigs().end());
        CHECK(cleared != fixture.rooms.lightingConfigs().end() &&
              cleared->second.epoch == 8);
        CHECK(cleared != fixture.rooms.lightingConfigs().end() &&
              cleared->second.targets.empty());
    }

    {
        Fixture fixture;
        CHECK(fixture.rooms.loadLightingConfigs(path));
        const auto found = fixture.rooms.lightingConfigs().find(kRoom);
        CHECK(found != fixture.rooms.lightingConfigs().end());
        CHECK(found != fixture.rooms.lightingConfigs().end() && found->second.epoch == 8);
        CHECK(found != fixture.rooms.lightingConfigs().end() &&
              found->second.targets.empty());
    }
}

// Follow：分播 10s 内不回报 Ready 直接踢出房间，避免解码卡死阻塞统一起播。
void followReplicaPrepareTimeoutKicks()
{
    Fixture fixture;
    Joined host = joinSession(fixture, 1, Role::Host, "host");
    Joined replica0 = joinSession(fixture, 2, Role::Replica, "replica-0");
    Joined replica1 = joinSession(fixture, 3, Role::Replica, "replica-1");
    const Epoch epoch = fixture.rooms.epoch(kRoom);

    Prepare prepare = makePrepare(epoch, 1);
    prepare.syncStrictness = 0;
    CHECK(fixture.rooms.prepare(kRoom, prepare).ok());
    CHECK(fixture.rooms.snapshot(kRoom).expectedMask == 0x03);

    (void)drain(*host.connection);
    (void)drain(*replica0.connection);
    (void)drain(*replica1.connection);

    CHECK(feedMessage(*host.connection, makeHostReady(epoch, 1, host.token)));
    CHECK(feedMessage(*replica0.connection, makeReady(epoch, 1, 0, replica0.token)));
    CHECK(fixture.rooms.snapshot(kRoom).phase == Phase::Preparing);

    // 差 1µs 到 10s：不踢人。
    fixture.now = 10'000'999;
    fixture.service.tick(fixture.now);
    CHECK(replica1.connection->state() == ConnectionState::Open);
    CHECK(fixture.rooms.snapshot(kRoom).phase == Phase::Preparing);

    // 到 10s：踢出 replica1（连接关闭），屏障收缩后自动起播。
    fixture.now = 10'001'000;
    fixture.service.tick(fixture.now);
    CHECK(replica1.connection->state() == ConnectionState::Closed);
    CHECK(fixture.rooms.metrics().prepareTimeouts == 1);
    CHECK(fixture.rooms.snapshot(kRoom).expectedMask == 0x01);
    CHECK(fixture.rooms.snapshot(kRoom).phase == Phase::Scheduled);
    CHECK(findMessage<Scheduled>(drain(*host.connection)) != nullptr);
    CHECK(findMessage<Scheduled>(drain(*replica0.connection)) != nullptr);
}

// Follow 自动播放：30s 静默等待窗口内房间保持 Idle（分播可加入），到期才提交 Prepare。
void followAutoPlayWaitsBeforePrepare()
{
    Fixture fixture;
    Joined host = joinSession(fixture, 1, Role::Host, "host");
    const Epoch epoch = fixture.rooms.epoch(kRoom);

    Prepare prepare = makePrepare(epoch, 1);
    prepare.syncStrictness = 0;
    CHECK(fixture.rooms.prepareFollowAutoPlay(kRoom, prepare).ok());
    CHECK(fixture.rooms.snapshot(kRoom).phase == Phase::Idle);

    // 静默窗口内分播加入仍被接受。
    Joined replica = joinSession(fixture, 2, Role::Replica, "replica-0");
    CHECK(fixture.rooms.snapshot(kRoom).phase == Phase::Idle);

    // 29.999s：尚未加载素材，Host 收不到 Prepare。
    fixture.now = 30'000'999;
    fixture.rooms.onTick(fixture.now);
    CHECK(fixture.rooms.snapshot(kRoom).phase == Phase::Idle);
    CHECK(findMessage<Prepare>(drain(*host.connection)) == nullptr);

    // 30s：提交 Prepare，窗口内加入的分播被纳入 expectedMask。
    fixture.now = 30'001'000;
    fixture.rooms.onTick(fixture.now);
    CHECK(fixture.rooms.snapshot(kRoom).phase == Phase::Preparing);
    CHECK(fixture.rooms.snapshot(kRoom).expectedMask == 0x01);
    CHECK(findMessage<Prepare>(drain(*host.connection)) != nullptr);
    CHECK(findMessage<Prepare>(drain(*replica.connection)) != nullptr);
}

// 上一个/下一个切换：只加载不起播，Ready 收齐后停在 Preparing；显式 startLoaded 才起播。
void followLoadOnlyWaitsForExplicitStart()
{
    Fixture fixture;
    Joined host = joinSession(fixture, 1, Role::Host, "host");
    Joined replica0 = joinSession(fixture, 2, Role::Replica, "replica-0");
    const Epoch epoch = fixture.rooms.epoch(kRoom);

    Prepare prepare = makePrepare(epoch, 1);
    prepare.syncStrictness = 0;
    CHECK(fixture.rooms.prepareLoadOnly(kRoom, prepare).ok());
    (void)drain(*host.connection);
    (void)drain(*replica0.connection);

    CHECK(feedMessage(*host.connection, makeHostReady(epoch, 1, host.token)));
    CHECK(feedMessage(*replica0.connection, makeReady(epoch, 1, 0, replica0.token)));
    fixture.rooms.onTick(fixture.now);

    // 只加载：不自动 Scheduled，房间停在 Preparing（各端显示新素材首帧）。
    CHECK(fixture.rooms.snapshot(kRoom).phase == Phase::Preparing);
    CHECK(findMessage<Scheduled>(drain(*host.connection)) == nullptr);
    CHECK(findMessage<Scheduled>(drain(*replica0.connection)) == nullptr);
    CHECK(fixture.rooms.metrics().loadOnlyPrepares == 1);

    // 显式起播。
    CHECK(fixture.rooms.startLoaded(kRoom).ok());
    CHECK(fixture.rooms.snapshot(kRoom).phase == Phase::Scheduled);
    CHECK(findMessage<Scheduled>(drain(*host.connection)) != nullptr);
    CHECK(findMessage<Scheduled>(drain(*replica0.connection)) != nullptr);

    // 起播后标记清除，重复起播被拒绝。
    CHECK(!fixture.rooms.startLoaded(kRoom).ok());
}

} // namespace

int main()
{
    roomLazyLoadAndEpoch();
    downlinkRequiresBinding();
    prepareAndReadyBarrier();
    scheduleRequiresBarrier();
    hostCommandAndControlBroadcast();
    timecodeForwardingAndDedup();
    stopBarrierAndPrepareRejection();
    stopBarrierTimeout();
    resyncReturnsLatestSnapshot();
    preparingLateJoin();
    readyWrongHashIsRejected();
    readyLightingHashIsRejected();
    lightingBindingResolvedIntoPrepare();
    lightingBindingFrameRateConstraint();
    audioBindingResolvesIntoPrepare();
    lightingAssetMissingBlocksPrepare();
    lightingConfigDelivered();
    lightingConfigPersistsAcrossRestart();
    followReplicaPrepareTimeoutKicks();
    followAutoPlayWaitsBeforePrepare();
    followLoadOnlyWaitsForExplicitStart();

    if (g_failures == 0) {
        std::printf("room playback tests passed\n");
        return 0;
    }
    std::printf("room playback tests failed: %d\n", g_failures);
    return 1;
}
