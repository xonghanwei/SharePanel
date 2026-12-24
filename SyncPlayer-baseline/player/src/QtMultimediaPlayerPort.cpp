// [SYNCPLAYER v2-gpu] 修改文件：视频输出改由 IVideoOutput 抽象层提供。
// 原始版本见 SyncPlayer-baseline/player/src/QtMultimediaPlayerPort.cpp。
#include "syncplayer/player/QtMultimediaPlayerPort.h"
#include "syncplayer/player/FfmpegSoftPlayerPort.h"
#include "syncplayer/player/IVideoOutput.h"
#include "syncplayer/player/NativeSurfacePlayerPort.h"

#include <QDebug>
#include <QImage>
#include <QMediaPlayer>
#include <QString>
#include <QUrl>
#include <QWidget>

#include <chrono>
#include <utility>

namespace syncplayer::player {
namespace {

protocol::MonoUs steadyNowUs()
{
    using namespace std::chrono;
    return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
}

} // namespace

struct QtMultimediaPlayerPort::Impl {
    Impl(ClockFn local, ClockFn host, QtMultimediaPlayerConfig cfg, QObject* context)
        : localNow(std::move(local))
        , hostNow(std::move(host))
        , config(cfg)
        , context(context)
    {
        if (!localNow) {
            localNow = [] { return steadyNowUs(); };
        }
        if (!hostNow) {
            hostNow = localNow;
        }

        // A1：原生 MediaCodec -> Surface 直出。此模式下 QMediaPlayer 不参与播放，
        // 所有 IPlayerPort 调用都委托给 NativeSurfacePlayerPort。
        if (config.videoStrategy == VideoOutputStrategy::NativeSurface) {
            createNativePort();
        }

        VideoOutputConfig voConfig;
        voConfig.strategy = config.videoStrategy;
        voConfig.preferGpu = config.gpuVideoOutput;
        voConfig.grabMaxWidth = config.grabMaxWidth;
        voConfig.maxFps = config.maxFps;
        videoOutput = createVideoOutput(voConfig, context);
        videoOutput->attach(&player, context);
        // 帧 PTS 反馈：同步器据此计算真实呈现位置，避免粗粒度 position() 误判。
        videoOutput->setFramePresentHandler(
            [this](std::int64_t ptsUs, std::int64_t presentMonoUs) {
                status.lastFramePtsUs =
                    ptsUs > 0 ? static_cast<protocol::PositionUs>(ptsUs) : 0;
                status.lastFramePresentUs =
                    presentMonoUs > 0 ? static_cast<protocol::MonoUs>(presentMonoUs) : 0;
                ++status.presentedFrames;
                if (!loggedPts_) {
                    loggedPts_ = true;
                    qInfo() << "first frame PTS" << ptsUs
                            << "presentMono" << presentMonoUs;
                }
            });

        QObject::connect(&player, &QMediaPlayer::durationChanged, context,
                         [this](qint64 durationMs) {
                             status.durationUs = durationMs > 0
                                 ? static_cast<protocol::PositionUs>(durationMs) * 1000
                                 : 0;
                         });
        QObject::connect(&player, &QMediaPlayer::mediaStatusChanged, context,
                         [this](QMediaPlayer::MediaStatus value) {
                             onMediaStatus(value);
                         });
        QObject::connect(&player, &QMediaPlayer::stateChanged, context,
                         [this](QMediaPlayer::State value) { onState(value); });
        QObject::connect(&player, &QMediaPlayer::positionChanged, context,
                         [this](qint64 positionMs) { onPosition(positionMs); });
        QObject::connect(&player, QOverload<QMediaPlayer::Error>::of(&QMediaPlayer::error),
                         context, [this](QMediaPlayer::Error) {
                             fail(player.errorString());
                         });
    }

    // 硬解实例按需重建：偶发解码器异常降级到软解后，下一轮仍应重新尝试硬解，
    // 否则一次临时故障会让 4K 永久走软解（软解 4K 实际起不来，表现为永久黑屏）。
    void createNativePort()
    {
        NativeSurfacePlayerConfig nativeConfig;
        nativeConfig.localNow = localNow;
        nativeConfig.hostNow = hostNow;
        nativeConfig.prepareTimeoutMs = config.prepareTimeoutMs;
        nativePort = std::make_unique<NativeSurfacePlayerPort>(
            std::move(nativeConfig), context);
        if (listener != nullptr) {
            nativePort->setListener(listener);
        }
    }

    ~Impl()
    {
        player.stop();
        if (videoOutput) {
            videoOutput->detach(&player);
            videoOutput.reset();
        }
    }

    void setState(sdk::PlayerPortState next)
    {
        if (status.state == next) {
            return;
        }
        status.state = next;
        if (listener != nullptr) {
            listener->onPlayerStateChanged(next, status.positionUs);
        }
    }

