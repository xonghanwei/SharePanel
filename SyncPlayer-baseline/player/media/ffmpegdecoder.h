#pragma once

#include <QImage>
#include <QSize>
#include <QString>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

extern "C" {
#include <libavutil/pixfmt.h>
#include <libavutil/rational.h>
}

#include "mediasource.h"
#include "videoframe.h"
#include "syncplayer/player/media/IVideoDecoder.h"

struct AVFormatContext;
struct AVCodecContext;
struct AVFrame;
struct AVPacket;
struct SwsContext;
struct SwrContext;

// FFmpeg 5.1 解码器：文件与 DirectShow 采集设备，内部自带解码线程
// [LEGACY-S2] class FFmpegDecoder
// [LEGACY-S2] {
class FFmpegDecoder : public syncplayer::player::IVideoDecoder
{
public:
    using VideoCallback = std::function<void(const VideoFrame&)>;
    using AudioCallback = std::function<void(const std::vector<uint8_t>&, double, double)>;
    using FinishCallback = std::function<void()>;
    using ErrorCallback = std::function<void(const QString&)>;

    FFmpegDecoder();
    ~FFmpegDecoder();

    // 播放器来源标识：由所属播放器注入，使解码相关日志同样可归属到具体实例
    void setPlayerId(const QString& id) { m_playerId = id; }

    // 显示区尺寸（设备像素）：解码输出等比缩放到该框内（只缩小不放大）。
    // 这样 4K 源不再把 4K 大图交给 UI 线程做缩放，转换与缩放都留在解码线程一次完成。
    // 任意线程可调用；只在解码线程内部生效。
    void setOutputBox(const QSize& size);

    // GPU 直绘开关：开启后 NV12 帧不再做 CPU YUV→RGB，改为把平面引用随帧交给界面
    // 线程上传纹理，由着色器完成转换。非 NV12（如 10bit P010）仍走 CPU 转换。
    void setGpuOutputEnabled(bool enabled) { m_gpuOutputEnabled.store(enabled); }

    // 每帧转换耗时（硬件回读 + sws 缩放 + 输出分配）的增量统计，供上层周期打印。
    struct ConvertStats {
        qint64 frames = 0;
        qint64 totalUs = 0;
        qint64 maxUs = 0;
        qint64 transferTotalUs = 0;  // 其中硬件帧回读到系统内存的耗时
        qint64 transferMaxUs = 0;
        bool gpu = false;  // 上一批帧是否走了 GPU 直绘
        QSize output;
        QSize source;
    };
    ConvertStats takeConvertStats();

    // 把 VideoFrame::sourceFrame 里保留的源帧按源分辨率转成 QImage（快照用）。
    // 无源帧或转换失败时返回空图；可在界面线程调用（源帧引用计数保证像素有效）。
    static QImage sourceFrameToImage(const std::shared_ptr<void>& sourceFrame);

    bool open(const MediaSource& source, QString* error);
    void close();
    bool isOpen() const { return m_format != nullptr; }

    bool hasAudio() const { return m_audioStream >= 0; }
    bool hasVideo() const { return m_videoStream >= 0; }
    double duration() const { return m_duration; }
    QSize videoSize() const { return m_videoSize; }
    // 不早于 targetUs 的最近视频关键帧位置（微秒）；无关键帧索引时返回 -1。
    // 关键帧表在 open 时一次性快照，可在其他线程调用。
    std::int64_t nextKeyframeUs(std::int64_t targetUs) const;
    // 视频帧率（fps），由 avg_frame_rate 计算；未知时返回 0
    double frameRate() const { return m_frameInterval > 0.0 ? 1.0 / m_frameInterval : 0.0; }

