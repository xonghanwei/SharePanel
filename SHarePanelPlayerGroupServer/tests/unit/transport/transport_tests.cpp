#include <cstdint>
#include <cstdio>
#include <string>
#include <variant>
#include <vector>

#include "syncplayer/protocol/WireCodec.h"
#include "syncplayer/transport/Connection.h"
#include "syncplayer/transport/OutboundQueue.h"

using namespace syncplayer;
using namespace syncplayer::protocol;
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

std::vector<std::uint8_t> encodeOrFail(const Message& message)
{
    std::vector<std::uint8_t> bytes;
    CHECK(encodeMessage(message, bytes).ok());
    return bytes;
}

JoinRequest makeJoin()
{
    JoinRequest request;
    request.roomId = 1;
    request.role = Role::Replica;
    request.sessionId = kUnassignedSessionId;
    request.mac = "mac";
    request.name = "name";
    return request;
}

Ready makeReady()
{
    Ready ready;
    ready.auth = AuthBlock{1, Role::Replica, 0, 0x1234};
    ready.epoch = 1;
    ready.playbackId = 1;
    ready.materialHash = std::string(64, 'a');
    ready.ready = true;
    return ready;
}

struct Sink : IConnectionSink {
    void onMessage(Connection&, const Message& message) override
    {
        messages.push_back(message);
    }

    void onClosed(Connection& connection, CloseReason reason) override
    {
        closes.push_back(reason);
        closedGeneration = connection.generation();
    }

    void onQueueHighWatermark(Connection&) override { ++highWatermarks; }
    void onQueueRejected(Connection&) override { ++rejections; }

    std::vector<Message> messages;
    std::vector<CloseReason> closes;
    std::uint64_t closedGeneration = 0;
    int highWatermarks = 0;
    int rejections = 0;
};

Message popMessage(Connection& connection)
{
    std::vector<std::uint8_t> frame;
    CHECK(connection.popFrame(frame));
    MessageDecodeResult decoded = decodeMessage(ByteView(frame));
    CHECK(decoded.message.has_value());
    if (!decoded.message.has_value()) {
        return ErrorReply{};
    }
    return *decoded.message;
}

void queueControlLimits()
{
    OutboundQueueConfig config;
    config.maxControlMessages = 2;
    config.maxControlBytes = 1000;
    config.highWatermarkMessages = 2;
    config.highWatermarkBytes = 1000;
    OutboundQueue queue(config);

    CHECK(queue.enqueueControl({1}) == EnqueueStatus::Queued);
    CHECK(queue.enqueueControl({2}) == EnqueueStatus::Queued);
    CHECK(queue.aboveHighWatermark());
    CHECK(queue.enqueueControl({3}) == EnqueueStatus::Full);
    CHECK(queue.stats().fullRejects == 1);
    CHECK(queue.stats().controlMessages == 2);

    std::vector<std::uint8_t> frame;
    CHECK(queue.pop(frame));
    CHECK(frame == std::vector<std::uint8_t>{1});
    CHECK(!queue.aboveHighWatermark());
}

void queueByteLimit()
{
    OutboundQueueConfig config;
    config.maxControlMessages = 10;
    config.maxControlBytes = 20;
    config.highWatermarkMessages = 10;
    config.highWatermarkBytes = 20;
    OutboundQueue queue(config);

    CHECK(queue.enqueueControl(std::vector<std::uint8_t>(15, 0)) == EnqueueStatus::Queued);
    CHECK(queue.enqueueControl(std::vector<std::uint8_t>(10, 0)) == EnqueueStatus::Full);
    CHECK(queue.enqueueControl(std::vector<std::uint8_t>(5, 0)) == EnqueueStatus::Queued);
    CHECK(queue.aboveHighWatermark());
}

void queueTimecodeAndPriority()
{
    OutboundQueue queue;
    CHECK(queue.enqueueTimecode(1, 1, {1}) == EnqueueStatus::Queued);
    CHECK(queue.enqueueTimecode(1, 1, {2}) == EnqueueStatus::Replaced);
    CHECK(queue.stats().mergedTimecode == 1);
    CHECK(queue.enqueueControl({9}) == EnqueueStatus::Queued);

    std::vector<std::uint8_t> frame;
    CHECK(queue.pop(frame));
    CHECK(frame == std::vector<std::uint8_t>{9});
    CHECK(queue.pop(frame));
    CHECK(frame == std::vector<std::uint8_t>{2});
    CHECK(!queue.pop(frame));
    CHECK(queue.empty());
}

void queueSnapshotSupersedes()
{
    OutboundQueue queue;
    CHECK(queue.enqueueControl({1}) == EnqueueStatus::Queued);
    CHECK(queue.enqueueTimecode(1, 1, {2}) == EnqueueStatus::Queued);
    CHECK(queue.enqueueSnapshot({7}, true) == EnqueueStatus::Queued);
    CHECK(queue.stats().droppedBySnapshot == 2);

    std::vector<std::uint8_t> frame;
    CHECK(queue.pop(frame));
    CHECK(frame == std::vector<std::uint8_t>{7});
    CHECK(!queue.pop(frame));
}

