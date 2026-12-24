#include "syncplayer/player/timecode/MidiTimecodeOutput.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>

namespace syncplayer::player {
namespace {

using SteadyClock = std::chrono::steady_clock;

std::int64_t steadyNowUs()
{
    return std::chrono::duration_cast<std::chrono::microseconds>(
               SteadyClock::now().time_since_epoch())
        .count();
}

// PlayerPortState::Playing 的数值（Idle/Preparing/Ready/Playing/Paused/Stopped/Error）。
constexpr int kStatePlaying = 3;

} // namespace

MidiTimecodeOutput::MidiTimecodeOutput(int deviceIndex)
    : deviceIndex_(deviceIndex)
{
}

bool MidiTimecodeOutput::start(const std::string& /*role*/, std::string* error)
{
    if (running_.load()) {
        return true;
    }
    if (!midi_.open(deviceIndex_)) {
        if (error != nullptr) {
            const QStringList ports = MtcMidiOutput::deviceNames();
            const QString available = ports.isEmpty()
                ? QStringLiteral("无可用的 MIDI 输出端口")
                : QStringLiteral("可用端口：%1").arg(ports.join(QStringLiteral(", ")));
            *error = QStringLiteral("MIDI 时间码输出不可用（端口号 %1）：%2；%3")
                         .arg(deviceIndex_)
                         .arg(midi_.lastError())
                         .arg(available)
                         .toStdString();
        }
        return false;
    }

    {
        std::lock_guard<std::mutex> locker(mutex_);
        latestPtsUs_ = 0;
        lastSubmitMonoUs_ = 0;
        transportPtsUs_ = 0;
        transportPtsValid_ = false;
        playing_ = false;
        fullFrameRequested_ = false;
        fps_ = 25.0;
        rate_ = 1.0;
    }
    running_.store(true);
    worker_ = std::thread(&MidiTimecodeOutput::workerLoop, this);
    return true;
}

void MidiTimecodeOutput::stop()
{
    if (!running_.exchange(false)) {
        midi_.close();
        return;
    }
    if (worker_.joinable()) {
        worker_.join();
    }
    midi_.close();
}

bool MidiTimecodeOutput::running() const
{
    return running_.load() && midi_.isOpen();
}

std::int64_t MidiTimecodeOutput::projectedPositionUs() const
{
    if (!playing_ || lastSubmitMonoUs_ == 0) {
        return transportPtsValid_ ? transportPtsUs_ : latestPtsUs_;
    }
    const std::int64_t elapsedUs = steadyNowUs() - lastSubmitMonoUs_;
    return latestPtsUs_ + std::int64_t(double(elapsedUs) * rate_);
}

void MidiTimecodeOutput::submit(const TimecodeSample& sample)
{
    std::lock_guard<std::mutex> locker(mutex_);
    if (sample.frameRate > 0.0) {
        fps_ = sample.frameRate;
    }
    rate_ = sample.rate > 0.05 ? sample.rate : 1.0;

    // 时间码 = 文件内 PTS；素材时间码偏移由 SDK 侧同步，播放器不叠加。
    const std::int64_t effectivePtsUs = sample.ptsUs;
    const std::int64_t now = steadyNowUs();
    if (!transportPtsValid_) {
        // 首帧：补发 full-frame，让外部设备立刻对齐绝对时间码。
        fullFrameRequested_ = true;
    } else if (playing_) {
        // 跳变超过两帧视为 seek：重发 full-frame 并重置 quarter-frame 分片。
        const double frameUs = fps_ > 0.0 ? 1'000'000.0 / fps_ : 40'000.0;
        const std::int64_t predictedUs =
            latestPtsUs_ + std::int64_t(double(now - lastSubmitMonoUs_) * rate_);
        if (std::llabs(effectivePtsUs - predictedUs) > std::int64_t(frameUs * 2.0)) {
            fullFrameRequested_ = true;
        }
    }
    latestPtsUs_ = effectivePtsUs;
    lastSubmitMonoUs_ = now;
    transportPtsUs_ = effectivePtsUs;
    transportPtsValid_ = true;
}

void MidiTimecodeOutput::notifyTransport(int state, std::int64_t ptsUs)
{
    std::lock_guard<std::mutex> locker(mutex_);
    playing_ = (state == kStatePlaying);
    if (playing_ || state == 4 || state == 5) {
        // 起播 / 暂停 / 停止：以当前素材位置补发 full-frame。
        latestPtsUs_ = ptsUs;
        lastSubmitMonoUs_ = steadyNowUs();
        transportPtsUs_ = latestPtsUs_;
        transportPtsValid_ = true;
        fullFrameRequested_ = true;
    }
}

void MidiTimecodeOutput::workerLoop()
{
    MtcGenerator generator;
    MtcTimecode cachedTc;
    int qfIndex = 0;
    auto nextTick = SteadyClock::now();

    while (running_.load()) {
        bool sendFull = false;
        bool playing = false;
        double fps = 25.0;
        double rate = 1.0;
        std::int64_t positionUs = 0;
        {
            std::lock_guard<std::mutex> locker(mutex_);
            sendFull = fullFrameRequested_;
            fullFrameRequested_ = false;
            playing = playing_;
            fps = fps_;
            rate = rate_;
            positionUs = projectedPositionUs();
        }

        generator.setFrameRate(MtcGenerator::rateFromFps(fps));

        if (sendFull) {
            cachedTc = generator.timecodeFromUs(positionUs);
            (void)midi_.sendSysEx(generator.fullFrameSysex(cachedTc));
            qfIndex = 0;
            nextTick = SteadyClock::now();
        }

        if (!playing) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            continue;
        }

        const auto now = SteadyClock::now();
        if (now < nextTick) {
            auto remaining = std::chrono::duration_cast<std::chrono::microseconds>(nextTick - now);
            if (remaining.count() > 2000) {
                remaining = std::chrono::microseconds(2000);
            }
            std::this_thread::sleep_for(remaining);
            continue;
        }

        if (qfIndex == 0) {
            cachedTc = generator.timecodeFromUs(positionUs);
        }
        (void)midi_.sendQuarterFrame(generator.nextQuarterFrame(cachedTc, qfIndex));
        qfIndex = (qfIndex + 1) & 7;

        const double intervalUs = 1'000'000.0 / (fps > 0.0 ? fps : 25.0) / 4.0 / rate;
        nextTick += std::chrono::microseconds(std::int64_t(intervalUs));
        if (nextTick < now - std::chrono::microseconds(std::int64_t(intervalUs * 2.0))) {
            nextTick = now;
        }
    }
}

} // namespace syncplayer::player
