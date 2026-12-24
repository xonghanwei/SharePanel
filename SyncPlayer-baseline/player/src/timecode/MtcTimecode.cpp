#include "syncplayer/player/timecode/MtcTimecode.h"

#include <QtMath>

namespace syncplayer::player {

double MtcGenerator::framesPerSecond() const
{
    switch (rate_) {
    case MtcFrameRate::Fps24:
        return 24.0;
    case MtcFrameRate::Fps25:
        return 25.0;
    case MtcFrameRate::Fps2997:
        return 29.97;
    case MtcFrameRate::Fps30:
        return 30.0;
    }
    return 30.0;
}

MtcTimecode MtcGenerator::timecodeFromUs(qint64 positionUs) const
{
    // 帧号用整数运算：毫秒/帧间隔是无限小数，double 取整会在整秒处少一帧。
    const qint64 positionMs = positionUs / 1000;
    qint64 totalFrames = 0;
    switch (rate_) {
    case MtcFrameRate::Fps24:
        totalFrames = positionMs * 24 / 1000;
        break;
    case MtcFrameRate::Fps25:
        totalFrames = positionMs * 25 / 1000;
        break;
    case MtcFrameRate::Fps2997:
        totalFrames = positionMs * 30 / 1001;
        break;
    case MtcFrameRate::Fps30:
        totalFrames = positionMs * 30 / 1000;
        break;
    }

    const int fpsInt = (rate_ == MtcFrameRate::Fps24) ? 24
                     : (rate_ == MtcFrameRate::Fps25) ? 25 : 30;

    MtcTimecode tc;
    if (totalFrames < 0) {
        return tc;
    }
    tc.frames = int(totalFrames % fpsInt);
    const qint64 totalSeconds = totalFrames / fpsInt;
    tc.seconds = int(totalSeconds % 60);
    const qint64 totalMinutes = totalSeconds / 60;
    tc.minutes = int(totalMinutes % 60);
    tc.hours = int(totalMinutes / 60) % 24;
    return tc;
}

quint8 MtcGenerator::nextQuarterFrame(const MtcTimecode& tc, int qfIndex) const
{
    const int idx = qfIndex & 7;
    int nibble = 0;
    switch (idx) {
    case 0: nibble = (tc.frames & 0x0F); break;
    case 1: nibble = ((tc.frames >> 4) & 0x01); break;
    case 2: nibble = (tc.seconds & 0x0F); break;
    case 3: nibble = ((tc.seconds >> 4) & 0x0F); break;
    case 4: nibble = (tc.minutes & 0x0F); break;
    case 5: nibble = ((tc.minutes >> 4) & 0x0F); break;
    case 6: nibble = (tc.hours & 0x0F); break;
    case 7: nibble = ((tc.hours >> 4) & 0x01) | (int(rate_) << 1); break;
    }
    return quint8((idx << 4) | (nibble & 0x0F));
}

QByteArray MtcGenerator::fullFrameSysex(const MtcTimecode& tc) const
{
    // F0 7F 7F 01 01 hr mn sc fr F7；hr = 速率高 2 位 | 小时低 5 位
    const quint8 hr = quint8((int(rate_) << 5) | (tc.hours & 0x1F));
    QByteArray data;
    data.reserve(10);
    data.append(char(0xF0));
    data.append(char(0x7F));
    data.append(char(0x7F));
    data.append(char(0x01));
    data.append(char(0x01));
    data.append(char(hr));
    data.append(char(tc.minutes & 0x3F));
    data.append(char(tc.seconds & 0x3F));
    data.append(char(tc.frames & 0x1F));
    data.append(char(0xF7));
    return data;
}

MtcFrameRate MtcGenerator::rateFromFps(double fps)
{
    if (fps <= 0.0) {
        return MtcFrameRate::Fps30;
    }
    const double d24 = qAbs(fps - 24.0);
    const double d25 = qAbs(fps - 25.0);
    const double d2997 = qAbs(fps - 29.97);
    const double d30 = qAbs(fps - 30.0);
    double best = d24;
    MtcFrameRate rate = MtcFrameRate::Fps24;
    if (d25 < best) { best = d25; rate = MtcFrameRate::Fps25; }
    if (d2997 < best) { best = d2997; rate = MtcFrameRate::Fps2997; }
    if (d30 < best) { best = d30; rate = MtcFrameRate::Fps30; }
    return rate;
}

QString MtcTimecode::toString() const
{
    return QStringLiteral("%1:%2:%3:%4")
        .arg(hours, 2, 10, QChar('0'))
        .arg(minutes, 2, 10, QChar('0'))
        .arg(seconds, 2, 10, QChar('0'))
        .arg(frames, 2, 10, QChar('0'));
}

} // namespace syncplayer::player
