#include "MediaDecodePipeline.h"

#include <utility>

MediaDecodePipeline::MediaDecodePipeline(syncplayer::player::IWallClock& clock,
                                         syncplayer::player::IVideoDecoder& decoder,
                                         syncplayer::player::IAudioOutput& audio)
    : m_clock(clock)
    , m_decoder(decoder)
    , m_audio(audio)
{
    // 回调在这里一次性安装；解码器 close() 不清空回调，重开无需重复设置。
    m_decoder.setCallbacks(
        [this](const VideoFrame& frame) {
            if (m_videoSink)
                m_videoSink(frame);
        },
        [this](const std::vector<std::uint8_t>& data, double pts, double duration) {
            if (m_audioSink)
                m_audioSink(data, pts, duration);
        },
        [this]() {
            if (m_finishSink)
                m_finishSink();
        },
        [this](const QString& message) {
            if (m_errorSink)
                m_errorSink(message);
        });
}

MediaDecodePipeline::~MediaDecodePipeline()
{
    // 断开回调，避免解码器在管线销毁后回调到悬空对象。
    m_decoder.setCallbacks(
        syncplayer::player::IVideoDecoder::VideoCallback(),
        syncplayer::player::IVideoDecoder::AudioCallback(),
        syncplayer::player::IVideoDecoder::FinishCallback(),
        syncplayer::player::IVideoDecoder::ErrorCallback());
}

void MediaDecodePipeline::setSinks(VideoSink video, AudioSink audioSink,
                                   FinishSink finished, ErrorSink error)
{
    m_videoSink = std::move(video);
    m_audioSink = std::move(audioSink);
    m_finishSink = std::move(finished);
    m_errorSink = std::move(error);
}

bool MediaDecodePipeline::start(double startPosition)
{
    m_decoder.setStartPosition(startPosition);
    return m_decoder.start();
}

void MediaDecodePipeline::stop()
{
    m_decoder.stop();
}

bool MediaDecodePipeline::isRunning() const
{
    return m_decoder.isRunning();
}

bool MediaDecodePipeline::isAudioOpen() const
{
    return m_audio.isOpen();
}

int MediaDecodePipeline::audioBytesPerSecond() const
{
    return m_audio.bytesPerSecond();
}

int MediaDecodePipeline::audioQueuedBytes() const
{
    return m_audio.queuedBytes();
}

bool MediaDecodePipeline::writeAudio(const std::uint8_t* data, int bytes,
                                     double pts, double duration)
{
    return m_audio.feed(data, bytes, pts, duration);
}

void MediaDecodePipeline::clearAudio()
{
    m_audio.clear();
}

void MediaDecodePipeline::setAudioPaused(bool paused)
{
    m_audio.setPaused(paused);
}

void MediaDecodePipeline::setAudioVolume(int percent)
{
    m_audio.setVolume(percent);
}

void MediaDecodePipeline::setAudioMuted(bool muted)
{
    m_audio.setMuted(muted);
}

bool MediaDecodePipeline::hasAudioClock() const
{
    return m_audio.isOpen() && m_audio.hasClock();
}

double MediaDecodePipeline::audioClock() const
{
    return m_audio.playbackClock();
}

double MediaDecodePipeline::wallSeconds() const
{
    return m_clock.wallSeconds();
}

void MediaDecodePipeline::startClock(double positionSeconds)
{
    m_clock.start(positionSeconds);
}

void MediaDecodePipeline::pauseClock(double positionSeconds)
{
    m_clock.pause(positionSeconds);
}

void MediaDecodePipeline::stopClock()
{
    m_clock.stop();
}

void MediaDecodePipeline::seekClock(double positionSeconds)
{
    m_clock.seek(positionSeconds);
}

void MediaDecodePipeline::nudgeClock(double deltaSeconds)
{
    m_clock.nudge(deltaSeconds);
}

double MediaDecodePipeline::setRate(double rate)
{
    return m_clock.setRate(rate);
}

