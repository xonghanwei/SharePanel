#pragma once

// [SYNCPLAYER v2-gpu] 新增抽象层：视频输出后端。
// 目的：把“如何把解码帧显示出来”与播放器状态机解耦，便于按平台实现：
//   - Android 正常播放：GpuVideoOutput（QVideoWidget + GL 纹理直绘，无逐帧读回）
//   - 诊断/截图：GrabVideoOutput（QAbstractVideoSurface 抓帧为 QImage）
// 原始工程 SyncPlayer-baseline 没有该抽象层。

#include <QImage>
#include <QObject>

#include <functional>
#include <memory>

class QMediaPlayer;
class QWidget;

namespace syncplayer::player {

// 渲染策略：由配置/环境变量选择，运行时生效，无需重新编译。
// 对应 ANALYSIS-HARDWARE.md 的方案矩阵。
enum class VideoOutputStrategy {
    Auto,           // 按平台硬件能力自动选择（当前=GlWidget）
    GlWidget,       // QOpenGLWidget + shader（通用回退）
    GlWindow,       // QOpenGLWindow 直绘，去掉 FBO 合成（4K 候选）
    NativeSurface,  // Android SurfaceTexture/SurfaceView JNI（预留）
    Grab,           // FBO 读回 QImage（诊断）
};

const char* videoOutputStrategyName(VideoOutputStrategy s) noexcept;

struct VideoOutputConfig {
    VideoOutputStrategy strategy = VideoOutputStrategy::GlWindow;
    bool preferGpu = true;
    int grabMaxWidth = 1280;
    int maxFps = 60;
};

// 抽象视频输出：由 QtMultimediaPlayerPort 持有，负责绑定到 QMediaPlayer。
class IVideoOutput {
public:
    using FrameHandler = std::function<void(const QImage&)>;

    virtual ~IVideoOutput() = default;

    // 输出名称，用于日志区分当前后端。
    virtual QString name() const = 0;

    // 是否使用 GPU 直绘（无需 QImage 帧回调）。
    virtual bool isGpu() const = 0;

    // 绑定到媒体播放器。实现需调用 player->setVideoOutput(...)。
    virtual void attach(QMediaPlayer* player, QObject* context) = 0;

    // 解绑，停止接收帧。
    virtual void detach(QMediaPlayer* player) = 0;

    // 可嵌入外壳的控件；GPU 后端返回 QVideoWidget，抓帧后端返回 nullptr。
    virtual QWidget* widget() const = 0;

    // 抓帧后端使用；GPU 后端为空实现。
    virtual void setFrameHandler(FrameHandler handler) = 0;

    // 帧呈现信息回调：PTS(us) 与本地呈现时刻(steady us)。
    // 用于同步器精确计算实际内容位置，避免粗粒度 position() 导致误判 seek。
    using FramePresentHandler =
        std::function<void(std::int64_t ptsUs, std::int64_t presentMonoUs)>;
    virtual void setFramePresentHandler(FramePresentHandler handler) = 0;
};

// 按配置创建视频输出后端。平台差异应在此工厂内分流。
std::unique_ptr<IVideoOutput> createVideoOutput(const VideoOutputConfig& config,
                                                QObject* context);

} // namespace syncplayer::player
