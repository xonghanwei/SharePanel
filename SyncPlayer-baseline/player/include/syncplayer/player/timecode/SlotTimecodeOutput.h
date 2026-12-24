#pragma once

#include <functional>
#include <string>

#include "syncplayer/player/timecode/TimecodeOutput.h"

namespace syncplayer::player {

// 进程内信号槽输出：把五字段样本同步交给上层回调（PlayerRuntime 发 Qt 信号）。
class SlotTimecodeOutput final : public ITimecodeOutput {
public:
    using Callback = std::function<void(const TimecodeSample&)>;

    explicit SlotTimecodeOutput(Callback callback);
    ~SlotTimecodeOutput() override = default;

    std::string name() const override { return "slot"; }
    bool start(const std::string& role, std::string* error) override;
    void stop() override;
    bool running() const override { return running_; }
    void submit(const TimecodeSample& sample) override;

private:
    Callback callback_;
    std::string role_;
    bool running_ = false;
};

} // namespace syncplayer::player
