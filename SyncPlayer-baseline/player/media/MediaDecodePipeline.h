#pragma once

#include <QString>

#include <atomic>
#include <cstdint>
#include <functional>
#include <vector>

#include "syncplayer/player/media/IAudioOutput.h"
#include "syncplayer/player/media/IWallClock.h"
#include "syncplayer/player/media/PlaybackClock.h"
#include "syncplayer/player/media/IVideoDecoder.h"
#include "videoframe.h"

// 解码管线：接管解码线程启停、解码产出转发、音频写入与主时钟。
// 只持解码器/音频输出/时间源的引用，不拥有设备；帧队列、呈现与 seek 执行动作仍留在 MediaPlayer。
class MediaDecodePipeline
{
public:
    using VideoSink = std::function<void(const VideoFrame&)>;
    using AudioSink = std::function<void(const std::vector<std::uint8_t>&, double, double)>;
    using FinishSink = std::function<void()>;
    using ErrorSink = std::function<void(const QString&)>;

    MediaDecodePipeline(syncplayer::player::IWallClock& clock,
                        syncplayer::player::IVideoDecoder& decoder,
                        syncplayer::player::IAudioOutput& audio);
    ~MediaDecodePipeline();

    // 绑定产出接收端；未绑定的事件直接丢弃。回调在解码线程执行，接收端自行切线程。
    void setSinks(VideoSink video, AudioSink audioSink, FinishSink finished, ErrorSink error);

    // 启动解码线程；startPosition 仅用于设置解码器的起播定位点。
    bool start(double startPosition);
    // 请求停止并等待解码线程退出。
    void stop();

    bool isRunning() const;

    // ---- 音频写入与音频时钟（S2-B）：只转发，不改变调用方的节流/重定时逻辑 ----
    bool isAudioOpen() const;
    int audioBytesPerSecond() const;
    int audioQueuedBytes() const;
    bool writeAudio(const std::uint8_t* data, int bytes, double pts, double duration);
    void clearAudio();
    void setAudioPaused(bool paused);
    void setAudioVolume(int percent);
    void setAudioMuted(bool muted);
    bool hasAudioClock() const;
    double audioClock() const;

    // ---- 主时钟（S2-C）：基准、倍速、是否走钟 + 换算，直接作为管线数据成员 ----
    double wallSeconds() const;
    void startClock(double positionSeconds);
    void pauseClock(double positionSeconds);
    void stopClock();
    void seekClock(double positionSeconds);
    void nudgeClock(double deltaSeconds);
    double setRate(double rate);
    double positionSeconds() const;
    double rate() const;
    bool isClockRunning() const;

    // ---- Seek 合并（S2-D）：合并判定与待执行目标，执行动作仍由调用方完成 ----
    struct SeekDecision {
        bool execute = true;
        int delayMs = 0;
    };
    SeekDecision requestSeek(double target, double nowSeconds, bool seekInProgress);
    bool hasPendingSeek() const;
    double takePendingSeek(double nowSeconds, bool playing, double durationSeconds);
    void clearPendingSeek();
    void noteSeekPerformed(double nowSeconds);
    int takeCoalescedSeeks();

    // ---- 追帧标志（S2-D）：只保存状态与阈值，帧选取与呈现仍由调用方完成 ----
    void beginCatchUp(double nowSeconds);
    void endCatchUp();
    bool isCatchingUp() const;
    double catchUpStartWall() const;
    bool catchUpTimedOut(double nowSeconds, double timeoutSeconds = 4.0) const;

    // ---- 逐帧步进（P2）：仅在暂停态由上层驱动 ----
    // 具备逐帧条件（文件 + 视频 + 可建全帧索引）。
    bool supportsFrameStepping() const;
    // 按解码器当前帧前进/后退一帧（+1/-1），保持时钟停走、音频不喂。
    bool stepFrame(int direction);
    // 按帧号直达并只解出这一帧（暂停态呈现指定帧）。
    bool stepToFrame(std::int64_t frameIndex);

public:
    static constexpr int kSeekThrottleMs = 200;

private:
    double m_lastSeekWall = -1.0;
    double m_pendingSeekTarget = 0.0;
    double m_pendingSeekWall = 0.0;
    bool m_hasPendingSeek = false;
    int m_coalescedSeeks = 0;
    std::atomic<bool> m_catchUp{false};
    double m_catchUpStartWall = -1.0;

    syncplayer::player::PlaybackClock m_clock;
    syncplayer::player::IVideoDecoder& m_decoder;
    syncplayer::player::IAudioOutput& m_audio;
    VideoSink m_videoSink;
    AudioSink m_audioSink;
    FinishSink m_finishSink;
    ErrorSink m_errorSink;
};