    void setAudioTarget(int sampleRate, int channels);
    void setStartPosition(double seconds);
    // 热定位：容器与解码器都不重建，由解码线程就地 av_seek_frame + flush，
    // 省掉整文件重开的开销（find_stream_info 探测往往是大头）
    // exact=true 时跳到目标前关键帧后，在解码层丢弃 pts < target 的帧，
    // 保证第一帧恰好是目标帧（两阶段 seek 的“逐帧丢弃”）。
    void requestSeek(double seconds, bool exact = false);
    // 是否正在定位/追帧：追帧期间解码线程正在从关键帧补齐到目标点，
    // 此时新的定位只应记录目标，不能再 flush 打断解码
    bool isSeeking() const { return m_seekPending.load() || m_seekSettling.load(); }
    void setCallbacks(VideoCallback video, AudioCallback audio,
                      FinishCallback finished, ErrorCallback error);

    bool start();
    void stop();
    bool isRunning() const { return m_running.load(); }

    // ---- 全帧索引（P4）：帧号从 0 开始，按显示顺序（PTS 升序）编号 ----
    // 首次需要时惰性建索引：独立容器读一遍视频包，不打断正在运行的解码线程。
    // 采集设备与网络流不建索引，直接返回 -1/false。
    std::int64_t currentFrameIndex() const override;
    std::int64_t frameCount() const override;
    bool seek(const syncplayer::player::SeekRequest& request) override;
    // 帧号换算成显示时间（秒），供上层按帧号定位时复用同一套热定位/追帧流程。
    bool framePtsSeconds(std::int64_t frameIndex, double* seconds) const;

    // ---- 逐帧步进（P2）：仅暂停态由上层驱动 ----
    // 具备逐帧条件：文件素材、含视频轨、可建全帧索引。
    bool supportsFrameStepping() const override;
    // 前进/后退一帧：按显示帧号 ±1 定位，只解出这一帧后阻塞等待下一次请求。
    bool stepFrameForward() override;
    bool stepFrameBackward() override;
    // 定位到指定帧并只解出这一帧（进入单步模式）。失败时返回 false 且不改变单步状态。
    bool stepToFrame(std::int64_t frameIndex) override;
    // 进入/退出单步模式：进入后解码线程每解出一帧就阻塞，直到下一次单步请求；
    // 退出后恢复连续解码（由上层在恢复播放/重新定位时调用）。
    void setFrameStepping(bool enabled);
    // 由显示时间反查帧号（按 PTS 最近匹配）；不支持时返回 -1。
    std::int64_t frameIndexAtPts(double seconds) const;

    // 索引实测信息：字节数按实际容器容量统计，不预设预算。
    struct FrameIndexStats {
        bool supported = false;
        bool built = false;
        qint64 frames = 0;
        qint64 keyframes = 0;
        qint64 bytes = 0;
        qint64 buildMs = 0;
    };
    FrameIndexStats frameIndexStats() const;

private:
    struct FrameEntry {
        std::int64_t ptsUs = 0;
        bool keyframe = false;
    };
    bool ensureFrameIndexLocked() const;
    bool framePtsUsAt(std::int64_t frameIndex, std::int64_t* ptsUs) const;
    void resetFrameIndex();

    void run();
    void decodeLoop();
    void receiveVideoFrames();
    void receiveAudioFrames();
    void flushCodecs();
    void releaseResources();

    void emitVideoFrame(const AVFrame* frame);
    void emitAudioFrame(const AVFrame* frame);

    bool ensureSws(int width, int height, int pixelFormat);
    bool ensureSwr();
    double wallSeconds() const;

    static int interruptCallback(void* opaque);
    // 硬件解码格式选择回调：优先平台硬件格式，不可用时退回软件格式。
    static AVPixelFormat getFormatCallback(AVCodecContext* context,
                                           const AVPixelFormat* formats);

    AVFormatContext* m_format = nullptr;
    AVCodecContext* m_videoCodec = nullptr;
    AVCodecContext* m_audioCodec = nullptr;
    int m_videoStream = -1;
    int m_audioStream = -1;
    AVRational m_videoTimeBase{0, 1};
    AVRational m_audioTimeBase{0, 1};
    double m_duration = -1.0;
    QSize m_videoSize;
    // 打开时快照的关键帧位置（微秒，升序），用于起播点对齐。
    std::vector<std::int64_t> m_keyframesUs;
    double m_frameInterval = 0.0;
    double m_nextAudioPts = 0.0;
    double m_nextVideoPts = 0.0;
    bool m_deviceInput = false;
    // 优先平台硬件解码（Windows=D3D11VA，Linux=DRM/RKMPP），避免软件解码速度低于实时导致画面追不上。
    void* m_hwDevice = nullptr;      // AVBufferRef*
    AVFrame* m_swFrame = nullptr;    // 硬件帧转系统内存的落点
    int m_hwPixelFormat = -1;        // 实际启用的硬件像素格式