double MediaDecodePipeline::positionSeconds() const
{
    return m_clock.positionSeconds();
}

double MediaDecodePipeline::rate() const
{
    return m_clock.rate();
}

bool MediaDecodePipeline::isClockRunning() const
{
    return m_clock.isRunning();
}

MediaDecodePipeline::SeekDecision MediaDecodePipeline::requestSeek(
    double target, double nowSeconds, bool seekInProgress)
{
    if (seekInProgress) {
        m_pendingSeekTarget = target;
        m_pendingSeekWall = nowSeconds;
        m_hasPendingSeek = true;
        ++m_coalescedSeeks;
        return {false, kSeekThrottleMs};
    }

    if (m_lastSeekWall >= 0.0) {
        const double elapsedMs = (nowSeconds - m_lastSeekWall) * 1000.0;
        if (elapsedMs < kSeekThrottleMs) {
            m_pendingSeekTarget = target;
            m_pendingSeekWall = nowSeconds;
            m_hasPendingSeek = true;
            ++m_coalescedSeeks;
            return {false, int(kSeekThrottleMs - elapsedMs)};
        }
    }

    m_lastSeekWall = nowSeconds;
    return {true, 0};
}

bool MediaDecodePipeline::hasPendingSeek() const
{
    return m_hasPendingSeek;
}

double MediaDecodePipeline::takePendingSeek(double nowSeconds, bool playing,
                                            double durationSeconds)
{
    double target = m_pendingSeekTarget;
    m_hasPendingSeek = false;

    if (playing && m_pendingSeekWall > 0.0) {
        const double delayed = nowSeconds - m_pendingSeekWall;
        if (delayed > 0.0) {
            target += delayed * m_clock.rate();
            if (durationSeconds > 0.0)
                target = qMin(target, durationSeconds - 0.05);
        }
    }

    m_pendingSeekWall = 0.0;
    m_lastSeekWall = nowSeconds;
    return target;
}

void MediaDecodePipeline::clearPendingSeek()
{
    m_hasPendingSeek = false;
    m_coalescedSeeks = 0;
}

void MediaDecodePipeline::noteSeekPerformed(double nowSeconds)
{
    m_lastSeekWall = nowSeconds;
}

int MediaDecodePipeline::takeCoalescedSeeks()
{
    const int merged = m_coalescedSeeks;
    m_coalescedSeeks = 0;
    return merged;
}

void MediaDecodePipeline::beginCatchUp(double nowSeconds)
{
    m_catchUp.store(true);
    m_catchUpStartWall = nowSeconds;
}

void MediaDecodePipeline::endCatchUp()
{
    m_catchUp.store(false);
    m_catchUpStartWall = -1.0;
}

bool MediaDecodePipeline::isCatchingUp() const
{
    return m_catchUp.load();
}

double MediaDecodePipeline::catchUpStartWall() const
{
    return m_catchUpStartWall;
}

bool MediaDecodePipeline::catchUpTimedOut(double nowSeconds, double timeoutSeconds) const
{
    return m_catchUpStartWall >= 0.0 && (nowSeconds - m_catchUpStartWall) > timeoutSeconds;
}

bool MediaDecodePipeline::supportsFrameStepping() const
{
    return m_decoder.supportsFrameStepping();
}

bool MediaDecodePipeline::stepFrame(int direction)
{
    if (direction == 0)
        return false;
    // 单步只在暂停态有意义：时钟保持停走（基准贴当前 PTS），音频不喂。
    m_clock.pause(m_clock.positionSeconds());
    m_audio.setPaused(true);
    return direction > 0 ? m_decoder.stepFrameForward() : m_decoder.stepFrameBackward();
}

bool MediaDecodePipeline::stepToFrame(std::int64_t frameIndex)
{
    m_clock.pause(m_clock.positionSeconds());
    m_audio.setPaused(true);
    return m_decoder.stepToFrame(frameIndex);
}