    void fail(const QString& message)
    {
        preRolling = false;
        startPending = false;
        stopping = false;
        prepared = false;
        started = false;
        player.stop();
        status.firstFrameReady = false;
        status.audioAvailable = false;
        status.clockQualityOk = false;
        if (listener != nullptr) {
            listener->onPlayerError(message.toStdString());
        }
        setState(sdk::PlayerPortState::Error);
    }

    void beginPreroll()
    {
        if (preRolling) {
            return;
        }
        preRolling = true;
        prepareStartedAtUs = localNow();
        player.setPosition(static_cast<qint64>(startPositionUs / 1000));
        player.play();
    }

    void finishPreroll()
    {
        preRolling = false;
        player.pause();
        player.setPosition(static_cast<qint64>(startPositionUs / 1000));
        status.positionUs = startPositionUs;
        // 位置已真实推进，说明媒体已解码并呈现；Qt 未提供逐帧/音频设备级探针。
        status.firstFrameReady = true;
        status.audioAvailable = true;
        status.clockQualityOk = true;
        prepared = true;
        setState(sdk::PlayerPortState::Ready);
    }

    void doStart()
    {
        startPending = false;
        player.setPosition(static_cast<qint64>(startPositionUs / 1000));
        player.play();
        started = true;
        status.positionUs = startPositionUs;
        setState(sdk::PlayerPortState::Playing);
    }

    void onMediaStatus(QMediaPlayer::MediaStatus value)
    {
        if (value == QMediaPlayer::InvalidMedia) {
            fail(player.errorString().isEmpty() ? QStringLiteral("媒体无效")
                                                : player.errorString());
            return;
        }
        if (status.state == sdk::PlayerPortState::Preparing && !preRolling &&
            (value == QMediaPlayer::LoadedMedia || value == QMediaPlayer::BufferedMedia)) {
            beginPreroll();
        }
    }

    void onState(QMediaPlayer::State value)
    {
        if (value == QMediaPlayer::StoppedState && stopping) {
            stopping = false;
            prepared = false;
            started = false;
            status.positionUs = 0;
            status.firstFrameReady = false;
            status.audioAvailable = false;
            status.clockQualityOk = false;
            setState(sdk::PlayerPortState::Stopped);
            return;
        }
        if (value == QMediaPlayer::PlayingState && started) {
            setState(sdk::PlayerPortState::Playing);
        }
    }

    void onPosition(qint64 positionMs)
    {
        if (positionMs >= 0) {
            status.positionUs = static_cast<protocol::PositionUs>(positionMs) * 1000;
        }
        if (preRolling &&
            status.positionUs >= startPositionUs + config.prerollUs) {
            finishPreroll();
        }
    }

    void tick()
    {
        const protocol::MonoUs now = localNow();
        if (status.state == sdk::PlayerPortState::Preparing &&
            now >= prepareStartedAtUs &&
            now - prepareStartedAtUs > protocol::MonoUs(config.prepareTimeoutMs) * 1000) {
            fail(QStringLiteral("媒体预热超时"));
            return;
        }
        if (startPending && hostNow() >= startAtHostMonoUs) {
            doStart();
        }
        if (stopping && now >= stopStartedAtUs &&
            now - stopStartedAtUs > protocol::MonoUs(config.stopTimeoutMs) * 1000) {
            stopping = false;
            prepared = false;
            started = false;
            status.positionUs = 0;
            setState(sdk::PlayerPortState::Stopped);
        }
        // 平滑纠偏窗口到期后恢复常速，避免长期变速造成音画漂移。
        if (nudgeUntilUs_ != 0 && now >= nudgeUntilUs_) {
            player.setPlaybackRate(1.0);
            nudgeUntilUs_ = 0;
        }
    }

    bool nudgeClock(std::int64_t deltaUs)
    {
        if (status.state != sdk::PlayerPortState::Playing || stopping) {
            return false;
        }
        if (deltaUs == 0) {
            return true;
        }
        // 在 300ms 窗口内平滑补回偏差：rate = 1 + delta/window。
        // 限制在 [0.75, 1.25]，避免明显变调/卡顿。
        constexpr std::int64_t kWindowUs = 300'000;
        const double correction =
            static_cast<double>(deltaUs) / static_cast<double>(kWindowUs);
        double rate = 1.0 + correction;
        if (rate < 0.75) rate = 0.75;
        if (rate > 1.25) rate = 1.25;
        player.setPlaybackRate(rate);
        nudgeUntilUs_ = localNow() + kWindowUs;
        if (!loggedNudge_) {
            loggedNudge_ = true;
            qInfo() << "nudgeClock first" << deltaUs << "rate" << rate;
        }
        return true;
    }

    ClockFn localNow;
    ClockFn hostNow;
    QtMultimediaPlayerConfig config;
    QObject* context = nullptr;