void connectionHandlesStreamingFrames()
{
    Sink sink;
    Connection connection(1, 7, sink);
    const std::vector<std::uint8_t> first = encodeOrFail(makeJoin());
    const std::vector<std::uint8_t> second = encodeOrFail(makeJoin());

    std::vector<std::uint8_t> combined = first;
    combined.insert(combined.end(), second.begin(), second.end());
    connection.feed(ByteView(combined));
    CHECK(sink.messages.size() == 2);
    CHECK(std::holds_alternative<JoinRequest>(sink.messages[0]));

    const std::vector<std::uint8_t> third = encodeOrFail(makeJoin());
    connection.feed(third.data(), third.size() / 2);
    CHECK(sink.messages.size() == 2);
    connection.feed(third.data() + third.size() / 2, third.size() - third.size() / 2);
    CHECK(sink.messages.size() == 3);
}

void connectionRejectsUnauthenticatedMessage()
{
    Sink sink;
    Connection connection(2, 8, sink);
    const std::vector<std::uint8_t> ready = encodeOrFail(makeReady());
    connection.feed(ByteView(ready));
    CHECK(connection.state() == ConnectionState::Closed);
    CHECK(connection.closeReason() == CloseReason::ProtocolError);
    CHECK(sink.closes.size() == 1);
    CHECK(sink.closedGeneration == 8);

    const Message reply = popMessage(connection);
    const ErrorReply* error = std::get_if<ErrorReply>(&reply);
    CHECK(error != nullptr);
    CHECK(error != nullptr && error->code == ErrorCode::ProtocolError);
}

void connectionRejectsBadMagic()
{
    Sink sink;
    Connection connection(3, 9, sink);
    const std::vector<std::uint8_t> garbage(12, 0);
    connection.feed(ByteView(garbage));
    CHECK(connection.state() == ConnectionState::Closed);
    CHECK(connection.closeReason() == CloseReason::ProtocolError);
    CHECK(sink.closes.size() == 1);

    const Message reply = popMessage(connection);
    CHECK(std::holds_alternative<ErrorReply>(reply));
}

void connectionOverflowClosesSlowConsumer()
{
    ConnectionConfig config;
    config.queue.maxControlMessages = 1;
    config.queue.maxControlBytes = 1024;
    config.maxOverflowStrikes = 2;
    Sink sink;
    Connection connection(4, 10, sink, config);

    const HeartbeatQuery query{1, 0};
    CHECK(connection.send(query) == SendStatus::Sent);
    CHECK(connection.send(query) == SendStatus::Full);

    std::vector<std::uint8_t> frame;
    CHECK(connection.popFrame(frame));
    CHECK(connection.send(query) == SendStatus::Sent);
    CHECK(connection.send(query) == SendStatus::Full);
    CHECK(connection.send(query) == SendStatus::Full);
    CHECK(connection.state() == ConnectionState::Closed);
    CHECK(connection.closeReason() == CloseReason::QueueOverflow);
    CHECK(sink.closes.size() == 1);
    CHECK(sink.rejections == 3);
    CHECK(connection.metrics().overflowRejects == 3);
}

void connectionTimecodeAndSnapshot()
{
    Sink sink;
    Connection connection(5, 11, sink);

    Timecode first;
    first.epoch = 1;
    first.playbackId = 1;
    first.sampleSeq = 1;
    first.hostMonoUs = 10;
    first.positionUs = 100;
    first.playing = true;
    Timecode second = first;
    second.sampleSeq = 2;
    second.positionUs = 200;

    CHECK(connection.sendTimecode(first) == SendStatus::Sent);
    CHECK(connection.sendTimecode(second) == SendStatus::Sent);
    const Message merged = popMessage(connection);
    const Timecode* timecode = std::get_if<Timecode>(&merged);
    CHECK(timecode != nullptr);
    CHECK(timecode != nullptr && timecode->sampleSeq == 2);
    CHECK(timecode != nullptr && timecode->positionUs == 200);
    CHECK(!connection.hasPending());

    CHECK(connection.send(HeartbeatQuery{1, 0}) == SendStatus::Sent);
    RoomSnapshot snapshot;
    snapshot.epoch = 1;
    snapshot.phase = Phase::Idle;
    CHECK(connection.sendSnapshot(snapshot, true) == SendStatus::Sent);
    const Message snapshotMessage = popMessage(connection);
    CHECK(std::holds_alternative<RoomSnapshot>(snapshotMessage));
    CHECK(!connection.hasPending());
}

} // namespace

int main()
{
    queueControlLimits();
    queueByteLimit();
    queueTimecodeAndPriority();
    queueSnapshotSupersedes();
    connectionHandlesStreamingFrames();
    connectionRejectsUnauthenticatedMessage();
    connectionRejectsBadMagic();
    connectionOverflowClosesSlowConsumer();
    connectionTimecodeAndSnapshot();

    if (g_failures == 0) {
        std::printf("transport tests passed\n");
        return 0;
    }
    std::printf("transport tests failed: %d\n", g_failures);
    return 1;
}
