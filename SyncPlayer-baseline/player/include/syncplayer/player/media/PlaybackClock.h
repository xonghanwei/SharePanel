#pragma once

#include "syncplayer/player/media/IWallClock.h"

namespace syncplayer::player {

// 主时钟：只保存基准、倍速、是否走钟三个字段，并提供换算方法。
// 只依赖注入的时间源接口，不引用管线、MediaPlayer、解码器或任何业务对象。
class PlaybackClock
{
public:
    explicit PlaybackClock(IWallClock& wallClock);

    PlaybackClock(const PlaybackClock&) = delete;
    PlaybackClock& operator=(const PlaybackClock&) = delete;

    double wallSeconds() const;

    // 开始走钟：base = now - position / rate
    void start(double positionSeconds);
    // 停钟并把基准设为当前 PTS
    void pause(double positionSeconds);
    // 停钟并清零基准
    void stop();
    // 走钟中重算基准；停钟时直接设基准
    void seek(double positionSeconds);
    // 基准后移 delta / rate，保持追赶语义
    void nudge(double deltaSeconds);
    // 切换倍速并保持位置连续，返回切换瞬间的位置
    double setRate(double rate);

    double positionSeconds() const;
    double rate() const;
    bool isRunning() const;

private:
    IWallClock& m_wallClock;
    double m_base = 0.0;
    double m_rate = 1.0;
    bool m_running = false;
};

} // namespace syncplayer::player
