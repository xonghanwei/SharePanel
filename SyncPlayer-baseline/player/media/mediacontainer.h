#pragma once

#include <QByteArray>
#include <QObject>
#include <QSize>
#include <QString>

#include <cstdint>
#include <memory>

#include "ffmpegdecoder.h"
#include "mediasource.h"
#include "videoframe.h"
#include "syncplayer/player/PlayerState.h"
#include "syncplayer/player/media/IWallClock.h"

class PlayerPlaybackCore;

// 单个播放器容器的门面（S6）：由 MediaPlayer 整文件复制承接，职责与对外接口一致。
// 只保留 QObject 信号与同名方法逐条委托；解码器、音频输出、解码管线、帧队列、
// 呈现定时器、seek/追帧与状态 store 均由 PlayerPlaybackCore 持有。
class MediaContainer : public QObject
{
    Q_OBJECT
public:
    enum State {
        Stopped,
        Playing,
        Paused,
        Error
    };
    Q_ENUM(State)

    explicit MediaContainer(syncplayer::player::IWallClock& clock, QObject* parent = nullptr);
    ~MediaContainer() override;

    // 播放器来源标识（如“播放器 1”），由所属播放器注入，用于日志归属。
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
    // 到点起播晚于计划时，传入已按流逝时间前推的目标位置即可自愈（不整轴平移）。
    void nudgeClock(double deltaSeconds);
    void playAt(double positionSeconds);
    void pause();
    void togglePause();
    void stop();
    // 清屏：停止/播放结束后不再回显首帧或保留末帧，画面回到黑色待机。
    void clearFrame();
    // 轮播切换：true 时停止/打开新素材保留末帧（冻结），直到新素材首帧呈现。
    void setHoldLastFrame(bool hold);
    void seek(double seconds);
    // 精确寻址（两阶段 seek）：定位后由解码层丢弃目标点之前的帧。
    void seekExact(double seconds);
    // 按帧号定位（显示顺序，从 0 开始）。
    void seekToFrame(qint64 frameIndex);
    // 逐帧步进（仅暂停态）：前进/后退一帧并呈现，返回请求是否被受理。
    bool stepFrameForward();
    bool stepFrameBackward();
    // 帧号：当前呈现帧号与总帧数（不支持时 -1）。
    qint64 currentFrameIndex() const;
    qint64 frameCount() const;

    State state() const;
    // 状态 store 快照：状态 + 首帧 + 时钟质量 + 位置（S5）。
    const syncplayer::player::PlayerStateData& stateData() const;
    bool hasAudio() const;
    // 素材本身是否含音频轨（与音频设备是否成功打开无关）。
    bool hasAudioTrack() const;
    // 解码输出音频格式（未打开音频设备时固定为 48000/2）。
    int audioSampleRate() const;
    int audioChannels() const;
    // 音频输出与音频主时钟是否可用。
    bool audioClockAvailable() const;
    bool hasVideo() const;
    bool isImage() const;
    double duration() const;
    double position() const;
    // 不早于 positionUs 的最近关键帧位置（微秒）；无索引时返回 -1。
    std::int64_t nextKeyframeUs(std::int64_t positionUs) const;
    double frameRate() const;
    MediaSource mediaSource() const;

    void setVolume(int percent);
    int volume() const;
    void setMuted(bool muted);
    bool isMuted() const;

    // 显示区尺寸（设备像素）：解码输出直接缩放到该框内，UI 端不再缩放 4K 大图。
    void setOutputBox(const QSize& size);
    // 渲染层回传"实际呈现面"的 8x8 灰度签名（GPU 直绘路径），供诊断打印同帧签名。
    void setPresentedSignature(const QString& signature, double ptsSeconds);
    // GPU 直绘开关：开启后 NV12 帧不做 CPU YUV→RGB，交给界面线程上传纹理。
    void setGpuOutputEnabled(bool enabled);
    // 最近一帧的源分辨率图像（快照用）；无帧或已停止时返回空图。
    QImage sourceFrameImage() const;

    // 倍速播放：0.25x ~ 4x。非 1x 时音频输出暂停，由缩放后的墙钟驱动视频呈现
    void setRate(double rate);
    double rate() const;

    qint64 presentedFrames() const;
    qint64 droppedFrames() const;
    VideoFrame lastFrame() const;
    // 最近一帧的呈现时刻（进程内 steady 秒，与 GlobalClock 不同源，可跨进程换算）。
    double lastPresentedLocalSeconds() const;

signals:
    void framePresented(const VideoFrame& frame);
    // 清屏通知：上层据此丢弃当前画面（黑色待机）。
    void frameCleared();
    void stateChanged(int state);
    void positionChanged(double position, double duration);
    void errorOccurred(const QString& message);
    void finished();
    void rateChanged(double rate);
    // 音量/静音变化（本地改或远端指令改）都要通知控制条刷新图标与滑块
    void volumeChanged(int volume);
    void mutedChanged(bool muted);
    // 音频 PCM 数据（S16 交错），供波形可视化等外部消费者使用
    void audioData(const QByteArray& data, int sampleRate, int channels,
                   double pts, double duration);

private:
    // 内核状态为纯数据结构 PlayerState；这里只做与旧枚举的换算。
    using PlaybackState = syncplayer::player::PlayerState;
    static State toLegacyState(PlaybackState state) noexcept;

    std::unique_ptr<PlayerPlaybackCore> m_core;
    QString m_playerId;
};
