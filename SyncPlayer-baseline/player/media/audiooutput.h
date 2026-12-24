#pragma once

#include <QByteArray>
#include <QString>
#include <QtGlobal>

// [LEGACY-S3] #include "syncplayer/player/media/IAudioDecoder.h"
#include "syncplayer/player/media/IAudioOutput.h"

// 平台音频输出（S16 交错 PCM）
//
// Windows 为 WASAPI 实现（audiooutput_win.cpp），Linux 为 ALSA 实现
// （audiooutput_linux.cpp）。两者共享本头文件与同一套时钟/队列语义。
//
// 与 Qt Multimedia QAudioOutput 相比：
//  - 设备、渲染线程的生命周期完全由本类持有：关闭时只置停止标志并限时等待；
//  - 事件驱动渲染 + 环形缓冲，喂入不经过 Qt 音频插件；
//  - 不依赖 Qt5Multimedia 及其音频插件。
// [LEGACY-S2] class AudioOutput
// [LEGACY-S2] {
// [LEGACY-S3] class AudioOutput : public syncplayer::player::IAudioDecoder
class AudioOutput : public syncplayer::player::IAudioOutput
{
public:
    AudioOutput();
    ~AudioOutput();

    // 播放器来源标识：由所属播放器注入，使音频输出日志同样可归属到具体实例
    void setPlayerId(const QString& id) { m_playerId = id; }

    bool open(int preferredSampleRate = 48000, int channels = 2);
    // 关闭设备：最多等待渲染线程 300ms；超时则只释放本地引用，
    // 由渲染线程退出自行销毁上下文（不阻塞退出，也不累积泄漏）
    void close();
    bool isOpen() const;

    int sampleRate() const { return m_sampleRate; }
    int channels() const { return m_channels; }
    int bytesPerSecond() const { return m_sampleRate * m_channels * 2; }

    void clear();                  // 清空音频队列并重置时钟基准
    void setPaused(bool paused);
    bool isPaused() const { return m_paused; }
    void setVolume(int percent);   // 0-100，对后续送入数据生效
    int volume() const { return m_volume; }
    void setMuted(bool muted);
    bool isMuted() const { return m_muted; }

    bool feed(const uint8_t* data, int bytes, double pts, double duration);
    int queuedBytes() const;
    double playbackClock() const;
    bool hasClock() const;

    QString lastError() const { return m_lastError; }

private:
    struct Impl;   // 平台渲染线程 + 环形缓冲（WASAPI/ALSA）

    Impl* m_d = nullptr;
    int m_sampleRate = 0;
    int m_channels = 0;
    int m_volume = 100;
    bool m_muted = false;
    bool m_paused = false;
    QString m_lastError;
    QString m_playerId;
    QByteArray m_scratch;   // 音量增益时的临时缓冲
};
