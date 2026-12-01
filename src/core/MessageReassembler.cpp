#include "SharePanel/Core/MessageReassembler.h"

#include <chrono>

namespace sc {
namespace {

std::uint64_t nowUs() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
}

std::uint64_t makeKey(const MessageHeader& header) {
    return (static_cast<std::uint64_t>(header.senderId) << 32) |
           static_cast<std::uint64_t>(header.messageId);
}

} // namespace

MessageReassembler::MessageReassembler(std::shared_ptr<IProtocolCodec> codec)
    : codec_(std::move(codec)) {}

Result<Message> MessageReassembler::addFragment(const Message& fragment) {
    if (!codec_) {
        return {ErrorCode::InternalError, {}};
    }

    const std::uint64_t key = makeKey(fragment.header);
    Context& context = contexts_[key];
    context.updatedUs = nowUs();
    context.fragmentCount = fragment.header.fragmentCount;

    if (context.expectedSize == 0) {
        context.expectedSize = sizeof(MessageHeader) + fragment.header.wireLen;
    }
    if (context.expectedSize == 0) {
        return {ErrorCode::InvalidPayload, {}};
    }

    const std::size_t offset = fragment.header.fragmentOffset;
    context.chunks[offset] = fragment.wirePayload;

    std::size_t total = 0;
    std::size_t cursor = 0;
    for (const auto& [pieceOffset, chunk] : context.chunks) {
        if (pieceOffset != cursor) {
            return {ErrorCode::Ok, {}};
        }
        cursor += chunk.size();
        total += chunk.size();
    }

    if (total != context.expectedSize) {
        return {ErrorCode::Ok, {}};
    }

    Bytes datagram;
    datagram.reserve(total);
    for (const auto& [_, chunk] : context.chunks) {
        datagram.insert(datagram.end(), chunk.begin(), chunk.end());
    }

    contexts_.erase(key);
    return codec_->decodeFullMessage(datagram);
}

void MessageReassembler::cleanupExpired(std::uint64_t nowUsValue) {
    for (auto it = contexts_.begin(); it != contexts_.end();) {
        if (nowUsValue > it->second.updatedUs && nowUsValue - it->second.updatedUs > 30000) {
            it = contexts_.erase(it);
        } else {
            ++it;
        }
    }
}

} // namespace sc