    SwsContext* m_sws = nullptr;
    int m_swsWidth = 0;
    int m_swsHeight = 0;
    int m_swsFormat = -1;
    // 换算后的输出尺寸（源尺寸或缩放到显示框内）
    int m_swsOutWidth = 0;
    int m_swsOutHeight = 0;
    std::atomic<int> m_outputBoxWidth{0};
    std::atomic<int> m_outputBoxHeight{0};

    // 转换耗时统计：解码线程累加，上层通过 takeConvertStats() 取增量
    std::atomic<qint64> m_convertFrames{0};
    std::atomic<qint64> m_convertTotalUs{0};
    std::atomic<qint64> m_convertMaxUs{0};
    std::atomic<int> m_lastSourceWidth{0};
    std::atomic<int> m_lastSourceHeight{0};
    std::atomic<int> m_lastOutputWidth{0};
    std::atomic<int> m_lastOutputHeight{0};
    std::atomic<bool> m_gpuOutputEnabled{false};
    std::atomic<bool> m_lastGpuMode{false};
    std::atomic<qint64> m_transferTotalUs{0};
    std::atomic<qint64> m_transferMaxUs{0};

    SwrContext* m_swr = nullptr;
    int m_targetRate = 48000;
    int m_targetChannels = 2;

    std::atomic<bool> m_stop{false};
    std::atomic<bool> m_running{false};
    std::atomic<double> m_startPosition{0.0};
    // 热定位请求：-1 表示无请求；由解码线程消费，避免跨线程操作 AVFormatContext
    std::atomic<double> m_seekTarget{-1.0};
    std::atomic<bool> m_seekPending{false};
    // 精确 seek：解码层丢弃 pts < m_dropUntil 的视频帧，达到目标后清零。
    std::atomic<bool> m_seekExact{false};
    std::atomic<double> m_dropUntil{-1.0};
    // 追帧中：已执行 av_seek_frame，正在解码补齐到 m_activeSeekTarget
    std::atomic<bool> m_seekSettling{false};
    std::atomic<double> m_activeSeekTarget{-1.0};

    // 单步模式：进入后解码线程每解出一帧就阻塞，直到下一次单步放行。
    // 只有解码线程消费 m_stepPump；其他线程只 +1 并唤醒。
    std::atomic<bool> m_stepMode{false};
    std::atomic<int> m_stepPump{0};
    // 单步模式下一次 emitVideoFrame 是否已经回调出目标帧（供解码线程判定本轮结束）。
    std::atomic<bool> m_stepFrameEmitted{false};
    std::mutex m_stepMutex;
    std::condition_variable m_stepCv;

    // 全帧索引：ptsUs 升序即显示帧号；keyframe 标记用于按帧号定位前的关键帧跳转。
    MediaSource m_source;
    mutable std::mutex m_frameIndexMutex;
    mutable std::vector<FrameEntry> m_frameIndex;
    mutable bool m_frameIndexBuilt = false;
    mutable bool m_frameIndexUnsupported = false;
    mutable qint64 m_frameIndexKeyframes = 0;
    mutable qint64 m_frameIndexBuildMs = 0;
    // 最近一次实际输出（未被精确 seek 丢弃）的视频帧 PTS（微秒），-1 表示尚未出帧。
    std::atomic<std::int64_t> m_currentFramePtsUs{-1};

    std::thread m_thread;
    std::chrono::steady_clock::time_point m_wallStart;

    VideoCallback m_videoCallback;
    AudioCallback m_audioCallback;
    FinishCallback m_finishCallback;
    ErrorCallback m_errorCallback;
    QString m_playerId;
};
