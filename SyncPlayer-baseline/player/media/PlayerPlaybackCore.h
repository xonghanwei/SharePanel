#pragma once

#include <QByteArray>
#include <QElapsedTimer>
#include <QList>
#include <QMutex>
#include <QObject>
#include <QSize>
#include <QWaitCondition>

#include <atomic>
#include <cstdint>
#include <functional>
#include <vector>

#include "audiooutput.h"
#include "ffmpegdecoder.h"
#include "MediaDecodePipeline.h"
#include "mediasource.h"
#include "videoframe.h"
#include "syncplayer/player/PlayerState.h"

class QTimer;

// 单个播放器的播放内核（S5）：承载解码器、音频输出、解码管线、帧队列、
// 呈现定时器、seek/追帧与状态 store。
// 只通过事件出口向上层门面汇报，不声明/发出 QObject 信号，也不反向调用门面。
class PlayerPlaybackCore : public QObject
{
    Q_OBJECT
public:
    // 事件出口：由门面（MediaPlayer）安装，内核在对应时机调用。
    struct Sinks {
        std::function<void(const VideoFrame&)> framePresented;
        std::function<void()> frameCleared;
        std::function<void(syncplayer::player::PlayerState)> stateChanged;
        std::function<void(double position, double duration)> positionChanged;
        std::function<void(const QString& message)> errorOccurred;
        std::function<void()> finished;
        std::function<void(double rate)> rateChanged;
        std::function<void(int volume)> volumeChanged;
        std::function<void(bool muted)> mutedChanged;
        // 音频 PCM（S16 交错），在解码线程直接调用，接收端自行切线程。
        std::function<void(const QByteArray& data, int sampleRate, int channels,
                           double pts, double duration)>
            audioData;
    };

    explicit PlayerPlaybackCore(syncplayer::player::IWallClock& clock,
                                QObject* parent = nullptr);
    ~PlayerPlaybackCore() override;

    void setSinks(Sinks sinks);

    // 渲染层回传"实际呈现面"的 8x8 灰度签名（GPU 直绘路径），供诊断打印同帧签名。
    void setPresentedSignature(const QString& signature, double ptsSeconds);

    // 播放器来源标识（如“播放器 1”），由所属门面注入，用于日志归属。
    void setPlayerId(const QString& id);
    QString playerId() const { return m_playerId; }

    bool open(const MediaSource& source);
    // withAudio=false 时不占用音频设备（供“预热实例”使用，切换激活时再 openAudio）。
    bool open(const MediaSource& source, bool withAudio);
    // 预热实例激活时打开音频设备；素材本身无音频轨或已在输出时返回 false。
    bool openAudio();
    void close();
    void play();
    // 定点起播：以 positionSeconds 作为“此刻主时钟对应的内容位置”起播。
    void playAt(double positionSeconds);
    void pause();
    void togglePause();
    void stop();
    // 清屏：停止/播放结束后不再回显首帧或保留末帧，画面回到黑色待机。
    void clearFrame();
    // 轮播切换保留末帧：true 时停止/打开新素材不清屏、不重置 m_lastFrame，
    // 画面冻结到新素材首帧呈现；false 释放保留（无新画面接管时回到黑色待机）。
    void setHoldLastFrame(bool hold);
    void seek(double seconds);
    // 精确寻址（两阶段 seek）：定位后丢弃目标点之前的帧。
    void seekExact(double seconds);
    // 按帧号定位：先由解码器把帧号换算成显示时间，再复用同一套热定位/追帧流程。
    void seekToFrame(qint64 frameIndex);
    // 逐帧步进（仅暂停态）：前进/后退一帧并呈现，返回请求是否被受理。
    bool stepFrameForward();
    bool stepFrameBackward();
    // 帧号：当前呈现帧号与总帧数（不支持时 -1）。
    qint64 currentFrameIndex() const;
    qint64 frameCount() const;
    void nudgeClock(double deltaSeconds);

    // 状态 store：状态 + 首帧 + 时钟质量 + 位置。
    syncplayer::player::PlayerState state() const { return stateData_.state; }
    const syncplayer::player::PlayerStateData& stateData() const { return stateData_; }

    bool hasAudio() const { return m_audio.isOpen(); }
    bool hasAudioTrack() const { return m_decoder.hasAudio(); }
    int audioSampleRate() const;
    int audioChannels() const;
    bool audioClockAvailable() const { return m_pipeline.hasAudioClock(); }
    bool hasVideo() const { return !m_imageMode; }
    bool isImage() const { return m_imageMode; }
    double duration() const { return m_duration; }
    double position() const;
    std::int64_t nextKeyframeUs(std::int64_t positionUs) const
    {
        return m_decoder.nextKeyframeUs(positionUs);
    }
    double frameRate() const { return m_decoder.frameRate(); }
    MediaSource mediaSource() const { return m_source; }

    void setVolume(int percent);
    int volume() const { return m_volume; }
    void setMuted(bool muted);
    bool isMuted() const { return m_muted; }

