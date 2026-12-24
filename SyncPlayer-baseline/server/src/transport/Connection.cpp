#include "syncplayer/transport/Connection.h"

#include <utility>
#include <variant>

namespace syncplayer::transport {
namespace {

using protocol::Message;

bool isHandshake(const Message& message) noexcept
{
    // 退出指令在未认证前就要生效：新实例接管挂起的旧实例时不持有会话。
    return std::holds_alternative<protocol::JoinRequest>(message) ||
        std::holds_alternative<protocol::ResumeRequest>(message) ||
        std::holds_alternative<protocol::ShutdownRequest>(message);
}

} // namespace

const char* closeReasonName(CloseReason reason) noexcept
{
    switch (reason) {
    case CloseReason::None:
        return "None";
    case CloseReason::PeerClosed:
        return "PeerClosed";
    case CloseReason::LocalClose:
        return "LocalClose";
    case CloseReason::ProtocolError:
        return "ProtocolError";
    case CloseReason::QueueOverflow:
        return "QueueOverflow";
    case CloseReason::ReplacedByNewConnection:
        return "ReplacedByNewConnection";
    case CloseReason::HeartbeatTimeout:
        return "HeartbeatTimeout";
    case CloseReason::ServerShutdown:
        return "ServerShutdown";
    }
    return "Unknown";
}

Connection::Connection(std::uint64_t connectionId,
                       std::uint64_t generation,
                       IConnectionSink& sink,
                       ConnectionConfig config)
    : connectionId_(connectionId)
    , generation_(generation)
    , sink_(sink)
    , config_(config)
    , outbound_(config.queue)
{
    if (config_.maxOverflowStrikes == 0) {
        config_.maxOverflowStrikes = 1;
    }
}

Connection::~Connection() = default;

void Connection::feed(protocol::ByteView data)
{
    if (state_ == ConnectionState::Closed) {
        return;
    }
    decoder_.append(data);
    dispatchFrames();
}

void Connection::feed(const std::uint8_t* data, std::size_t size)
{
    if (state_ == ConnectionState::Closed) {
        return;
    }
    decoder_.append(data, size);
    dispatchFrames();
}

void Connection::dispatchFrames()
{
    for (;;) {
        protocol::FrameDecodeResult decoded = decoder_.nextFrame();
        if (decoded.status.needMoreData()) {
            return;
        }
        if (!decoded.status.ok()) {
            protocolError(decoded.status.detail.c_str());
            return;
        }

        protocol::WireStatus headerStatus = protocol::validateFrameHeader(decoded.frame.header);
        if (!headerStatus.ok()) {
            protocolError(headerStatus.detail.c_str());
            return;
        }
        // 记录对端协议次版本（v5.1 起用于逐端音量特性协商）。
        peerVersionMinor_ = decoded.frame.header.versionMinor;

        // 旁路喂给观察者：只读完整帧，不改变下方既有解码/分发路径。
        if (frameTap_ != nullptr) {
            frameTap_->onFrame(connectionId_,
                               identity_,
                               decoded.frame.header,
                               protocol::ByteView(decoded.frame.payload));
        }

        protocol::MessageDecodeResult messageResult = protocol::decodeFramePayload(
            decoded.frame.header, protocol::ByteView(decoded.frame.payload));
        if (!messageResult.status.ok() || !messageResult.message.has_value()) {
            protocolError(messageResult.status.detail.c_str());
            return;
        }

        protocol::WireStatus validation = protocol::validateMessage(*messageResult.message);
        if (!validation.ok()) {
            protocolError(validation.detail.c_str());
            return;
        }

        if (!identity_.authenticated && !isHandshake(*messageResult.message)) {
            protocolError("message requires an authenticated connection");
            return;
        }

        ++metrics_.inboundFrames;
        sink_.onMessage(*this, *messageResult.message);
        // 旧路径处理完毕后再通知观察者，便于比对期望与实际（只读）。
        if (frameTap_ != nullptr) {
            frameTap_->onFrameHandled(connectionId_, decoded.frame.header);
        }
        if (state_ == ConnectionState::Closed) {
            return;
        }
    }
}

void Connection::protocolError(const char* detail)
{
    if (state_ == ConnectionState::Closed) {
        return;
    }
    protocol::ErrorReply reply;
    reply.code = protocol::ErrorCode::ProtocolError;
    reply.retryable = false;
    reply.message = detail == nullptr ? "protocol error" : detail;
    if (reply.message.size() > protocol::kMaxErrorMessageBytes) {
        reply.message.resize(protocol::kMaxErrorMessageBytes);
    }
    (void)send(reply);
    close(CloseReason::ProtocolError);
}

SendStatus Connection::send(const protocol::Message& message)
{
    if (state_ == ConnectionState::Closed) {
        return SendStatus::Closed;
    }
    std::vector<std::uint8_t> frame;
    const protocol::WireStatus status = protocol::encodeMessage(message, frame);
    if (!status.ok()) {
        return SendStatus::EncodeError;
    }
    return handleEnqueue(outbound_.enqueueControl(std::move(frame)));
}

SendStatus Connection::sendSnapshot(const protocol::RoomSnapshot& snapshot,
                                    bool supersedePending)
{
    if (state_ == ConnectionState::Closed) {
        return SendStatus::Closed;
    }
    const protocol::Message message = snapshot;
    std::vector<std::uint8_t> frame;
    const protocol::WireStatus status = protocol::encodeMessage(message, frame);
    if (!status.ok()) {
        return SendStatus::EncodeError;
    }
    return handleEnqueue(outbound_.enqueueSnapshot(std::move(frame), supersedePending));
}

SendStatus Connection::sendTimecode(const protocol::Timecode& timecode)
{
    if (state_ == ConnectionState::Closed) {
        return SendStatus::Closed;
    }
    const protocol::Message message = timecode;
    std::vector<std::uint8_t> frame;
    const protocol::WireStatus status = protocol::encodeMessage(message, frame);
    if (!status.ok()) {
        return SendStatus::EncodeError;
    }
    return handleEnqueue(outbound_.enqueueTimecode(timecode.epoch,
                                                   timecode.playbackId,
                                                   std::move(frame)));
}

SendStatus Connection::handleEnqueue(EnqueueStatus status)
{
    if (status == EnqueueStatus::Full) {
        ++metrics_.overflowRejects;
        sink_.onQueueRejected(*this);
        ++overflowStrikes_;
        if (overflowStrikes_ >= config_.maxOverflowStrikes) {
            close(CloseReason::QueueOverflow);
        }
        return SendStatus::Full;
    }

    if (!highWatermarkSeen_ && outbound_.aboveHighWatermark()) {
        highWatermarkSeen_ = true;
        ++metrics_.highWatermarkEvents;
        sink_.onQueueHighWatermark(*this);
    }
    return SendStatus::Sent;
}

bool Connection::popFrame(std::vector<std::uint8_t>& out)
{
    if (!outbound_.pop(out)) {
        return false;
    }
    ++metrics_.outboundFrames;
    overflowStrikes_ = 0;
    if (highWatermarkSeen_ && !outbound_.aboveHighWatermark()) {
        highWatermarkSeen_ = false;
    }
    return true;
}

void Connection::bindIdentity(protocol::RoomId roomId,
                              protocol::Role role,
                              const protocol::Guid& sessionId,
                              std::uint8_t slot)
{
    identity_.roomId = roomId;
    identity_.role = role;
    identity_.sessionId = sessionId;
    identity_.slot = slot;
    identity_.authenticated = true;
}

void Connection::clearIdentity()
{
    identity_ = ConnectionIdentity{};
}

void Connection::close(CloseReason reason)
{
    if (state_ == ConnectionState::Closed) {
        return;
    }
    state_ = ConnectionState::Closed;
    closeReason_ = reason;
    if (frameTap_ != nullptr) {
        frameTap_->onConnectionClosed(connectionId_);
    }
    sink_.onClosed(*this, reason);
}

} // namespace syncplayer::transport
