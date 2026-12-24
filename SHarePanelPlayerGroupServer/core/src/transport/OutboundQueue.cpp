#include "syncplayer/transport/OutboundQueue.h"

#include <utility>

namespace syncplayer::transport {

OutboundQueue::OutboundQueue(OutboundQueueConfig config)
    : config_(config)
{
    if (config_.maxControlMessages == 0) {
        config_.maxControlMessages = 1;
    }
    if (config_.maxControlBytes == 0) {
        config_.maxControlBytes = 1;
    }
    if (config_.highWatermarkMessages == 0 ||
        config_.highWatermarkMessages > config_.maxControlMessages) {
        config_.highWatermarkMessages = config_.maxControlMessages;
    }
    if (config_.highWatermarkBytes == 0 ||
        config_.highWatermarkBytes > config_.maxControlBytes) {
        config_.highWatermarkBytes = config_.maxControlBytes;
    }
}

bool OutboundQueue::exceedsLimits(std::size_t frameBytes) const noexcept
{
    if (control_.size() + 1 > config_.maxControlMessages) {
        return true;
    }
    return frameBytes > config_.maxControlBytes ||
        controlBytes_ > config_.maxControlBytes - frameBytes;
}

EnqueueStatus OutboundQueue::enqueueControl(std::vector<std::uint8_t> frame)
{
    if (exceedsLimits(frame.size())) {
        ++stats_.fullRejects;
        return EnqueueStatus::Full;
    }
    controlBytes_ += frame.size();
    control_.push_back(std::move(frame));
    ++stats_.enqueuedControl;
    stats_.controlMessages = control_.size();
    stats_.controlBytes = controlBytes_;
    return EnqueueStatus::Queued;
}

EnqueueStatus OutboundQueue::enqueueSnapshot(std::vector<std::uint8_t> frame,
                                             bool supersedePending)
{
    if (supersedePending) {
        stats_.droppedBySnapshot += control_.size() + (hasTimecode_ ? 1u : 0u);
        control_.clear();
        controlBytes_ = 0;
        timecode_.frame.clear();
        timecode_.epoch = 0;
        timecode_.playbackId = 0;
        hasTimecode_ = false;
        stats_.controlMessages = 0;
        stats_.controlBytes = 0;
        stats_.hasTimecode = false;
    }
    return enqueueControl(std::move(frame));
}

EnqueueStatus OutboundQueue::enqueueTimecode(protocol::Epoch epoch,
                                             protocol::PlaybackId playbackId,
                                             std::vector<std::uint8_t> frame)
{
    if (frame.size() > config_.maxControlBytes) {
        ++stats_.fullRejects;
        return EnqueueStatus::Full;
    }

    const bool hadSlot = hasTimecode_;
    timecode_.epoch = epoch;
    timecode_.playbackId = playbackId;
    timecode_.frame = std::move(frame);
    hasTimecode_ = true;
    stats_.hasTimecode = true;
    ++stats_.enqueuedTimecode;
    if (hadSlot) {
        ++stats_.mergedTimecode;
        return EnqueueStatus::Replaced;
    }
    return EnqueueStatus::Queued;
}

bool OutboundQueue::pop(std::vector<std::uint8_t>& out)
{
    if (!control_.empty()) {
        out = std::move(control_.front());
        controlBytes_ -= out.size();
        control_.pop_front();
        stats_.controlMessages = control_.size();
        stats_.controlBytes = controlBytes_;
        return true;
    }
    if (hasTimecode_) {
        out = std::move(timecode_.frame);
        timecode_.frame.clear();
        timecode_.epoch = 0;
        timecode_.playbackId = 0;
        hasTimecode_ = false;
        stats_.hasTimecode = false;
        return true;
    }
    return false;
}

bool OutboundQueue::empty() const noexcept
{
    return control_.empty() && !hasTimecode_;
}

bool OutboundQueue::aboveHighWatermark() const noexcept
{
    return control_.size() >= config_.highWatermarkMessages ||
        controlBytes_ >= config_.highWatermarkBytes;
}

} // namespace syncplayer::transport
