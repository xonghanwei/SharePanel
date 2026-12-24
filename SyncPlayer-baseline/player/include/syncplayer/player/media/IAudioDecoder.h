#pragma once

#include <QString>

#include <cstdint>

namespace syncplayer::player {

// 音频这一路的抽象接口：音频输出、音量/静音、播放时钟与缓冲查询。
// 具体实现：AudioOutput（第53章）。接口不含解码、呈现与业务判断。
class IAudioDecoder
{
public:
    virtual ~IAudioDecoder() = default;

    virtual bool open(int preferredSampleRate = 48000, int channels = 2) = 0;
    virtual void close() = 0;
    virtual bool isOpen() const = 0;

    virtual int sampleRate() const = 0;
    virtual int channels() const = 0;
    virtual int bytesPerSecond() const = 0;

    virtual void clear() = 0;
    virtual void setPaused(bool paused) = 0;
    virtual bool isPaused() const = 0;

    virtual void setVolume(int percent) = 0;
    virtual int volume() const = 0;
    virtual void setMuted(bool muted) = 0;
    virtual bool isMuted() const = 0;

    virtual bool feed(const std::uint8_t* data, int bytes, double pts, double duration) = 0;
    virtual int queuedBytes() const = 0;
    virtual double playbackClock() const = 0;
    virtual bool hasClock() const = 0;

    virtual QString lastError() const = 0;
};

} // namespace syncplayer::player