    QMediaPlayer player;
    std::unique_ptr<IVideoOutput> videoOutput;
    std::unique_ptr<NativeSurfacePlayerPort> nativePort;
    std::unique_ptr<FfmpegSoftPlayerPort> softPort;
    sdk::IPlayerPort* nativeLikePort() const
    {
        return nativePort ? static_cast<sdk::IPlayerPort*>(nativePort.get())
                          : static_cast<sdk::IPlayerPort*>(softPort.get());
    }
    sdk::IPlayerPortListener* listener = nullptr;
    sdk::PlayerPortStatus status;

    protocol::PositionUs startPositionUs = 0;
    protocol::MonoUs startAtHostMonoUs = 0;
    protocol::MonoUs prepareStartedAtUs = 0;
    protocol::MonoUs stopStartedAtUs = 0;
    bool prepared = false;
    bool started = false;
    bool preRolling = false;
    bool startPending = false;
    bool stopping = false;
    protocol::MonoUs nudgeUntilUs_ = 0;
    bool loggedNudge_ = false;
    bool loggedPts_ = false;
};

QtMultimediaPlayerPort::QtMultimediaPlayerPort(ClockFn localNow,
                                               ClockFn hostNow,
                                               QtMultimediaPlayerConfig config,
                                               QObject* parent)
    : QObject(parent)
    , impl_(std::make_unique<Impl>(
          std::move(localNow), std::move(hostNow), config, this))
{
}

QtMultimediaPlayerPort::~QtMultimediaPlayerPort() = default;

void QtMultimediaPlayerPort::setListener(sdk::IPlayerPortListener* listener)
{
    impl_->listener = listener;
    if (impl_->nativeLikePort()) {
        impl_->nativeLikePort()->setListener(listener);
    }
}

bool QtMultimediaPlayerPort::prepare(const std::string& materialPath,
                                     protocol::PositionUs startPositionUs)
{
#ifdef Q_OS_ANDROID
    // 上一轮曾降级到软解：新一次预热重新建硬解实例再试一次。
    // 解码器偶发 OMX 错误不应让 4K 永久走软解（软解 4K 实际起不来）。
    if (!impl_->nativePort && impl_->softPort &&
        impl_->config.videoStrategy == VideoOutputStrategy::NativeSurface &&
        !materialPath.empty()) {
        impl_->softPort.reset();
        impl_->createNativePort();
    }
#endif
    if (impl_->nativePort) {
        if (impl_->nativePort->prepare(materialPath, startPositionUs)) {
            return true;
        }
        qWarning() << "native decoder failed, falling back to FFmpeg soft decode";
        impl_->nativePort.reset();
        FfmpegSoftPlayerConfig softConfig;
        softConfig.localNow = impl_->localNow;
        softConfig.hostNow = impl_->hostNow;
        impl_->softPort = std::make_unique<FfmpegSoftPlayerPort>(std::move(softConfig));
        impl_->softPort->setListener(impl_->listener);
    }
    if (impl_->softPort) {
        return impl_->softPort->prepare(materialPath, startPositionUs);
    }
    if (materialPath.empty()) {
        impl_->fail(QStringLiteral("素材路径为空"));
        return false;
    }

    impl_->prepared = false;
    impl_->started = false;
    impl_->preRolling = false;
    impl_->startPending = false;
    impl_->stopping = false;
    impl_->startPositionUs = startPositionUs;
    impl_->startAtHostMonoUs = 0;
    impl_->prepareStartedAtUs = impl_->localNow();
    impl_->loggedPts_ = false;
    impl_->status = {};
    impl_->status.state = sdk::PlayerPortState::Preparing;
    impl_->status.positionUs = startPositionUs;
    if (impl_->listener != nullptr) {
        impl_->listener->onPlayerStateChanged(sdk::PlayerPortState::Preparing,
                                              startPositionUs);
    }

