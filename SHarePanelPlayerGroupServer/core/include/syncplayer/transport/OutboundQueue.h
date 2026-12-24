#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <vector>

#include "syncplayer/protocol/WireTypes.h"

namespace syncplayer::transport {

struct OutboundQueueConfig {
    std::size_t maxControlMessages = 256;
    std::size_t maxControlBytes = 1024u * 1024u;
    std::size_t highWatermarkMessages = 192;
    std::size_t highWatermarkBytes = 768u * 1024u;
};

enum class EnqueueStatus {
    Queued,
    Replaced,
    Full,
};

struct OutboundStats {
    std::size_t controlMessages = 0;
    std::size_t controlBytes = 0;
    bool hasTimecode = false;
    std::uint64_t enqueuedControl = 0;
    std::uint64_t enqueuedTimecode = 0;
    std::uint64_t mergedTimecode = 0;
    std::uint64_t droppedBySnapshot = 0;
    std::uint64_t fullRejects = 0;
};

// 每连接发送队列：控制消息有界且不静默丢弃，时间码只保留最新槽位。
class OutboundQueue {
public:
    explicit OutboundQueue(OutboundQueueConfig config = {});

    EnqueueStatus enqueueControl(std::vector<std::uint8_t> frame);
    // supersedePending=true 用于强制快照恢复：清空旧控制与时间码后置顶。
    EnqueueStatus enqueueSnapshot(std::vector<std::uint8_t> frame, bool supersedePending);
    // 同一个 (epoch, playbackId) 只保留最新样本。
    EnqueueStatus enqueueTimecode(protocol::Epoch epoch,
                                  protocol::PlaybackId playbackId,
                                  std::vector<std::uint8_t> frame);

    bool pop(std::vector<std::uint8_t>& out);
    bool empty() const noexcept;
    bool aboveHighWatermark() const noexcept;
    const OutboundStats& stats() const noexcept { return stats_; }

private:
    bool exceedsLimits(std::size_t frameBytes) const noexcept;

    struct TimecodeSlot {
        protocol::Epoch epoch = 0;
        protocol::PlaybackId playbackId = 0;
        std::vector<std::uint8_t> frame;
    };

    OutboundQueueConfig config_;
    std::deque<std::vector<std::uint8_t>> control_;
    std::size_t controlBytes_ = 0;
    TimecodeSlot timecode_;
    bool hasTimecode_ = false;
    OutboundStats stats_;
};

} // namespace syncplayer::transport
