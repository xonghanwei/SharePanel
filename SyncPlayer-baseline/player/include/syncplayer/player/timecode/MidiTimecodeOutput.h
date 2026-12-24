#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <thread>

#include "syncplayer/player/timecode/MtcMidiOutput.h"
#include "syncplayer/player/timecode/MtcTimecode.h"
#include "syncplayer/player/timecode/TimecodeOutput.h"

namespace syncplayer::player {

// MIDI 时间码输出（MTC）：
// - 连续发送 quarter-frame（4×帧率，随播放速率变化）；
// - 起播、暂停、停止、seek（时间码跳变）后立即重发 full-frame；
// - 端口打不开/不存在时启动失败并给出可用端口列表，不影响其它输出。
class MidiTimecodeOutput final : public ITimecodeOutput
{
public:
    explicit MidiTimecodeOutput(int deviceIndex);

    std::string name() const override { return "midi"; }
    bool start(const std::string& role, std::string* error) override;
    void stop() override;
    bool running() const override;
    void submit(const TimecodeSample& sample) override;
    void notifyTransport(int state, std::int64_t ptsUs) override;

private:
    void workerLoop();
    std::int64_t projectedPositionUs() const;

    MtcMidiOutput midi_;
    int deviceIndex_ = -1;

    mutable std::mutex mutex_;
    std::int64_t latestPtsUs_ = 0;
    std::int64_t lastSubmitMonoUs_ = 0;
    std::int64_t transportPtsUs_ = 0;
    double fps_ = 25.0;
    double rate_ = 1.0;
    bool playing_ = false;
    bool fullFrameRequested_ = false;
    bool transportPtsValid_ = false;

    std::atomic<bool> running_{false};
    std::thread worker_;
};

} // namespace syncplayer::player