    // 显示区尺寸（设备像素）：解码输出直接缩放到该框内。
    void setOutputBox(const QSize& size) { m_decoder.setOutputBox(size); }
    // GPU 直绘开关：开启后 NV12 帧不做 CPU YUV→RGB。
    void setGpuOutputEnabled(bool enabled) { m_decoder.setGpuOutputEnabled(enabled); }

    void setRate(double rate);
    double rate() const { return m_pipeline.rate(); }

    qint64 presentedFrames() const { return m_presented; }
    qint64 droppedFrames() const { return m_dropped; }
    VideoFrame lastFrame() const { return m_lastFrame; }
    double lastPresentedLocalSeconds() const { return m_lastPresentedLocal; }

private:
    void startDecoding(double startPosition);
    void onPresentTimer();
    void onVideoFrame(const VideoFrame& frame);
    void onAudioData(const std::vector<uint8_t>& data, double pts, double duration);
    void onDecodeFinished();
    void onDecodeError(const QString& message);
    void handleFinishOnGuiThread();
    void resetFrameQueue();
    // 实际执行定位；seek() 负责节流与合并，追帧期间只记录最新目标
    void performSeek(double seconds, bool exact = false);
    void flushPendingSeek();
    // 逐帧步进：仅暂停态；进入单步模式后由解码线程每次只出一帧，这里直接呈现。
    bool stepFrameBy(int direction);
    void beginFrameStepping();
    void endFrameStepping();
    void presentSteppedFrame(const VideoFrame& frame);
    // 呈现定时器周期：>40fps 素材用 8ms，避免一帧窗口内错过换帧。
    int presentIntervalMs() const
    {
        return m_decoder.frameRate() > 40.0 ? 8 : 16;
    }
    double masterClock() const;
    void setState(syncplayer::player::PlayerState state);
    // 同步状态 store 的派生项（首帧、时钟质量、位置）。
    void refreshStateStore();

    FFmpegDecoder m_decoder;
    AudioOutput m_audio;
    MediaDecodePipeline m_pipeline;

    QTimer* m_presentTimer = nullptr;
    // 定位节流：冷却时间内的连续请求合并为最后一次，追帧期间不打断解码
    QTimer* m_seekCoalesceTimer = nullptr;
    QElapsedTimer m_positionEmitTimer;
    // 本次开始解码后尚未呈现首帧：若首帧到来时墙钟已明显超前，按首帧 PTS 重新对齐时钟。
    bool m_clockAnchorPending = false;
    // 起播/定位目标点：解码器会从目标点之前的关键帧开始解码，这期间丢弃目标点之前的音频。
    double m_startTargetPts = 0.0;
    bool m_audioPreroll = false;

    QMutex m_queueMutex;
    QWaitCondition m_queueSpace;
    QList<VideoFrame> m_queue;
    int m_maxQueue = 8;
    // 快退后的旧位置帧护栏：定位请求发出到解码线程真正执行 av_seek_frame 之间，
    // 仍可能产出定位前的帧（PTS 比新时钟靠后）。这类帧若进入队首会把呈现卡住，
    // 直到追帧超时并触发重开解码器。护栏只放行首个“目标点及之前”的帧。
    bool m_backwardSeekGuard = false;
    double m_backwardSeekTarget = 0.0;

    // 逐帧步进（仅暂停态）：进入后解码器被钉在单步模式，每请求一次只出一帧。
    // 只有目标帧直接呈现、不进队列；其余帧丢弃。
    std::atomic<bool> m_stepping{false};
    QMutex m_stepMutex;
    bool m_stepWaiting = false;
    qint64 m_stepTargetIndex = -1;
    double m_stepTargetPts = -1.0;
    // 解码器是否已对齐到当前呈现帧（对齐后前进直接解下一帧，无需再 seek）。
    bool m_stepSynced = false;

    std::atomic<bool> m_stopping{false};

    syncplayer::player::PlayerStateData stateData_;
    MediaSource m_source;
    QString m_playerId;
    bool m_imageMode = false;
    bool m_needReopen = false;
    double m_duration = 0.0;
    int m_volume = 100;
    bool m_muted = false;

    VideoFrame m_lastFrame;
    // 轮播切换保留末帧：置位时清屏/停止/打开/定位都不丢弃当前画面。
    bool m_holdLastFrame = false;
    // 呈现面签名：由 UI 呈现线程回传，诊断线程读取，用互斥量保护。
    QMutex m_signatureMutex;
    QString m_presentedSignature;
    double m_presentedSignaturePts = -1.0;
    // 呈现统计与冻结自愈：播放中长时间没有新帧时重开解码器，避免画面固定。
    double m_lastPresentedWall = -1.0;
    double m_lastPresentedLocal = -1.0;
    double m_lastFrozenRecoveryWall = -1.0;
    int m_frozenRecoveryCount = 0;
    QElapsedTimer m_presentDiagTimer;
    long long m_presentDiagSlot = -1;
    VideoFrame m_imageFrame;
    qint64 m_presented = 0;
    qint64 m_dropped = 0;

    Sinks m_sinks;
};
