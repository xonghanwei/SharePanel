#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "syncplayer/protocol/MessageValidator.h"
#include "syncplayer/protocol/WireCodec.h"
#include "syncplayer/protocol/WireTypes.h"
#include "syncplayer/transport/FrameTap.h"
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
    protocol::Guid sessionId{};
    // 房内槽位：由管家分配，仅用于容量计数与展示。
    std::uint8_t slot = protocol::kUnassignedSlot;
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
                      const protocol::Guid& sessionId,
                      std::uint8_t slot = protocol::kUnassignedSlot);
    void clearIdentity();
    bool authenticated() const noexcept { return identity_.authenticated; }
    const ConnectionIdentity& identity() const noexcept { return identity_; }

    void close(CloseReason reason);
    ConnectionState state() const noexcept { return state_; }
    CloseReason closeReason() const noexcept { return closeReason_; }
    // 对端最近一帧的协议次版本：用于按 minor 做特性/能力协商。
    std::uint8_t peerVersionMinor() const noexcept { return peerVersionMinor_; }

    std::uint64_t connectionId() const noexcept { return connectionId_; }
    std::uint64_t generation() const noexcept { return generation_; }
    // 对端地址（连接建立时由监听端写入）：局域网内用于识别同一设备的旧连接。
    void setPeerAddress(std::string address) { peerAddress_ = std::move(address); }
    const std::string& peerAddress() const noexcept { return peerAddress_; }
    // v5.8：连接身份 GUID（连接建立时生成，连接存续期不变）。
    const protocol::Guid& connectionGuid() const noexcept { return connectionGuid_; }
    // 旁路观察：只读，不影响既有解码与分发；传 nullptr 即完全关闭。
    void setFrameTap(IFrameTap* tap) noexcept { frameTap_ = tap; }
    const OutboundQueue& outbound() const noexcept { return outbound_; }
    const ConnectionMetrics& metrics() const noexcept { return metrics_; }

private:
    void dispatchFrames();
    void protocolError(const char* detail);
    SendStatus handleEnqueue(EnqueueStatus status);

    std::uint64_t connectionId_ = 0;
    std::uint64_t generation_ = 0;
    // v5.8：连接建立时一次性生成，连接关闭即失效。
    protocol::Guid connectionGuid_ = protocol::newGuid();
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
    std::uint8_t peerVersionMinor_ = 0;
    std::string peerAddress_;
    IFrameTap* frameTap_ = nullptr;
};

} // namespace syncplayer::transport
