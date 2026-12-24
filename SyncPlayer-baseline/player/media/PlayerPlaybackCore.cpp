#include "PlayerPlaybackCore.h"

#include <QImage>
#include <QMetaObject>
#include <QMutexLocker>
#include <QThread>
#include <QTimer>

#include <chrono>
#include <cmath>
#include <cstdlib>
#include <utility>

extern "C" {
#include <libavutil/frame.h>
#if defined(Q_OS_LINUX)
#include <libavutil/hwcontext_drm.h>
#endif
}

#if defined(Q_OS_LINUX)
#include <sys/mman.h>
#endif

#include "logger.h"
#include "syncplayer/sdk/FeatureGates.h"

namespace {

#if defined(Q_OS_LINUX)
// GPU 直绘（DRM_PRIME）没有 CPU RGB，这里从 dma-buf 采样 8x8 灰度做画面签名：
// 按帧色彩参数把 Y/UV 采样点转 RGB 后取 qGray，与离屏路径的签名口径一致。
QString dmabufSignature(const AVFrame* frame)
{
    if (frame == nullptr || frame->data[0] == nullptr || frame->width < 8
        || frame->height < 8) {
        return {};
    }
    const auto* desc = reinterpret_cast<const AVDRMFrameDescriptor*>(frame->data[0]);
    if (desc->nb_layers < 1 || desc->layers[0].nb_planes < 2) {
        return {};
    }
    const AVDRMPlaneDescriptor& yPlane = desc->layers[0].planes[0];
    const AVDRMPlaneDescriptor& uvPlane = desc->layers[0].planes[1];
    if (yPlane.pitch <= 0 || uvPlane.pitch <= 0 || yPlane.object_index >= desc->nb_objects
        || uvPlane.object_index >= desc->nb_objects) {
        return {};
    }
    const int width = frame->width;
    const int height = frame->height;
    // 只映射采样需要的区域：整幅 Y 平面 + UV 平面（两者常在同一 dma-buf）。
    struct Mapping {
        void* base = MAP_FAILED;
        std::size_t size = 0;
        int object = -1;
    };
    Mapping maps[2];
    auto mapPlane = [&](const AVDRMPlaneDescriptor& plane, int rows) -> const std::uint8_t* {
        const std::size_t size = std::size_t(plane.offset) + std::size_t(plane.pitch) * rows;
        for (Mapping& m : maps) {
            if (m.base != MAP_FAILED && m.object == plane.object_index && m.size >= size) {
                return static_cast<const std::uint8_t*>(m.base);
            }
        }
        void* base = ::mmap(nullptr, size, PROT_READ, MAP_SHARED,
                            desc->objects[plane.object_index].fd, 0);
        if (base == MAP_FAILED) {
            return nullptr;
        }
        for (Mapping& m : maps) {
            if (m.base == MAP_FAILED) {
                m.base = base;
                m.size = size;
                m.object = plane.object_index;
                return static_cast<const std::uint8_t*>(base);
            }
        }
        ::munmap(base, size);
        return nullptr;
    };
    const std::uint8_t* yBase = mapPlane(yPlane, height);
    const std::uint8_t* uvBase = mapPlane(uvPlane, height / 2);
    QString signature;
    if (yBase != nullptr && uvBase != nullptr) {
        double kr = 0.299;
        double kb = 0.114;
        switch (frame->colorspace) {
        case AVCOL_SPC_BT709:
            kr = 0.2126;
            kb = 0.0722;
            break;
        case AVCOL_SPC_BT2020_NCL:
        case AVCOL_SPC_BT2020_CL:
            kr = 0.2627;
            kb = 0.0593;
            break;
        default:
            break;
        }
        const double kg = 1.0 - kr - kb;
        const bool fullRange = frame->color_range == AVCOL_RANGE_JPEG;
        const double yScale = fullRange ? 1.0 : 255.0 / 219.0;
        const double yOffset = fullRange ? 0.0 : 16.0;
        const double cScale = fullRange ? 1.0 : 255.0 / 224.0;
        for (int y = 0; y < 8; ++y) {
            const int sy = height * y / 8;
            const std::uint8_t* yRow = yBase + yPlane.offset + qint64(sy) * yPlane.pitch;
            const std::uint8_t* uvRow =
                uvBase + uvPlane.offset + qint64(sy / 2) * uvPlane.pitch;
            for (int x = 0; x < 8; ++x) {
                const int sx = width * x / 8;
                const double yy = (yRow[sx] - yOffset) * yScale;
                const double uu = (uvRow[(sx / 2) * 2] - 128.0) * cScale;
                const double vv = (uvRow[(sx / 2) * 2 + 1] - 128.0) * cScale;
                const double r = yy + 2.0 * (1.0 - kr) * vv;
                const double g = yy - (2.0 * (1.0 - kb) * kb / kg) * uu
                    - (2.0 * (1.0 - kr) * kr / kg) * vv;
                const double b = yy + 2.0 * (1.0 - kb) * uu;
                const int gray = qBound(0, qRound(0.299 * r + 0.587 * g + 0.114 * b), 255);
                signature += QString::number(gray >> 4, 16);
            }
        }
    }
    for (Mapping& m : maps) {
        if (m.base != MAP_FAILED) {
            ::munmap(m.base, m.size);
            m.base = MAP_FAILED;
        }
    }
    return signature;
}
#endif // Q_OS_LINUX

// 呈现层允许的“迟到”窗口：超过该值的帧直接丢弃，避免两端各自停留在不同旧帧。
// 帧同步要求下取 1 帧左右；可用 SYNC_PRESENT_LAG_TOLERANCE_MS 覆盖。
double lateFrameToleranceSeconds()
{
    static const double value = [] {
        const char* raw = std::getenv("SYNC_PRESENT_LAG_TOLERANCE_MS");
        if (raw != nullptr) {
            const double ms = std::atof(raw);
            if (ms > 0.0) {
                return ms / 1000.0;
            }
        }
        return 0.04;
    }();
    return value;
}

double steadySecondsNow()
{
    return std::chrono::duration<double>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

QImage loadImageFile(const QString& path)
{
    QImage image(path);
    if (image.isNull())
        return QImage();
    return image.convertToFormat(QImage::Format_RGBX8888);
}

} // namespace

PlayerPlaybackCore::PlayerPlaybackCore(syncplayer::player::IWallClock& clock, QObject* parent)
    : QObject(parent)
    , m_pipeline(clock, m_decoder, m_audio)
{
    m_presentTimer = new QTimer(this);
    m_presentTimer->setTimerType(Qt::PreciseTimer);
    m_presentTimer->setInterval(16);
    connect(m_presentTimer, &QTimer::timeout, this, &PlayerPlaybackCore::onPresentTimer);

    m_audio.setVolume(m_volume);

    // 解码产出统一经管线转发；帧队列、seek 合并仍由内核处理，主时钟已收口到管线。
    m_pipeline.setSinks(
        [this](const VideoFrame& frame) { onVideoFrame(frame); },
        [this](const std::vector<uint8_t>& data, double pts, double duration) {
            onAudioData(data, pts, duration);
        },
        [this]() { onDecodeFinished(); },
        [this](const QString& message) { onDecodeError(message); });

    m_seekCoalesceTimer = new QTimer(this);
    m_seekCoalesceTimer->setSingleShot(true);
    connect(m_seekCoalesceTimer, &QTimer::timeout, this, &PlayerPlaybackCore::flushPendingSeek);

    refreshStateStore();
}

PlayerPlaybackCore::~PlayerPlaybackCore()
{
    close();
}

void PlayerPlaybackCore::setSinks(Sinks sinks)
{
    m_sinks = std::move(sinks);
}

void PlayerPlaybackCore::setPresentedSignature(const QString& signature, double ptsSeconds)
{
    QMutexLocker locker(&m_signatureMutex);
    m_presentedSignature = signature;
    m_presentedSignaturePts = ptsSeconds;
}

void PlayerPlaybackCore::setPlayerId(const QString& id)
{
    m_playerId = id;
    m_decoder.setPlayerId(id);
    m_audio.setPlayerId(id);
}

bool PlayerPlaybackCore::open(const MediaSource& source)
{
    return open(source, true);
}

bool PlayerPlaybackCore::open(const MediaSource& source, bool withAudio)
{
    close();

    if (!source.isValid()) {
        if (m_sinks.errorOccurred)
            m_sinks.errorOccurred(QStringLiteral("无效的媒体来源"));
        return false;
    }

    m_source = source;
    m_imageMode = (source.type == MediaSourceType::Image);
    m_duration = 0.0;
    m_presented = 0;
    m_dropped = 0;
    // 轮播切换时保留上一素材末帧，直到新素材首帧呈现再替换。
    if (!m_holdLastFrame)
        m_lastFrame = VideoFrame();
    m_imageFrame = VideoFrame();
    m_needReopen = false;
    stateData_.firstFrameReady = false;
    refreshStateStore();

    if (m_imageMode) {
        const QImage image = loadImageFile(source.path);
        if (image.isNull()) {
            setState(syncplayer::player::PlayerState::Error);
            const QString message = QStringLiteral("无法读取图片: %1").arg(source.displayName);
            spError(QStringLiteral("Media"), message, m_playerId);
            if (m_sinks.errorOccurred)
                m_sinks.errorOccurred(message);
            return false;
        }
        m_imageFrame.image = image;
        m_imageFrame.pts = 0.0;
        m_imageFrame.duration = 0.0;
        m_lastFrame = m_imageFrame;
        m_presented = 1;
        stateData_.firstFrameReady = true;

        setState(syncplayer::player::PlayerState::Playing);
        if (m_sinks.framePresented)
            m_sinks.framePresented(m_imageFrame);
        if (m_sinks.positionChanged)
            m_sinks.positionChanged(0.0, 0.0);
        spInfo(QStringLiteral("Media"),
               QStringLiteral("已加载图片: %1 (%2x%3)")
                   .arg(source.displayName)
                   .arg(image.width())
                   .arg(image.height()),
               m_playerId);
        return true;
    }

    QString error;
    if (!m_decoder.open(source, &error)) {
        setState(syncplayer::player::PlayerState::Error);
        spError(QStringLiteral("Media"), QStringLiteral("%1: %2").arg(source.displayName, error),
                m_playerId);
        if (m_sinks.errorOccurred)
            m_sinks.errorOccurred(error);
        return false;
    }

    // 零长度/时长未知的媒体（如空 WAV、无时长头）统一按 0 上报，避免 UI 收到负数。
    m_duration = qMax(0.0, m_decoder.duration());

    if (m_decoder.hasAudio() && withAudio) {
        if (m_audio.open(48000, 2)) {
            m_audio.setVolume(m_volume);
            m_audio.setMuted(m_muted);
        }
    }
    m_decoder.setAudioTarget(m_audio.isOpen() ? m_audio.sampleRate() : 48000,
                             m_audio.isOpen() ? m_audio.channels() : 2);

    setState(syncplayer::player::PlayerState::Stopped);
    return true;
}

int PlayerPlaybackCore::audioSampleRate() const
{
    return m_audio.isOpen() ? m_audio.sampleRate() : 48000;
}

int PlayerPlaybackCore::audioChannels() const
{
    return m_audio.isOpen() ? m_audio.channels() : 2;
}

bool PlayerPlaybackCore::openAudio()
{
    if (m_audio.isOpen()) {
        return true;
    }
    if (m_imageMode || !m_decoder.hasAudio()) {
        return false;
    }
    if (!m_audio.open(48000, 2)) {
        return false;
    }
    m_audio.setVolume(m_volume);
    m_audio.setMuted(m_muted);
    m_decoder.setAudioTarget(m_audio.sampleRate(), m_audio.channels());
    return true;
}

void PlayerPlaybackCore::close()
{
    stop();
    m_decoder.close();
    m_audio.close();
    m_source = MediaSource();
    m_imageMode = false;
    m_duration = 0.0;
    // 保留末帧期间不清空画面：关闭/切素材后仍显示冻结的上一帧。
    if (!m_holdLastFrame)
        m_lastFrame = VideoFrame();
    m_imageFrame = VideoFrame();
    m_presented = 0;
    m_dropped = 0;
    stateData_.firstFrameReady = false;
    stateData_.positionSeconds = 0.0;
}

void PlayerPlaybackCore::startDecoding(double startPosition)
{
    // 新一次播放从指定位置开始，丢弃上一轮排队中的定位请求
    m_pipeline.clearPendingSeek();
    if (m_seekCoalesceTimer)
        m_seekCoalesceTimer->stop();

    resetFrameQueue();
    m_pipeline.clearAudio();
    m_pipeline.setAudioPaused(m_pipeline.rate() != 1.0);

    // 起播追帧：解码器会从起播点之前的关键帧开始解码，这段音频必须先丢弃，
    // 否则音频设备按实时速率消费会把解码线程拖成 1x，稀疏关键帧素材永远追不上目标点。
    m_startTargetPts = startPosition;
    m_audioPreroll = startPosition > 0.05;
    stateData_.firstFrameReady = false;

    if (!m_decoder.isOpen() || m_needReopen || startPosition > 0.0) {
        m_decoder.close();
        // open() 内部会按 startPosition 定位，必须在打开前设置，否则重开后会从旧位置解码。
        m_decoder.setStartPosition(startPosition);
        QString error;
        if (!m_decoder.open(m_source, &error)) {
            setState(syncplayer::player::PlayerState::Error);
            spError(QStringLiteral("Media"), QStringLiteral("%1: %2").arg(m_source.displayName, error),
                    m_playerId);
            if (m_sinks.errorOccurred)
                m_sinks.errorOccurred(error);
            return;
        }
        m_duration = qMax(0.0, m_decoder.duration());
    }

    m_needReopen = false;
    m_stopping.store(false);
    m_decoder.setAudioTarget(m_audio.isOpen() ? m_audio.sampleRate() : 48000,
                             m_audio.isOpen() ? m_audio.channels() : 2);

    if (!m_pipeline.start(startPosition)) {
        setState(syncplayer::player::PlayerState::Error);
        const QString message = QStringLiteral("解码器启动失败");
        spError(QStringLiteral("Media"), message, m_playerId);
        if (m_sinks.errorOccurred)
            m_sinks.errorOccurred(message);
        return;
    }

    m_pipeline.startClock(startPosition);
    // 从非零位置起播时，解码器从关键帧重放，画面会落后时钟：开启追帧模式，
    // 全速解码（不喂音频）直到追上时钟，避免起播即卡死。
    const bool catchUp = startPosition > 0.05 && m_decoder.hasVideo();
    if (catchUp)
        m_pipeline.beginCatchUp(m_pipeline.wallSeconds());
    else
        m_pipeline.endCatchUp();
    m_clockAnchorPending = !catchUp;
    m_positionEmitTimer.start();
    m_presentTimer->start(presentIntervalMs());
    setState(syncplayer::player::PlayerState::Playing);
    spInfo(QStringLiteral("Media"),
           QStringLiteral("开始播放: %1 (%2, 音频:%3)")
               .arg(m_source.displayName,
                    m_audio.isOpen() ? QStringLiteral("有") : QStringLiteral("无"),
                    m_decoder.hasAudio() ? QStringLiteral("是") : QStringLiteral("否")),
           m_playerId);
}

void PlayerPlaybackCore::play()
{
    if (!m_source.isValid())
        return;

    if (m_imageMode) {
        setState(syncplayer::player::PlayerState::Playing);
        if (m_sinks.framePresented)
            m_sinks.framePresented(m_imageFrame);
        return;
    }

    switch (stateData_.state) {
    case syncplayer::player::PlayerState::Playing:
        return;
    case syncplayer::player::PlayerState::Paused: {
        // 若停在逐帧单步，先退出单步；解码器从当前帧继续连续解码，不跳回关键帧。
        endFrameStepping();
        // 恢复播放：让主时钟从 pausePos 继续走
        const double pausePos = m_pipeline.positionSeconds();
        m_pipeline.startClock(pausePos);
        if (m_pipeline.rate() == 1.0)
            m_pipeline.setAudioPaused(false);
        m_positionEmitTimer.start();
        m_presentTimer->start(presentIntervalMs());
        setState(syncplayer::player::PlayerState::Playing);
        spInfo(QStringLiteral("Media"),
               QStringLiteral("恢复播放: %1").arg(m_source.displayName), m_playerId);
        return;
    }
    case syncplayer::player::PlayerState::Stopped:
    case syncplayer::player::PlayerState::Error:
        break;
    }

    startDecoding(m_pipeline.positionSeconds() > 0.0 ? m_pipeline.positionSeconds() : 0.0);
}

void PlayerPlaybackCore::nudgeClock(double deltaSeconds)
{
    if (stateData_.state != syncplayer::player::PlayerState::Playing ||
        m_pipeline.rate() <= 0.0) {
        return;
    }
    // 正 delta：内容应向前追赶，主时钟基准后移，选帧自然跳到更靠后的帧。
    m_pipeline.nudgeClock(deltaSeconds);
    spInfo(QStringLiteral("Media"),
           QStringLiteral("帧级纠偏: %1ms")
               .arg(deltaSeconds * 1000.0, 0, 'f', 1),
           m_playerId);
}

void PlayerPlaybackCore::playAt(double positionSeconds)
{
    if (!m_source.isValid())
        return;
    if (m_imageMode) {
        play();
        return;
    }
    if (stateData_.state == syncplayer::player::PlayerState::Playing)
        return;
    if (stateData_.state != syncplayer::player::PlayerState::Paused) {
        const double current = m_pipeline.positionSeconds();
        startDecoding(positionSeconds > 0.0
                          ? positionSeconds
                          : (current > 0.0 ? current : 0.0));
        return;
    }

    // 已预热并暂停在锚点：把主时钟重锚到“此刻应处的媒体位置”。
    // 到点起播晚于计划时 target 已按流逝时间前推，首帧会直接跳到目标帧，后续帧回到计划节拍。
    const double target = positionSeconds > 0.0 ? positionSeconds : m_pipeline.positionSeconds();
    m_pipeline.startClock(target);
    // 定点起播必须保留显式锚点，禁止首帧“按 PTS 重新对齐”把整轴拉回落后状态。
    m_clockAnchorPending = false;
    m_startTargetPts = target;
    m_audioPreroll = m_pipeline.isAudioOpen() && target > m_lastFrame.pts + 0.005;
    if (m_pipeline.rate() == 1.0)
        m_pipeline.setAudioPaused(false);
    m_positionEmitTimer.start();
    m_presentTimer->start(presentIntervalMs());
    setState(syncplayer::player::PlayerState::Playing);
    spInfo(QStringLiteral("Media"),
           QStringLiteral("定点起播: %1 (目标 %2s, 当前帧 %3s)")
               .arg(m_source.displayName)
               .arg(target, 0, 'f', 3)
               .arg(m_lastFrame.pts, 0, 'f', 3),
           m_playerId);
}

void PlayerPlaybackCore::pause()
{
    if (m_imageMode || stateData_.state != syncplayer::player::PlayerState::Playing)
        return;

    // pause 时把主时钟基准从 wall-clock-offset 切换为当前 PTS
    const double currentPos = masterClock();
    m_pipeline.pauseClock(currentPos);
    if (m_pipeline.isAudioOpen())
        m_pipeline.setAudioPaused(true);
    m_presentTimer->stop();
    setState(syncplayer::player::PlayerState::Paused);
    spInfo(QStringLiteral("Media"),
           QStringLiteral("暂停播放: %1 (%2s)")
               .arg(m_source.displayName)
               .arg(currentPos, 0, 'f', 2),
           m_playerId);
}

void PlayerPlaybackCore::togglePause()
{
    if (stateData_.state == syncplayer::player::PlayerState::Playing)
        pause();
    else
        play();
}

void PlayerPlaybackCore::stop()
{
    if (stateData_.state == syncplayer::player::PlayerState::Stopped &&
        !m_pipeline.isRunning())
        return;

    QElapsedTimer stopTimer;
    stopTimer.start();

    // 停止后不再执行排队中的定位，避免关闭/切歌阶段又启动解码
    m_pipeline.clearPendingSeek();
    if (m_seekCoalesceTimer)
        m_seekCoalesceTimer->stop();
    // 退出逐帧单步，避免解码线程停在单步等待上。
    endFrameStepping();

    m_stopping.store(true);
    {
        QMutexLocker locker(&m_queueMutex);
        m_queueSpace.wakeAll();
    }

    m_presentTimer->stop();
    const qint64 beforeJoin = stopTimer.elapsed();
    m_pipeline.stop();
    const qint64 joinMs = stopTimer.elapsed() - beforeJoin;
    // 暂停音频设备即可：clear() 会 reset()+start() 重建整条音频流，
    // 切歌/退出时白白拖慢流程（实测数百毫秒）。
    if (m_pipeline.isAudioOpen())
        m_pipeline.setAudioPaused(true);
    resetFrameQueue();

    m_pipeline.stopClock();
    m_clockAnchorPending = false;
    m_startTargetPts = 0.0;
    m_audioPreroll = false;
    m_pipeline.endCatchUp();
    m_presentTimer->stop();
    m_needReopen = true;
    // 轮播切换停止时保留末帧（冻结），真正停止仍清空。
    if (!m_holdLastFrame)
        m_lastFrame = VideoFrame();
    stateData_.firstFrameReady = false;

    setState(syncplayer::player::PlayerState::Stopped);
    if (m_sinks.positionChanged)
        m_sinks.positionChanged(0.0, m_duration);
    const qint64 totalMs = stopTimer.elapsed();
    // 正常停止 < 50ms；超过 200ms 说明退出/切歌路径出现阻塞，记录各阶段便于定位
    if (totalMs >= 200) {
        spWarn(QStringLiteral("Media"),
               QStringLiteral("停止耗时异常: 合计 %1 ms（解码线程 join %2 ms）: %3")
                   .arg(totalMs)
                   .arg(joinMs)
                   .arg(m_source.displayName),
               m_playerId);
    }
    spInfo(QStringLiteral("Media"),
           QStringLiteral("停止播放: %1").arg(m_source.displayName), m_playerId);
}

void PlayerPlaybackCore::clearFrame()
{
    // 轮播切换保留末帧：服务端 Stop 后马上 Prepare 下一项，此时不清屏。
    if (m_holdLastFrame)
        return;
    // 停止/播放结束：丢弃当前画面，交由 UI 清成黑色待机。
    m_lastFrame = VideoFrame();
    {
        QMutexLocker locker(&m_signatureMutex);
        m_presentedSignature.clear();
        m_presentedSignaturePts = -1.0;
    }
    stateData_.firstFrameReady = false;
    if (m_sinks.frameCleared)
        m_sinks.frameCleared();
}

void PlayerPlaybackCore::setHoldLastFrame(bool hold)
{
    if (m_holdLastFrame == hold)
        return;
    m_holdLastFrame = hold;
    // 释放保留且没有新素材接管（已停止/未出首帧）：恢复清黑待机，
    // 覆盖“列表播到末尾不再下发下一项”等真正结束场景。
    if (!hold && !stateData_.firstFrameReady &&
        stateData_.state == syncplayer::player::PlayerState::Stopped) {
        clearFrame();
    }
}

void PlayerPlaybackCore::seek(double seconds)
{
    if (!m_source.isValid() || m_imageMode || m_source.type == MediaSourceType::Device)
        return;
    if (stateData_.state == syncplayer::player::PlayerState::Stopped && !m_decoder.isOpen())
        return;

    double target = qMax(0.0, seconds);
    if (m_duration > 0.0)
        target = qMin(target, m_duration - 0.05);

    // 追帧期间（尤其是关键帧间隔 10s 的 WMV）不能再次 flush：
    // 只记住最新目标，等解码线程追平后由 flushPendingSeek 执行。
    // 合并判定与待执行目标已收口到管线。
    const auto decision = m_pipeline.requestSeek(
        target, m_pipeline.wallSeconds(), m_decoder.isSeeking());
    if (!decision.execute) {
        m_seekCoalesceTimer->start(decision.delayMs);
        return;
    }

    performSeek(target);
}

void PlayerPlaybackCore::seekExact(double seconds)
{
    if (!m_source.isValid() || m_imageMode || m_source.type == MediaSourceType::Device)
        return;
    if (stateData_.state == syncplayer::player::PlayerState::Stopped && !m_decoder.isOpen())
        return;

    double target = qMax(0.0, seconds);
    if (m_duration > 0.0)
        target = qMin(target, m_duration - 0.05);
    // 精确对齐不做节流/合并：目标必须一次到位，否则暂停态加入会停在前一帧。
    m_pipeline.clearPendingSeek();
    performSeek(target, true);
    m_pipeline.noteSeekPerformed(m_pipeline.wallSeconds());
}

void PlayerPlaybackCore::seekToFrame(qint64 frameIndex)
{
    if (!m_source.isValid() || m_imageMode || m_source.type == MediaSourceType::Device)
        return;
    if (stateData_.state == syncplayer::player::PlayerState::Stopped && !m_decoder.isOpen())
        return;

    double seconds = 0.0;
    if (!m_decoder.framePtsSeconds(frameIndex, &seconds))
        return;
    // 与 seekExact 一致：帧号定位必须一次到位，不做节流/合并。
    m_pipeline.clearPendingSeek();
    performSeek(seconds, true);
    m_pipeline.noteSeekPerformed(m_pipeline.wallSeconds());
}

void PlayerPlaybackCore::flushPendingSeek()
{
    if (!m_pipeline.hasPendingSeek())
        return;
    if (stateData_.state == syncplayer::player::PlayerState::Stopped && !m_decoder.isOpen()) {
        m_pipeline.clearPendingSeek();
        return;
    }
    // 仍在追帧：继续等，避免打断正在补齐的解码
    if (m_decoder.isSeeking()) {
        m_seekCoalesceTimer->start(MediaDecodePipeline::kSeekThrottleMs);
        return;
    }

    // 播放中被合并/推迟执行的定位：等待期间时钟仍在前进，由管线按等待时长补正。
    const double target = m_pipeline.takePendingSeek(
        m_pipeline.wallSeconds(),
        stateData_.state == syncplayer::player::PlayerState::Playing,
        m_duration);
    performSeek(target);
}

bool PlayerPlaybackCore::stepFrameForward()
{
    return stepFrameBy(+1);
}

bool PlayerPlaybackCore::stepFrameBackward()
{
    return stepFrameBy(-1);
}

qint64 PlayerPlaybackCore::currentFrameIndex() const
{
    return m_decoder.currentFrameIndex();
}

qint64 PlayerPlaybackCore::frameCount() const
{
    return m_decoder.frameCount();
}

bool PlayerPlaybackCore::stepFrameBy(int direction)
{
    if (direction == 0 || m_imageMode)
        return false;
    // 逐帧只在暂停态可用：播放中逐帧会被时钟立即追平，表现为卡顿或跳帧。
    if (stateData_.state != syncplayer::player::PlayerState::Paused)
        return false;
    if (m_source.type == MediaSourceType::Device || !m_decoder.hasVideo())
        return false;
    if (!m_pipeline.supportsFrameStepping())
        return false;
    // 以当前呈现帧（不是解码器已提前解出的帧）为基准计算目标帧，保证帧号对得上。
    if (m_lastFrame.pts < 0.0)
        return false;

    const qint64 total = m_decoder.frameCount();
    if (total <= 0)
        return false;
    const qint64 current = m_decoder.frameIndexAtPts(m_lastFrame.pts);
    if (current < 0)
        return false;
    const qint64 target = current + direction;
    if (target < 0 || target >= total)
        return false;
    double targetPts = 0.0;
    if (!m_decoder.framePtsSeconds(target, &targetPts))
        return false;

    beginFrameStepping();
    {
        QMutexLocker locker(&m_stepMutex);
        m_stepWaiting = true;
        m_stepTargetIndex = target;
        m_stepTargetPts = targetPts;
    }
    // 已对齐且前进：直接解下一帧，避免每步都从关键帧重解；否则按帧号精确定位。
    bool accepted = false;
    if (direction > 0 && m_stepSynced) {
        accepted = m_pipeline.stepFrame(+1);
    } else {
        accepted = m_pipeline.stepToFrame(target);
        if (accepted)
            m_stepSynced = true;
    }
    if (!accepted) {
        QMutexLocker locker(&m_stepMutex);
        m_stepWaiting = false;
        return false;
    }
    spDebug(QStringLiteral("Media"),
            QStringLiteral("逐帧%1: 帧 %2 → %3（%4 秒）")
                .arg(direction > 0 ? QStringLiteral("前进") : QStringLiteral("后退"))
                .arg(current)
                .arg(target)
                .arg(targetPts, 0, 'f', 3),
            m_playerId);
    return true;
}

void PlayerPlaybackCore::beginFrameStepping()
{
    if (!m_stepping.exchange(true)) {
        // 首次进入：解码器切到单步模式，时钟停走，音频不喂。
        m_decoder.setFrameStepping(true);
        m_pipeline.pauseClock(m_pipeline.positionSeconds());
        m_pipeline.setAudioPaused(true);
        // 暂停时解码器可能已提前解出后续帧，与当前呈现帧不对齐：下一步先做精确定位。
        m_stepSynced = false;
    }
    // 丢弃暂停期间积压的帧，并唤醒可能阻塞在队列上的解码线程。
    {
        QMutexLocker locker(&m_queueMutex);
        m_queue.clear();
        m_backwardSeekGuard = false;
        m_queueSpace.wakeAll();
    }
}

void PlayerPlaybackCore::endFrameStepping()
{
    if (!m_stepping.exchange(false))
        return;
    {
        QMutexLocker locker(&m_stepMutex);
        m_stepWaiting = false;
        m_stepTargetIndex = -1;
        m_stepTargetPts = -1.0;
    }
    m_stepSynced = false;
    // 退出单步：解码器恢复连续解码（从当前帧继续，不回到关键帧）。
    m_decoder.setFrameStepping(false);
    resetFrameQueue();
}

void PlayerPlaybackCore::presentSteppedFrame(const VideoFrame& frame)
{
    m_lastFrame = frame;
    ++m_presented;
    m_lastPresentedWall = m_pipeline.wallSeconds();
    m_lastPresentedLocal = steadySecondsNow();
    // 主时钟贴到当前帧：恢复播放时从这一帧继续，不再跳回关键帧。
    m_pipeline.seekClock(frame.pts);
    m_startTargetPts = frame.pts;
    m_audioPreroll = false;
    stateData_.firstFrameReady = true;
    refreshStateStore();
    if (m_sinks.framePresented)
        m_sinks.framePresented(frame);
    if (m_sinks.positionChanged)
        m_sinks.positionChanged(position(), m_duration);
}

void PlayerPlaybackCore::performSeek(double seconds, bool exact)
{
    // 定位优先：若正处于逐帧单步，先退出单步恢复连续解码，再走原有定位流程。
    endFrameStepping();

    const int mergedRequests = m_pipeline.takeCoalescedSeeks();

    double target = qMax(0.0, seconds);
    if (m_duration > 0.0)
        target = qMin(target, m_duration - 0.05);

    // 记录定位方向：用于区分“快进 / 快退 / 跳转”操作日志
    const double origin = position();
    const QString direction = target > origin + 0.05
                                  ? QStringLiteral("快进")
                                  : target < origin - 0.05 ? QStringLiteral("快退")
                                                           : QStringLiteral("跳转");

    const bool wasPlaying = (stateData_.state == syncplayer::player::PlayerState::Playing);

    // 定位后同样先丢弃目标点之前的音频，直到解码追上目标点（见 onAudioData）。
    m_startTargetPts = target;
    m_audioPreroll = target > 0.05;

    // 大跨度定位（如加入房间时直接跳到主播当前进度）后，解码器要从目标点之前的关键帧
    // 重放，画面会长时间落后时钟。开启追帧模式：期间不丢弃迟到帧、不喂音频。
    if (m_decoder.hasVideo() && std::fabs(target - origin) > 1.0) {
        m_pipeline.beginCatchUp(m_pipeline.wallSeconds());
        m_clockAnchorPending = false;
    }

    m_stopping.store(true);
    {
        QMutexLocker locker(&m_queueMutex);
        m_queueSpace.wakeAll();
    }
    m_presentTimer->stop();
    resetFrameQueue();
    m_pipeline.clearAudio();
    // 轮播切换定位到新素材时保留末帧，等新首帧呈现再替换。
    if (!m_holdLastFrame)
        m_lastFrame = VideoFrame();  // 定位后不再显示定位前的旧画面
    stateData_.firstFrameReady = false;

    // 快退护栏：定位前已在产/在途的帧 PTS 比目标点靠后，进入队首会让呈现一直等到
    // 时钟追上它们（追帧 4s 超时 → 冻屏 5s → 重开解码器）。这里先挡掉这批旧位置帧，
    // 首个不晚于目标点的帧到达后自动解除。
    const bool backward = target < origin - 0.05;
    {
        QMutexLocker locker(&m_queueMutex);
        m_backwardSeekGuard = backward;
        m_backwardSeekTarget = target;
    }

    // 热定位：解码器已打开且容器可复用时，让解码线程就地 av_seek_frame + flush。
    // 不走 close/open，省掉重新打开文件与 find_stream_info 探测（大文件上是主要耗时）
    const bool hotSeek = !m_needReopen && m_decoder.isOpen() && m_pipeline.isRunning();
    if (hotSeek) {
        m_decoder.requestSeek(target, exact);
        m_stopping.store(false);
        m_pipeline.seekClock(target);
        if (wasPlaying)
            m_presentTimer->start(presentIntervalMs());
        refreshStateStore();
        if (m_sinks.positionChanged)
            m_sinks.positionChanged(target, m_duration);
        spInfo(QStringLiteral("Media"),
               QStringLiteral("%1 热定位到 %2 秒（%3%4）")
                   .arg(m_source.displayName)
                   .arg(target, 0, 'f', 2)
                   .arg(direction)
                   .arg(mergedRequests > 0
                            ? QStringLiteral("，合并 %1 次请求").arg(mergedRequests)
                            : QString()),
               m_playerId);
        return;
    }

    m_decoder.close();
    m_stopping.store(false);
    m_needReopen = true;

    if (wasPlaying) {
        // 打开与解码统一交给 startDecoding：它按 startPosition 打开一次并直接解码到目标点。
        startDecoding(target);
    } else {
        // 暂停态：仍保持解码器打开（只打开一次），否则后续再拖动会被
        // “Stopped 且未打开”的守卫直接忽略；播放时按 m_needReopen 从目标点重开
        QString error;
        // 与 startDecoding 一致：定位点必须在 open 前生效。
        m_decoder.setStartPosition(target);
        if (!m_decoder.open(m_source, &error)) {
            setState(syncplayer::player::PlayerState::Error);
            spError(QStringLiteral("Media"), QStringLiteral("定位失败: %1").arg(error),
                    m_playerId);
            if (m_sinks.errorOccurred)
                m_sinks.errorOccurred(error);
            return;
        }
        m_duration = qMax(0.0, m_decoder.duration());
        m_pipeline.seekClock(target);
        setState(syncplayer::player::PlayerState::Stopped);
        if (m_sinks.positionChanged)
            m_sinks.positionChanged(target, m_duration);
    }

    spInfo(QStringLiteral("Media"),
           QStringLiteral("%1 定位到 %2 秒（%3）")
               .arg(m_source.displayName)
               .arg(target, 0, 'f', 2)
               .arg(direction),
           m_playerId);
}

double PlayerPlaybackCore::position() const
{
    if (m_imageMode)
        return 0.0;

    double clock = masterClock();
    if (m_duration > 0.0)
        clock = qBound(0.0, clock, m_duration);
    return clock;
}

void PlayerPlaybackCore::setVolume(int percent)
{
    const int value = qBound(0, percent, 100);
    if (m_volume == value)
        return;
    m_volume = value;
    m_pipeline.setAudioVolume(m_volume);
    if (m_sinks.volumeChanged)
        m_sinks.volumeChanged(m_volume);
    spInfo(QStringLiteral("Media"),
           QStringLiteral("音量调整为 %1%").arg(m_volume), m_playerId);
}

void PlayerPlaybackCore::setMuted(bool muted)
{
    if (m_muted == muted)
        return;
    m_muted = muted;
    m_pipeline.setAudioMuted(muted);
    if (m_sinks.mutedChanged)
        m_sinks.mutedChanged(muted);
    spInfo(QStringLiteral("Media"),
           QStringLiteral("静音%1").arg(muted ? QStringLiteral("开启") : QStringLiteral("关闭")),
           m_playerId);
}

void PlayerPlaybackCore::setRate(double rate)
{
    rate = qBound(0.25, rate, 4.0);
    if (qFuzzyCompare(m_pipeline.rate(), rate))
        return;

    // rate 切换：管线内部按当前位置重算基准，保证主时钟连续
    if (m_pipeline.isClockRunning()) {
        m_pipeline.setRate(rate);
        return;
    }

    const double previous = m_pipeline.rate();
    m_pipeline.setRate(rate);

    if (m_pipeline.isAudioOpen()) {
        if (rate == 1.0) {
            // 恢复 1x：清空旧队列并由后续音频帧重建时钟基准
            m_pipeline.clearAudio();
            m_pipeline.setAudioPaused(stateData_.state != syncplayer::player::PlayerState::Playing);
        } else {
            // 非 1x：暂停音频，交给缩放后的墙钟驱动视频
            m_pipeline.clearAudio();
            m_pipeline.setAudioPaused(true);
        }
    }

    spInfo(QStringLiteral("Media"),
           QStringLiteral("%1 倍速 %2x → %3x")
               .arg(m_source.displayName)
               .arg(previous, 0, 'f', 2)
               .arg(rate, 0, 'f', 2),
           m_playerId);
    if (m_sinks.rateChanged)
        m_sinks.rateChanged(m_pipeline.rate());
}

void PlayerPlaybackCore::onPresentTimer()
{
    if (m_imageMode || stateData_.state != syncplayer::player::PlayerState::Playing) {
        return;
    }

    const double clock = masterClock();
    const double wallNow = m_pipeline.wallSeconds();

    // 画面冻结自愈：播放中超过 2 秒没有新帧（如定位后解码线程被队列卡住），
    // 就地重开解码器并从当前位置继续，避免“进度条在走、画面不动”。
    if (m_decoder.hasVideo() && m_presented > 0) {
        if (m_lastPresentedWall < 0.0) {
            m_lastPresentedWall = wallNow;
        }
        if (wallNow - m_lastPresentedWall > 5.0 &&
            (m_lastFrozenRecoveryWall < 0.0 || wallNow - m_lastFrozenRecoveryWall >= 6.0)) {
            m_lastFrozenRecoveryWall = wallNow;
            if (!syncplayer::sdk::gates::allow(
                    syncplayer::sdk::gates::Gate::FrozenRecoveryReopen,
                                   "画面冻结自愈重开解码器",
                                   m_source.displayName.toStdString())) {
                // 门控关闭：跳过自愈，保留当前状态等待人工/后续判定。
            } else {
            ++m_frozenRecoveryCount;
            const double target = position();
            spWarn(QStringLiteral("Media"),
                   QStringLiteral("%1 画面 %2 秒未更新，重新打开解码器自愈（第 %3 次，位置 %4 秒）")
                       .arg(m_source.displayName)
                       .arg(wallNow - m_lastPresentedWall, 0, 'f', 1)
                       .arg(m_frozenRecoveryCount)
                       .arg(target, 0, 'f', 2),
                   m_playerId);
            m_stopping.store(true);
            {
                QMutexLocker locker(&m_queueMutex);
                m_queue.clear();
                m_queueSpace.wakeAll();
            }
            m_presentTimer->stop();
            m_decoder.close();
            m_stopping.store(false);
            m_needReopen = true;
            m_lastPresentedWall = wallNow;
            startDecoding(target);
            return;
            }
        }
    }

    VideoFrame candidate;
    bool hasCandidate = false;
    {
        QMutexLocker locker(&m_queueMutex);
        if (m_source.type == MediaSourceType::Device) {
            // 采集设备：时间戳来自系统时钟，与播放时钟无关，不能按 pts 排队呈现。
            // 直接取最新一帧并丢弃积压，既避免延迟累积，也保证暂停恢复后立即出画面。
            if (!m_queue.isEmpty()) {
                candidate = m_queue.last();
                m_dropped += m_queue.size() - 1;
                m_queue.clear();
                hasCandidate = true;
            }
        } else {
            const bool catchUp = m_pipeline.isCatchingUp();
            while (!m_queue.isEmpty()) {
                const VideoFrame frame = m_queue.first();
                if (frame.pts > clock + 0.005)
                    break;
                m_queue.removeFirst();

                // 落后超过 100ms 的帧直接丢弃，保证呈现不与音频脱节；
                // 追帧期间例外：关键帧重放的帧本来就落后，按快进直接呈现。
                if (!catchUp && frame.pts + frame.duration + lateFrameToleranceSeconds() < clock) {
                    ++m_dropped;
                    continue;
                }
                candidate = frame;
                hasCandidate = true;
            }
            if (catchUp && (hasCandidate || m_pipeline.catchUpTimedOut(wallNow))) {
                const bool caughtUp = hasCandidate && candidate.pts + 0.12 >= clock;
                const bool timedOut = m_pipeline.catchUpTimedOut(wallNow);
                if (caughtUp || timedOut) {
                    m_pipeline.endCatchUp();
                    m_audioPreroll = false;
                    m_clockAnchorPending = false;
                    spInfo(QStringLiteral("Media"),
                           QStringLiteral("%1 追帧完成：画面 %2 秒，时钟 %3 秒%4")
                               .arg(m_source.displayName)
                               .arg(hasCandidate ? candidate.pts : -1.0, 0, 'f', 2)
                               .arg(clock, 0, 'f', 2)
                               .arg(timedOut ? QStringLiteral("（超时兜底）") : QString()),
                           m_playerId);
                }
            }
        }
        m_queueSpace.wakeAll();
    }

    if (hasCandidate) {
        if (m_clockAnchorPending) {
            m_clockAnchorPending = false;
            if (candidate.pts + 0.5 < clock) {
                m_pipeline.seekClock(candidate.pts);
            }
        }
        m_lastFrame = candidate;
        ++m_presented;
        m_lastPresentedWall = m_pipeline.wallSeconds();
        m_lastPresentedLocal = steadySecondsNow();
        stateData_.firstFrameReady = true;
        refreshStateStore();
        if (m_sinks.framePresented)
            m_sinks.framePresented(candidate);
    }

    // 诊断：按“画面上每跨 2 秒 pts”记录一次（两端同一内容帧对齐，签名可比对）；
    // 若 4 秒没有新帧（卡顿/停住）也强制记录一次，便于定位“进度走、画面停”。
    constexpr double kDiagStepSeconds = 2.0;
    const long long diagSlot = m_lastFrame.pts >= 0.0
        ? static_cast<long long>(m_lastFrame.pts / kDiagStepSeconds)
        : -1;
    const bool slotAdvanced = diagSlot >= 0 && diagSlot != m_presentDiagSlot;
    const bool stalled = m_presentDiagTimer.isValid() && m_presentDiagTimer.elapsed() >= 4000;
    if (slotAdvanced || stalled) {
        m_presentDiagSlot = diagSlot;
        m_presentDiagTimer.restart();
        int queueSize = 0;
        double frontPts = -1.0;
        // 画面签名：对当前显示帧做 8x8 灰度采样，用同一时刻不同端的签名比对
        // 是否播放的是“同一帧内容”，用于区分“同步偏差”与“片源/文件不同”。
        QString signature;
        {
            // GPU 直绘优先用渲染层回传的呈现面签名（与离屏路径同口径、同呈现内容），
            // 仅在其对应帧与当前帧相差 ≤300 ms 时采用。
            QMutexLocker locker(&m_signatureMutex);
            if (!m_presentedSignature.isEmpty()
                && std::abs(m_presentedSignaturePts - m_lastFrame.pts) <= 0.30) {
                signature = m_presentedSignature;
            }
        }
        if (signature.isEmpty() && !m_lastFrame.image.isNull()) {
            const QImage small = m_lastFrame.image.scaled(8, 8, Qt::IgnoreAspectRatio,
                                                          Qt::FastTransformation);
            for (int y = 0; y < 8; ++y) {
                for (int x = 0; x < 8; ++x) {
                    signature += QString::number(qGray(small.pixel(x, y)) >> 4, 16);
                }
            }
        } else if (signature.isEmpty() && m_lastFrame.yuvFrame != nullptr) {
            // GPU 直绘没有 CPU RGB，改用 Y/UV 采样换算灰度，两端仍可比较画面是否一致。
            const AVFrame* yuv = static_cast<const AVFrame*>(m_lastFrame.yuvFrame.get());
#if defined(Q_OS_LINUX)
            if (yuv != nullptr && yuv->format == AV_PIX_FMT_DRM_PRIME) {
                signature = dmabufSignature(yuv);
            } else
#endif
            if (yuv != nullptr && yuv->data[0] != nullptr && yuv->width >= 8 && yuv->height >= 8) {
                for (int y = 0; y < 8; ++y) {
                    const uint8_t* row =
                        yuv->data[0] + qint64(yuv->height * y / 8) * yuv->linesize[0];
                    for (int x = 0; x < 8; ++x) {
                        signature += QString::number(row[yuv->width * x / 8] >> 4, 16);
                    }
                }
            }
        }
        {
            QMutexLocker locker(&m_queueMutex);
            queueSize = m_queue.size();
            if (!m_queue.isEmpty()) {
                frontPts = m_queue.first().pts;
            }
        }
        const FFmpegDecoder::ConvertStats convert = m_decoder.takeConvertStats();
        const double convertAvgMs = convert.frames > 0
            ? double(convert.totalUs) / 1000.0 / double(convert.frames)
            : 0.0;
        const double transferAvgMs = convert.frames > 0
            ? double(convert.transferTotalUs) / 1000.0 / double(convert.frames)
            : 0.0;
        spDebug(QStringLiteral("Media"),
                QStringLiteral("%1 呈现诊断: 队列=%2 队首pts=%3 时钟=%4 已呈现=%5 音频队列=%6 画面pts=%7 画面签名=%8 转换=%9ms/帧(最大 %10ms，%11 帧) 回读=%16ms/帧(最大 %17ms) 模式=%18 输出=%12x%13 源=%14x%15")
                    .arg(m_source.displayName)
                    .arg(queueSize)
                    .arg(frontPts, 0, 'f', 2)
                    .arg(clock, 0, 'f', 2)
                    .arg(m_presented)
                    .arg(m_pipeline.audioQueuedBytes())
                    .arg(m_lastFrame.pts, 0, 'f', 2)
                    .arg(signature)
                    .arg(convertAvgMs, 0, 'f', 2)
                    .arg(double(convert.maxUs) / 1000.0, 0, 'f', 2)
                    .arg(convert.frames)
                    .arg(convert.output.width())
                    .arg(convert.output.height())
                    .arg(convert.source.width())
                    .arg(convert.source.height())
                    .arg(transferAvgMs, 0, 'f', 2)
                    .arg(double(convert.transferMaxUs) / 1000.0, 0, 'f', 2)
                    .arg(convert.gpu ? QStringLiteral("GPU") : QStringLiteral("CPU")),
                m_playerId);
    }

    if (!m_positionEmitTimer.isValid() || m_positionEmitTimer.elapsed() >= 200) {
        m_positionEmitTimer.restart();
        refreshStateStore();
        if (m_sinks.positionChanged)
            m_sinks.positionChanged(position(), m_duration);
    }
}

void PlayerPlaybackCore::onVideoFrame(const VideoFrame& frame)
{
    if (m_stopping.load())
        return;

    // 单步期间：只接受目标帧并直接呈现；其余帧（含进入单步前解码器在途的旧帧）丢弃。
    if (m_stepping.load()) {
        bool matches = false;
        {
            QMutexLocker stepLocker(&m_stepMutex);
            const double tolerance =
                qMax(frame.duration > 0.0 ? frame.duration * 0.5 : 0.0, 0.001);
            matches = m_stepWaiting && m_stepTargetPts >= 0.0
                && std::fabs(frame.pts - m_stepTargetPts) <= tolerance;
            if (matches)
                m_stepWaiting = false;
        }
        if (!matches)
            return;
        presentSteppedFrame(frame);
        return;
    }

    QMutexLocker locker(&m_queueMutex);
    QElapsedTimer waitTimer;
    waitTimer.start();
    // 队列按像素预算限深：4K 全尺寸单帧 33MB，只给 3 帧会导致绘制一次抖动就
    // 反压解码线程（日志「解码线程等待呈现队列」）。160MB 预算内最少 3 帧、
    // 最多 m_maxQueue 帧；缩放到显示尺寸后单帧更小，队列自然恢复到 8 帧。
    constexpr qint64 kQueueByteBudget = 160LL << 20;
    // 单帧占用 = 显示图 + 快照用的源帧引用（4K NV12 约 12MB）
    const qint64 frameBytes =
        qMax<qint64>(1, frame.image.sizeInBytes() + frame.sourceBytes);
    const int capacity = int(qBound<qint64>(3, kQueueByteBudget / frameBytes, m_maxQueue));
    while (m_queue.size() >= capacity && !m_stopping.load()) {
        // 限流：队列满时阻塞解码线程，等待呈现线程消费
        m_queueSpace.wait(&m_queueMutex, 100);
    }
    if (waitTimer.elapsed() > 500) {
        const qint64 waitMs = waitTimer.elapsed();
        double frontPts = -1.0;
        if (!m_queue.isEmpty()) {
            frontPts = m_queue.first().pts;
        }
        // 队列已清空且长时间阻塞：多为预热实例暂停消费造成的“停靠”，
        // 不是呈现端卡顿，降级为 DEBUG，避免切素材时刷出数十万毫秒的 WARN。
        if (m_queue.isEmpty() && waitMs > 5000) {
            spDebug(QStringLiteral("Media"),
                    QStringLiteral("%1 解码线程停靠 %2 ms（预热实例未启用）")
                        .arg(m_source.displayName)
                        .arg(waitMs),
                    m_playerId);
        } else {
            spWarn(QStringLiteral("Media"),
                   QStringLiteral("%1 解码线程等待呈现队列 %2 ms（队列=%3 队首pts=%4 时钟=%5）")
                       .arg(m_source.displayName)
                       .arg(waitMs)
                       .arg(m_queue.size())
                       .arg(frontPts, 0, 'f', 2)
                       .arg(masterClock(), 0, 'f', 2),
                   m_playerId);
        }
    }
    if (m_stopping.load())
        return;
    // 快退后丢弃旧位置帧（只保留目标点及之前的帧），避免其占据队首导致呈现停摆。
    if (m_backwardSeekGuard) {
        constexpr double kStaleSlack = 0.05;
        if (frame.pts > m_backwardSeekTarget + kStaleSlack) {
            return;
        }
        m_backwardSeekGuard = false;
    }
    m_queue.append(frame);
}

void PlayerPlaybackCore::onAudioData(const std::vector<uint8_t>& data, double pts, double duration)
{
    if (m_stopping.load() || data.empty())
        return;

    // 逐帧单步期间不喂音频：解码器单步分支也不会产出音频，这里再兜一层。
    if (m_stepping.load())
        return;

    // 追帧期间只丢弃“起播点之前”的音频：这段若喂入会被音频设备按实时速率消费，
    // 把解码线程拖成 1x，关键帧稀疏的素材永远追不上目标点。
    // 一旦解码越过起播点就必须立刻喂音频——否则要等整段追帧结束才出声。
    if (m_pipeline.isCatchingUp() && pts + 0.05 < m_startTargetPts)
        return;

    // 追帧阶段丢弃目标点之前的音频。
    if (m_audioPreroll) {
        if (pts + 0.05 < m_startTargetPts)
            return;
        m_audioPreroll = false;
    }

    // 向外部消费者（波形可视化等）暴露原始 PCM，不受倍速限制。
    // 用 audioSampleRate()/audioChannels()：音频输出未打开时回退到解码器的输出目标 48000/2。
    if (m_sinks.audioData) {
        m_sinks.audioData(QByteArray(reinterpret_cast<const char*>(data.data()),
                                     int(data.size())),
                          audioSampleRate(), audioChannels(), pts, duration);
    }

    if (!m_pipeline.isAudioOpen())
        return;

    // 非 1x 倍速时音频输出暂停：丢弃音频数据，避免队列堆积并与视频时钟脱节
    if (m_pipeline.rate() != 1.0)
        return;

    // 音频回压：队列超过约 500ms 时暂停喂入，避免内存无限增长
    const int limit = qMax(1, m_pipeline.audioBytesPerSecond() / 2);
    while (!m_stopping.load() && m_pipeline.audioQueuedBytes() > limit)
        QThread::msleep(15);

    if (m_stopping.load())
        return;
    m_pipeline.writeAudio(data.data(), int(data.size()), pts, duration);
}

void PlayerPlaybackCore::onDecodeFinished()
{
    if (m_stopping.load())
        return;

    QMetaObject::invokeMethod(this, [this]() {
        if (!m_stopping.load())
            handleFinishOnGuiThread();
    }, Qt::QueuedConnection);
}

void PlayerPlaybackCore::handleFinishOnGuiThread()
{
    m_presentTimer->stop();

    {
        QMutexLocker locker(&m_queueMutex);
        m_queue.clear();
        m_queueSpace.wakeAll();
    }
    // 播放结束不再保留末帧：清屏进入黑色待机，并把位置归零，
    // 下次起播从素材开头（0 帧）开始，而不是停在结尾画面。
    // 轮播切换（holdLastFrame）例外：保留末帧冻结，等下一项首帧覆盖。
    if (!m_holdLastFrame) {
        m_lastFrame = VideoFrame();
    }
    m_pipeline.stopClock();
    m_needReopen = true;
    stateData_.firstFrameReady = false;
    setState(syncplayer::player::PlayerState::Stopped);
    if (m_sinks.positionChanged)
        m_sinks.positionChanged(0.0, m_duration);
    if (!m_holdLastFrame && m_sinks.frameCleared)
        m_sinks.frameCleared();
    if (m_sinks.finished)
        m_sinks.finished();
}

void PlayerPlaybackCore::onDecodeError(const QString& message)
{
    QMetaObject::invokeMethod(this, [this, message]() {
        if (m_stopping.load())
            return;
        m_presentTimer->stop();
        m_pipeline.stopClock();
        m_needReopen = true;
        setState(syncplayer::player::PlayerState::Error);
        spError(QStringLiteral("Media"), QStringLiteral("%1: %2").arg(m_source.displayName, message),
                m_playerId);
        if (m_sinks.errorOccurred)
            m_sinks.errorOccurred(message);
    }, Qt::QueuedConnection);
}

void PlayerPlaybackCore::resetFrameQueue()
{
    QMutexLocker locker(&m_queueMutex);
    m_queue.clear();
    m_backwardSeekGuard = false;
    m_queueSpace.wakeAll();
    // 重置“最近一次出画时间”：否则暂停超过 5 秒再起播时，
    // 首个呈现节拍会把旧时间戳当成“画面冻结”，误触发解码器重开（4K 上表现为黑屏很久）。
    if (m_lastPresentedWall >= 0.0) {
        m_lastPresentedWall = m_pipeline.wallSeconds();
    }
}

double PlayerPlaybackCore::masterClock() const
{
    // 主时钟公式已收口到管线：走钟时 (now - base) * rate，否则返回 base。
    return m_pipeline.positionSeconds();
}

void PlayerPlaybackCore::setState(syncplayer::player::PlayerState state)
{
    if (stateData_.state == state)
        return;
    stateData_.state = state;
    refreshStateStore();
    if (m_sinks.stateChanged)
        m_sinks.stateChanged(state);
}

void PlayerPlaybackCore::refreshStateStore()
{
    // 时钟质量：无音轨或音频设备未开时按墙钟视为健康；有音频时钟时以音频时钟可用为准。
    const bool audioTimed = m_decoder.hasAudio() && m_audio.isOpen();
    stateData_.clockQualityOk = audioTimed ? m_pipeline.hasAudioClock() : true;
    stateData_.positionSeconds = position();
}
