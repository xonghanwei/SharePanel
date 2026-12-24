#include "syncplayer/player/timecode/SlotTimecodeOutput.h"

#include <utility>

namespace syncplayer::player {

SlotTimecodeOutput::SlotTimecodeOutput(Callback callback)
    : callback_(std::move(callback))
{
}

bool SlotTimecodeOutput::start(const std::string& role, std::string* error)
{
    role_ = role;
    running_ = callback_ != nullptr;
    if (!running_ && error != nullptr) {
        *error = "信号槽时间码缺少接收回调";
    }
    return running_;
}

void SlotTimecodeOutput::stop()
{
    running_ = false;
}

void SlotTimecodeOutput::submit(const TimecodeSample& sample)
{
    if (running_ && callback_) {
        callback_(sample);
    }
}

} // namespace syncplayer::player
