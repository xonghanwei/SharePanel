#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "syncplayer/protocol/MessageValidator.h"
#include "syncplayer/protocol/WireCodec.h"
#include "syncplayer/protocol/WireTypes.h"
#include "syncplayer/transport/OutboundQueue.h"

namespace syncplayer::transport {

enum class ConnectionState {
    Open,
    Closing,
    Closed,
};

enum class CloseReason {
    None,
    PeerClosed,
    LocalClose,
    ProtocolError,
    QueueOverflow,
    ReplacedByNewConnection,
    HeartbeatTimeout,
    ServerShutdown,
};

const char* closeReasonName(CloseReason reason) noexcept;

struct ConnectionIdentity {
    protocol::RoomId roomId = 0;
    protocol::Role role = protocol::Role::Replica;
    protocol::SessionId sessionId = 0;
    bool authenticated = false;
};

struct ConnectionConfig {
    OutboundQueueConfig queue;
    std::size_t maxOverflowStrikes = 3;
};

enum class SendStatus {
    Sent,
    Full,
    EncodeError,
    Closed,
};

struct ConnectionMetrics {
    std::uint64_t inboundFrames = 0;
    std::uint64_t outboundFrames = 0;
    std::uint64_t overflowRejects = 0;
    std::uint64_t highWatermarkEvents = 0;
};

class Connection;

class IConnectionSink {
public:
    virtual ~IConnectionSink() = default;

    virtual void onMessage(Connection& connection, const protocol::Message& message) = 0;
    virtual void onClosed(Connection& connection, CloseReason reason) = 0;
    virtual void onQueueHighWatermark(Connection& connection) { (void)connection; }
    virtual void onQueueRejected(Connection& connection) { (void)connection; }
};

// 单条 TCP 连接的协议处理与发送队列；不解析业务会话。
class Connection {
public:
    Connection(std::uint64_t connectionId,
               std::uint64_t generation,
               IConnectionSink& sink,
               ConnectionConfig config = {});
    ~Connection();

    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;

    void feed(protocol::ByteView data);
    void feed(const std::uint8_t* data, std::size_t size);

    SendStatus send(const protocol::Message& message);
    SendStatus sendSnapshot(const protocol::RoomSnapshot& snapshot, bool supersedePending);
    SendStatus sendTimecode(const protocol::Timecode& timecode);

    // 传输层写出：控制优先，时间码最后。
    bool popFrame(std::vector<std::uint8_t>& out);
    bool hasPending() const { return !outbound_.empty(); }

    void bindIdentity(protocol::RoomId roomId,
                      protocol::Role role,
                      protocol::SessionId sessionId);
    void clearIdentity();
    bool authenticated() const noexcept { return identity_.authenticated; }
    const ConnectionIdentity& identity() const noexcept { return identity_; }

    void close(CloseReason reason);
    ConnectionState state() const noexcept { return state_; }
    CloseReason closeReason() const noexcept { return closeReason_; }

    std::uint64_t connectionId() const noexcept { return connectionId_; }
    std::uint64_t generation() const noexcept { return generation_; }
    const OutboundQueue& outbound() const noexcept { return outbound_; }
    const ConnectionMetrics& metrics() const noexcept { return metrics_; }

private:
    void dispatchFrames();
    void protocolError(const char* detail);
    SendStatus handleEnqueue(EnqueueStatus status);

    std::uint64_t connectionId_ = 0;
    std::uint64_t generation_ = 0;
    IConnectionSink& sink_;
    ConnectionConfig config_;
    protocol::FrameDecoder decoder_;
    OutboundQueue outbound_;
    ConnectionIdentity identity_;
    ConnectionState state_ = ConnectionState::Open;
    CloseReason closeReason_ = CloseReason::None;
    ConnectionMetrics metrics_;
    std::size_t overflowStrikes_ = 0;
    bool highWatermarkSeen_ = false;
};

} // namespace syncplayer::transport