    impl_->player.setMedia(
        QUrl::fromLocalFile(QString::fromStdString(materialPath)));
    impl_->player.setPosition(static_cast<qint64>(startPositionUs / 1000));
    return true;
}

bool QtMultimediaPlayerPort::start(protocol::PositionUs positionUs,
                                   protocol::MonoUs startAtHostMonoUs)
{
    if (impl_->nativeLikePort()) {
        return impl_->nativeLikePort()->start(positionUs, startAtHostMonoUs);
    }
    if (!impl_->prepared || impl_->status.state != sdk::PlayerPortState::Ready) {
        return false;
    }
    impl_->startPositionUs = positionUs;
    impl_->startAtHostMonoUs = startAtHostMonoUs;
    if (startAtHostMonoUs != 0 &&
        impl_->hostNow() + 1000 < startAtHostMonoUs) {
        impl_->startPending = true;
        return true;
    }
    impl_->doStart();
    return true;
}

bool QtMultimediaPlayerPort::nudgeClock(std::int64_t deltaUs)
{
    if (impl_->nativeLikePort()) {
        return impl_->nativeLikePort()->nudgeClock(deltaUs);
    }
    return impl_->nudgeClock(deltaUs);
}

bool QtMultimediaPlayerPort::pause()
{
    if (impl_->nativeLikePort()) {
        return impl_->nativeLikePort()->pause();
    }
    if (impl_->status.state != sdk::PlayerPortState::Playing) {
        return false;
    }
    impl_->player.pause();
    impl_->setState(sdk::PlayerPortState::Paused);
    return true;
}

bool QtMultimediaPlayerPort::resume()
{
    if (impl_->nativeLikePort()) {
        return impl_->nativeLikePort()->resume();
    }
    if (impl_->status.state != sdk::PlayerPortState::Paused) {
        return false;
    }
    impl_->player.play();
    impl_->setState(sdk::PlayerPortState::Playing);
    return true;
}

bool QtMultimediaPlayerPort::seek(protocol::PositionUs positionUs)
{
    if (impl_->nativeLikePort()) {
        return impl_->nativeLikePort()->seek(positionUs);
    }
    if (impl_->status.state == sdk::PlayerPortState::Idle ||
        impl_->status.state == sdk::PlayerPortState::Error) {
        return false;
    }
    impl_->player.setPosition(static_cast<qint64>(positionUs / 1000));
    impl_->status.positionUs = positionUs;
    impl_->status.lastFramePtsUs = 0;
    impl_->status.lastFramePresentUs = 0;
    impl_->nudgeUntilUs_ = 0;
    impl_->player.setPlaybackRate(1.0);
    if (impl_->status.state == sdk::PlayerPortState::Ready) {
        impl_->startPositionUs = positionUs;
    }
    return true;
}

bool QtMultimediaPlayerPort::seekExact(protocol::PositionUs positionUs)
{
    if (impl_->nativeLikePort()) {
        return impl_->nativeLikePort()->seekExact(positionUs);
    }
    return seek(positionUs);
}

bool QtMultimediaPlayerPort::stop()
{
    if (impl_->nativeLikePort()) {
        return impl_->nativeLikePort()->stop();
    }
    if (impl_->status.state == sdk::PlayerPortState::Idle ||
        impl_->status.state == sdk::PlayerPortState::Stopped) {
        impl_->setState(sdk::PlayerPortState::Stopped);
        return true;
    }
    impl_->stopping = true;
    impl_->startPending = false;
    impl_->stopStartedAtUs = impl_->localNow();
    impl_->nudgeUntilUs_ = 0;
    impl_->player.setPlaybackRate(1.0);
    impl_->player.stop();
    return true;
}

bool QtMultimediaPlayerPort::setMuted(bool muted)
{
    if (impl_->nativeLikePort()) {
        return impl_->nativeLikePort()->setMuted(muted);
    }
    impl_->player.setMuted(muted);
    return true;
}

bool QtMultimediaPlayerPort::setVolume(std::uint8_t volume)
{
    if (impl_->nativeLikePort()) {
        return impl_->nativeLikePort()->setVolume(volume);
    }
    impl_->player.setVolume(static_cast<int>(volume > 100 ? 100 : volume));
    return true;
}

sdk::PlayerPortStatus QtMultimediaPlayerPort::status() const
{
    if (impl_->nativeLikePort()) {
        return impl_->nativeLikePort()->status();
    }
    sdk::PlayerPortStatus result = impl_->status;
    if (result.state == sdk::PlayerPortState::Playing ||
        result.state == sdk::PlayerPortState::Paused) {
        result.positionUs =
            static_cast<protocol::PositionUs>(impl_->player.position()) * 1000;
    }
    return result;
}

QWidget* QtMultimediaPlayerPort::videoWidget() const
{
    if (impl_->nativeLikePort()) {
        // A1 由 SurfaceView 直接显示，不提供 Qt 子控件。
        return nullptr;
    }
    return impl_->videoOutput ? impl_->videoOutput->widget() : nullptr;
}

void QtMultimediaPlayerPort::setFrameCallback(
    std::function<void(const QImage&)> callback)
{
    if (impl_->nativeLikePort()) {
        return;
    }
    if (impl_->videoOutput) {
        impl_->videoOutput->setFrameHandler(std::move(callback));
    }
}

void QtMultimediaPlayerPort::tick()
{
    if (impl_->nativePort) {
        impl_->nativePort->tick();
        return;
    }
    if (impl_->softPort) {
        return;
    }
    impl_->tick();
}

void QtMultimediaPlayerPort::setVideoGeometry(int x, int y, int width, int height)
{
    if (impl_->nativePort) {
        impl_->nativePort->setVideoGeometry(x, y, width, height);
    }
}

} // namespace syncplayer::player
