#pragma once

#include <QByteArray>
#include <QMutex>
#include <QString>
#include <QStringList>

namespace syncplayer::player {

// 跨平台 MIDI 输出：Windows(WinMM) / Linux(ALSA rawmidi)。
// 端口号语义统一：-1 = 系统默认（Win：MIDI_MAPPER；Linux：第一个可用端口），
// 其它值 = deviceNames() 的下标。
class MtcMidiOutput
{
public:
    MtcMidiOutput() = default;
    ~MtcMidiOutput();

    MtcMidiOutput(const MtcMidiOutput&) = delete;
    MtcMidiOutput& operator=(const MtcMidiOutput&) = delete;

    static QStringList deviceNames();

    bool open(int deviceIndex);
    void close();
    bool isOpen() const;
    int deviceIndex() const { return deviceIndex_; }
    QString deviceName() const;
    QString lastError() const;

    bool sendQuarterFrame(quint8 data);
    bool sendSysEx(const QByteArray& data);

private:
    void setError(const QString& text);

    int deviceIndex_ = -1;
    QString lastError_;
    mutable QMutex sendMutex_;
    QByteArray sysexBuffer_;

#if defined(Q_OS_WIN)
    struct WinMmHandle;
    WinMmHandle* win_ = nullptr;
#elif defined(__linux__)
    struct AlsaHandle;
    AlsaHandle* alsa_ = nullptr;
    QString alsaDevice_;
#endif
};

} // namespace syncplayer::player
