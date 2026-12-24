#pragma once

#include <QSize>
#include <QString>

#include <cstdint>
#include <functional>
#include <vector>

struct MediaSource;
struct VideoFrame;

namespace syncplayer::player {

// Seek 多态（预留）：调用方只给目标与精度要求，不选择具体策略。
enum class SeekMode
{
    Keyframe,   // 跳到目标之前的关键帧，最快，不保证精确到帧
    PtsExact,   // 从关键帧解码并按 PTS 丢帧到目标帧
    FrameIndex, // 按帧号直达
};

struct SeekRequest
{
    SeekMode mode = SeekMode::Keyframe;
    double ptsSeconds = 0.0;      // Keyframe / PtsExact 使用
    std::int64_t frameIndex = -1; // FrameIndex 使用，帧号从 0 开始
};

// Seek 策略接口（预留）：关键帧跳转、PTS 精确到帧、帧索引三种实现各自覆盖。
class ISeekStrategy
{
public:
    virtual ~ISeekStrategy() = default;
    virtual SeekMode mode() const = 0;
    virtual bool seek(const SeekRequest& request) = 0;
};

// 视频解码这一路的抽象接口：取流、解帧、定位与帧元数据查询。
// 具体实现：FFmpegDecoder（第54章）。接口不含呈现、同步策略与业务判断。
class IVideoDecoder
{
public:
    using VideoCallback = std::function<void(const VideoFrame&)>;
    using AudioCallback = std::function<void(const std::vector<std::uint8_t>&, double, double)>;
    using FinishCallback = std::function<void()>;
    using ErrorCallback = std::function<void(const QString&)>;

    virtual ~IVideoDecoder() = default;

    virtual bool open(const MediaSource& source, QString* error) = 0;
    virtual void close() = 0;
    virtual bool isOpen() const = 0;

    virtual bool hasVideo() const = 0;
    virtual bool hasAudio() const = 0;
    virtual double duration() const = 0;
    virtual QSize videoSize() const = 0;
    virtual double frameRate() const = 0;
    virtual std::int64_t nextKeyframeUs(std::int64_t targetUs) const = 0;

    virtual void setAudioTarget(int sampleRate, int channels) = 0;
    virtual void setStartPosition(double seconds) = 0;
    virtual void requestSeek(double seconds, bool exact = false) = 0;
    virtual bool isSeeking() const = 0;

    virtual void setCallbacks(VideoCallback video, AudioCallback audio,
                              FinishCallback finished, ErrorCallback error) = 0;

    virtual bool start() = 0;
    virtual void stop() = 0;
    virtual bool isRunning() const = 0;

    // ---- 逐帧与目标帧定位（预留，仅声明；当前默认不支持，未实现、未接线） ----
    // 同帧口径：同帧只能由逐帧前进/后退精确停到目标帧实现；
    // 变速只用于把位置带近目标，不保证同帧，不能作为同帧手段。
    virtual bool supportsFrameStepping() const { return false; }
    virtual bool stepFrameForward() { return false; }
    virtual bool stepFrameBackward() { return false; }
    // 定位到指定帧号并只解出这一帧（单步模式）；不支持时返回 false。
    virtual bool stepToFrame(std::int64_t) { return false; }

    // 目标帧定位：帧号从 0 开始，-1 表示未知/不支持。
    virtual std::int64_t currentFrameIndex() const { return -1; }
    virtual std::int64_t frameCount() const { return -1; }

    // Seek 多态统一入口（预留）：调用方不关心具体策略。
    virtual bool seek(const SeekRequest&) { return false; }
    // 策略注入点，由装配层调用；接口不负责策略对象的生命周期。
    virtual void setSeekStrategy(ISeekStrategy*) {}
};

// 视频解码后端策略（进程级，由播放器启动参数 --video-decode 设置）：
// Auto=优先硬解、失败回退软解（默认，保持既有行为）；Hardware=强制硬解；
// Software=强制软解（用于分播 A/B：判定 D3D11VA 偶发不供帧的影响）。
enum class VideoDecodePolicy {
    Auto,
    Hardware,
    Software,
};

void setVideoDecodePolicy(VideoDecodePolicy policy);
VideoDecodePolicy videoDecodePolicy();
const char* videoDecodePolicyName(VideoDecodePolicy policy);

} // namespace syncplayer::player
