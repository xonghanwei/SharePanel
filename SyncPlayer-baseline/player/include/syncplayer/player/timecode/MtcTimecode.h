#pragma once

#include <QByteArray>
#include <QString>

namespace syncplayer::player {

// MTC 帧率类型（对应 quarter-frame type 7 的 rate 位与 full-frame 的速率编码）
enum class MtcFrameRate {
    Fps24 = 0,
    Fps25 = 1,
    Fps2997 = 2,
    Fps30 = 3
};

struct MtcTimecode {
    int hours = 0;
    int minutes = 0;
    int seconds = 0;
    int frames = 0;

    QString toString() const;
    bool operator==(const MtcTimecode& other) const
    {
        return hours == other.hours && minutes == other.minutes
            && seconds == other.seconds && frames == other.frames;
    }
};

// MTC 时间码生成器：毫秒位置 → HH:MM:SS:FF；
// quarter-frame 八分片必须来自同一份时间码快照，避免同一帧内跨秒撕裂。
class MtcGenerator
{
public:
    MtcGenerator() = default;

    void setFrameRate(MtcFrameRate rate) { rate_ = rate; }
    MtcFrameRate frameRate() const { return rate_; }
    double framesPerSecond() const;

    MtcTimecode timecodeFromUs(qint64 positionUs) const;
    quint8 nextQuarterFrame(const MtcTimecode& tc, int qfIndex) const;
    QByteArray fullFrameSysex(const MtcTimecode& tc) const;

    static MtcFrameRate rateFromFps(double fps);

private:
    MtcFrameRate rate_ = MtcFrameRate::Fps30;
};

} // namespace syncplayer::player
