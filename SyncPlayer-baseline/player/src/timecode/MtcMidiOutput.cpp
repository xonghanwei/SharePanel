#include "syncplayer/player/timecode/MtcMidiOutput.h"

#include <QDir>
#include <QMutexLocker>
#include <QRegularExpression>

#include <algorithm>

#if defined(Q_OS_WIN)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#  include <mmsystem.h>
#elif defined(__linux__)
#  include <alsa/asoundlib.h>
#endif

namespace syncplayer::player {

#if defined(Q_OS_WIN)
struct MtcMidiOutput::WinMmHandle {
    HMIDIOUT handle = nullptr;
};

namespace {
QString winErrorText(MMRESULT result)
{
    wchar_t buffer[128] = {0};
    if (midiOutGetErrorTextW(result, buffer, 128) == MMSYSERR_NOERROR) {
        return QString::fromWCharArray(buffer);
    }
    return QStringLiteral("MIDI 错误 %1").arg(int(result));
}
} // namespace
#elif defined(__linux__)
struct MtcMidiOutput::AlsaHandle {
    snd_rawmidi_t* out = nullptr;
};
#endif

MtcMidiOutput::~MtcMidiOutput()
{
    close();
}

QStringList MtcMidiOutput::deviceNames()
{
    QStringList names;
#if defined(Q_OS_WIN)
    const UINT count = midiOutGetNumDevs();
    for (UINT index = 0; index < count; ++index) {
        MIDIOUTCAPSW caps;
        if (midiOutGetDevCapsW(index, &caps, sizeof(caps)) == MMSYSERR_NOERROR) {
            names << QString::fromWCharArray(caps.szPname);
        } else {
            names << QStringLiteral("MIDI %1").arg(int(index));
        }
    }
#elif defined(__linux__)
    // ALSA rawmidi 设备名固定为 hw:C,D；按设备号排序，保证端口号稳定。
    // /dev/snd/midiC*D* 是字符设备节点，用 QDir::System 才列得到（Files 过滤会漏掉）。
    const QDir dir(QStringLiteral("/dev/snd"));
    const QStringList nodes = dir.entryList(QStringList() << QStringLiteral("midiC*D*"),
                                            QDir::System | QDir::NoDotAndDotDot);
    QRegularExpression re(QStringLiteral("^midiC(\\d+)D(\\d+)$"));
    QList<QPair<int, int>> ids;
    for (const QString& node : nodes) {
        const auto match = re.match(node);
        if (match.hasMatch()) {
            ids.append(qMakePair(match.captured(1).toInt(), match.captured(2).toInt()));
        }
    }
    std::sort(ids.begin(), ids.end());
    for (const auto& id : ids) {
        names << QStringLiteral("hw:%1,%2").arg(id.first).arg(id.second);
    }
#endif
    return names;
}

bool MtcMidiOutput::open(int deviceIndex)
{
    close();
    setError(QString());

#if defined(Q_OS_WIN)
    win_ = new WinMmHandle;
    const UINT count = midiOutGetNumDevs();
    if (deviceIndex >= 0 && UINT(deviceIndex) >= count) {
        setError(QStringLiteral("MIDI 端口号越界：%1（可用端口 %2 个）")
                     .arg(deviceIndex)
                     .arg(int(count)));
        delete win_;
        win_ = nullptr;
        return false;
    }
    const UINT id = deviceIndex >= 0 ? UINT(deviceIndex) : UINT(MIDI_MAPPER);
    const MMRESULT result = midiOutOpen(&win_->handle, id, 0, 0, CALLBACK_NULL);
    if (result != MMSYSERR_NOERROR || win_->handle == nullptr) {
        setError(QStringLiteral("打开 MIDI 端口失败：%1").arg(winErrorText(result)));
        delete win_;
        win_ = nullptr;
        return false;
    }
    deviceIndex_ = deviceIndex;
    return true;
#elif defined(__linux__)
    const QStringList names = deviceNames();
    if (names.isEmpty()) {
        setError(QStringLiteral("系统没有可用的 MIDI 输出端口（/dev/snd 下未找到 midiC*D*）"));
        return false;
    }
    int resolved = deviceIndex;
    if (resolved < 0) {
        resolved = 0;
    } else if (resolved >= names.size()) {
        setError(QStringLiteral("MIDI 端口号越界：%1（可用端口：%2）")
                     .arg(deviceIndex)
                     .arg(names.join(QStringLiteral(", "))));
        return false;
    }
    const QString device = names.at(resolved);
    alsa_ = new AlsaHandle;
    const int rc = snd_rawmidi_open(nullptr, &alsa_->out, device.toLocal8Bit().constData(), 0);
    if (rc < 0 || alsa_->out == nullptr) {
        setError(QStringLiteral("打开 MIDI 端口 %1 失败：%2")
                     .arg(device, QString::fromLocal8Bit(snd_strerror(rc))));
        if (alsa_->out != nullptr) {
            snd_rawmidi_close(alsa_->out);
        }
        delete alsa_;
        alsa_ = nullptr;
        return false;
    }
    alsaDevice_ = device;
    deviceIndex_ = resolved;
    return true;
#else
    setError(QStringLiteral("当前平台未实现 MIDI 输出（支持 Windows / Linux）"));
    (void)deviceIndex;
    return false;
#endif
}

void MtcMidiOutput::close()
{
#if defined(Q_OS_WIN)
    if (win_ != nullptr) {
        if (win_->handle != nullptr) {
            midiOutReset(win_->handle);
            midiOutClose(win_->handle);
        }
        delete win_;
        win_ = nullptr;
    }
#elif defined(__linux__)
    if (alsa_ != nullptr) {
        if (alsa_->out != nullptr) {
            snd_rawmidi_drain(alsa_->out);
            snd_rawmidi_close(alsa_->out);
        }
        delete alsa_;
        alsa_ = nullptr;
    }
    alsaDevice_.clear();
#endif
    deviceIndex_ = -1;
}

bool MtcMidiOutput::isOpen() const
{
#if defined(Q_OS_WIN)
    return win_ != nullptr && win_->handle != nullptr;
#elif defined(__linux__)
    return alsa_ != nullptr && alsa_->out != nullptr;
#else
    return false;
#endif
}

QString MtcMidiOutput::deviceName() const
{
    if (!isOpen()) {
        return {};
    }
    const QStringList names = deviceNames();
    if (deviceIndex_ >= 0 && deviceIndex_ < names.size()) {
        return names.at(deviceIndex_);
    }
    return {};
}

bool MtcMidiOutput::sendQuarterFrame(quint8 data)
{
    const QByteArray message = QByteArray::fromHex("F1") + QByteArray(1, char(data & 0x7F));
    return sendSysEx(message);
}

bool MtcMidiOutput::sendSysEx(const QByteArray& data)
{
    if (!isOpen()) {
        setError(QStringLiteral("MIDI 端口未打开"));
        return false;
    }
    QMutexLocker locker(&sendMutex_);
#if defined(Q_OS_WIN)
    // 短消息（quarter-frame 2 字节）走 midiOutShortMsg；sysex 走长消息。
    if (data.size() == 2 && quint8(data.at(0)) == 0xF1) {
        const DWORD message = 0xF1u | (DWORD(quint8(data.at(1)) & 0x7F) << 8);
        const MMRESULT result = midiOutShortMsg(win_->handle, message);
        if (result != MMSYSERR_NOERROR) {
            setError(QStringLiteral("发送 quarter-frame 失败：%1").arg(winErrorText(result)));
            return false;
        }
        return true;
    }

    QByteArray& buffer = sysexBuffer_;
    if (buffer.size() < data.size() + 4) {
        buffer.resize(data.size() + 64);
    }
    memcpy(buffer.data(), data.constData(), size_t(data.size()));

    MIDIHDR header;
    ZeroMemory(&header, sizeof(header));
    header.lpData = buffer.data();
    header.dwBufferLength = DWORD(data.size());
    header.dwBytesRecorded = DWORD(data.size());

    MMRESULT result = midiOutPrepareHeader(win_->handle, &header, sizeof(header));
    if (result != MMSYSERR_NOERROR) {
        setError(QStringLiteral("准备 sysex 失败：%1").arg(winErrorText(result)));
        return false;
    }
    result = midiOutLongMsg(win_->handle, &header, sizeof(header));
    if (result != MMSYSERR_NOERROR) {
        setError(QStringLiteral("发送 sysex 失败：%1").arg(winErrorText(result)));
        midiOutUnprepareHeader(win_->handle, &header, sizeof(header));
        return false;
    }
    // MTC full-frame 只有 ~10 字节，正常 <1ms 完成，50ms 超时已足够。
    for (int i = 0; i < 50 && (header.dwFlags & MHDR_DONE) == 0; ++i) {
        Sleep(1);
    }
    const bool done = (header.dwFlags & MHDR_DONE) != 0;
    if (!done) {
        setError(QStringLiteral("sysex 发送超时"));
    }
    midiOutUnprepareHeader(win_->handle, &header, sizeof(header));
    return done;
#elif defined(__linux__)
    const char* cursor = data.constData();
    int remaining = data.size();
    while (remaining > 0) {
        const ssize_t written = snd_rawmidi_write(alsa_->out, cursor, size_t(remaining));
        if (written < 0) {
            setError(QStringLiteral("发送 MIDI 数据失败：%1")
                         .arg(QString::fromLocal8Bit(snd_strerror(int(written)))));
            return false;
        }
        if (written == 0) {
            setError(QStringLiteral("发送 MIDI 数据失败：设备无响应"));
            return false;
        }
        cursor += written;
        remaining -= int(written);
    }
    snd_rawmidi_drain(alsa_->out);
    return true;
#else
    (void)data;
    return false;
#endif
}

void MtcMidiOutput::setError(const QString& text)
{
    if (text.isEmpty()) {
        lastError_.clear();
    } else {
        lastError_ = text;
    }
}

QString MtcMidiOutput::lastError() const
{
    return lastError_;
}

} // namespace syncplayer::player
