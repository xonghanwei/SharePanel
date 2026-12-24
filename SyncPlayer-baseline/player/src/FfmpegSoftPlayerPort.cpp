#include "syncplayer/player/FfmpegSoftPlayerPort.h"

#if defined(Q_OS_ANDROID) && defined(SP_HAVE_ANDROID_FFMPEG)

#include <android/native_window.h>
#include <android/native_window_jni.h>

#include <QtAndroidExtras/QAndroidJniEnvironment>
#include <QtAndroidExtras/QAndroidJniObject>
#include <QtAndroidExtras/QtAndroid>

#include <QDebug>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/imgutils.h>
#include <libavutil/time.h>
#include <libswscale/swscale.h>
}

namespace syncplayer {
namespace player {

struct FfmpegSoftPlayerPort::Impl {
    enum class Mode { Idle, Preroll, Paused, Playing, Stopping };

    explicit Impl(FfmpegSoftPlayerConfig cfg)
        : config(std::move(cfg))
    {
        if (!config.localNow) {
            config.localNow = [] {
                return std::chrono::duration_cast<std::chrono::microseconds>(
                           std::chrono::steady_clock::now().time_since_epoch())
                    .count();
            };
        }
        if (!config.hostNow) {
            config.hostNow = config.localNow;
        }
    }

    FfmpegSoftPlayerConfig config;
    sdk::IPlayerPortListener* listener = nullptr;
    sdk::PlayerPortStatus status;
    Mode mode = Mode::Idle;

    std::mutex mutex;
    std::condition_variable cv;
    bool stopping = false;
    bool pendingSeek = false;
    bool pendingExact = false;
    protocol::PositionUs pendingSeekUs = 0;
    protocol::PositionUs exactTargetUs = 0;
    bool droppingToExact = false;
    bool error = false;

    protocol::MonoUs anchorLocalUs = 0;
    protocol::PositionUs anchorMediaUs = 0;
    protocol::MonoUs nudgeUntilUs = 0;
    double rate = 1.0;

    // 软解当前只输出视频（SurfaceView），没有音频通路；这里只保存音量/静音状态，
    // 保证服务端回执与界面一致，后续接入音频输出时可直接应用。
    std::uint8_t volume = 100;
    bool muted = false;

    AVFormatContext* format = nullptr;
    AVCodecContext* videoCodec = nullptr;
    int videoStream = -1;
    AVFrame* frame = nullptr;
    SwsContext* sws = nullptr;
    uint8_t* rgbData[4] = {nullptr, nullptr, nullptr, nullptr};
    int rgbLinesize[4] = {0, 0, 0, 0};
    int renderWidth = 1280;
    int renderHeight = 720;
    bool loggedRender_ = false;

    ANativeWindow* window = nullptr;
    QAndroidJniObject surfaceView;
    QAndroidJniObject holder;
    QAndroidJniObject decor;
    bool viewAttached = false;

    std::thread decodeThread;

    protocol::PositionUs positionLocked(protocol::MonoUs now) const
    {
        if (now <= anchorLocalUs) {
            return anchorMediaUs;
        }
        const double advanced = static_cast<double>(now - anchorLocalUs) * rate;
        return anchorMediaUs + static_cast<protocol::PositionUs>(advanced);
    }

    bool waitForPts(std::int64_t ptsUs)
    {
        for (;;) {
            std::unique_lock<std::mutex> lock(mutex);
            if (stopping || pendingSeek || error) {
                return false;
            }
            if (mode == Mode::Preroll || droppingToExact) {
                return true;
            }
            if (mode != Mode::Playing) {
                cv.wait_for(lock, std::chrono::milliseconds(5));
                continue;
            }
            const double target = static_cast<double>(anchorLocalUs) +
                (static_cast<double>(ptsUs) - static_cast<double>(anchorMediaUs)) / rate;
            const double now = static_cast<double>(config.localNow());
            if (now >= target) {
                return true;
            }
            cv.wait_for(lock, std::chrono::milliseconds(
                                  std::max<long long>(
                                      1, static_cast<long long>((target - now) / 1000.0))));
        }
    }

    void notifyState(sdk::PlayerPortState state)
    {
        if (listener != nullptr) {
            listener->onPlayerStateChanged(state, status.positionUs);
        }
    }

    void fail(const QString& message)
    {
        qCritical() << "ffmpeg soft" << message;
        if (listener != nullptr) {
            listener->onPlayerError(message.toStdString());
        }
        {
            std::lock_guard<std::mutex> lock(mutex);
            error = true;
            status.state = sdk::PlayerPortState::Error;
        }
        notifyState(sdk::PlayerPortState::Error);
    }

    bool createSurface()
    {
        if (!config.attachSurfaceView) {
            return true;
        }
        QAndroidJniObject activity = QtAndroid::androidActivity();
        if (!activity.isValid()) {
            qCritical() << "ffmpeg soft no activity";
            return false;
        }
        decor = activity.callObjectMethod(
            "getWindow", "()Landroid/view/Window;").callObjectMethod(
                "getDecorView", "()Landroid/view/View;");
        if (!decor.isValid()) {
            qCritical() << "ffmpeg soft no decor view";
            return false;
        }
        QtAndroid::runOnAndroidThreadSync([this] {
            surfaceView = QAndroidJniObject("android/view/SurfaceView",
                                            "(Landroid/content/Context;)V",
                                            QtAndroid::androidActivity().object());
            holder = surfaceView.callObjectMethod(
                "getHolder", "()Landroid/view/SurfaceHolder;");
            if (holder.isValid()) {
                surfaceView.callMethod<void>("setZOrderOnTop", "(Z)V", true);
            }
            QAndroidJniObject params("android/widget/FrameLayout$LayoutParams", "(II)V",
                                      renderWidth, renderHeight);
            decor.callMethod<void>(
                "addView",
                "(Landroid/view/View;Landroid/view/ViewGroup$LayoutParams;)V",
                surfaceView.object(), params.object());
            viewAttached = true;
        });
        QAndroidJniEnvironment jniEnv;
        JNIEnv* env = static_cast<JNIEnv*>(jniEnv);
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
        }
        if (!holder.isValid()) {
            qCritical() << "ffmpeg soft no SurfaceHolder";
            return false;
        }
        QAndroidJniObject surface;
        const auto deadline = std::chrono::steady_clock::now() +
            std::chrono::milliseconds(3000);
        for (;;) {
            surface = holder.callObjectMethod("getSurface", "()Landroid/view/Surface;");
            if (surface.isValid() && surface.callMethod<jboolean>("isValid", "()Z")) {
                break;
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                qCritical() << "ffmpeg soft Surface not valid in time";
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        QAndroidJniEnvironment jni;
        window = ANativeWindow_fromSurface(static_cast<JNIEnv*>(jni), surface.object());
        if (window == nullptr) {
            qCritical() << "ffmpeg soft ANativeWindow_fromSurface failed";
            return false;
        }
        ANativeWindow_setBuffersGeometry(
            window, renderWidth, renderHeight, WINDOW_FORMAT_RGBA_8888);
        return true;
    }

    void destroySurface()
    {
        if (window != nullptr) {
            ANativeWindow_release(window);
            window = nullptr;
        }
        if (viewAttached && decor.isValid() && surfaceView.isValid()) {
            const QAndroidJniObject d = decor;
            const QAndroidJniObject v = surfaceView;
            QtAndroid::runOnAndroidThreadSync([d, v] {
                d.callMethod<void>("removeView", "(Landroid/view/View;)V", v.object());
            });
        }
        viewAttached = false;
    }

    bool openMedia(const std::string& path)
    {
        format = avformat_alloc_context();
        if (avformat_open_input(&format, path.c_str(), nullptr, nullptr) < 0) {
            format = nullptr;
            return false;
        }
        if (avformat_find_stream_info(format, nullptr) < 0) {
            return false;
        }
        for (unsigned int i = 0; i < format->nb_streams; ++i) {
            if (format->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO &&
                videoStream < 0) {
                videoStream = static_cast<int>(i);
            }
        }
        if (videoStream < 0) {
            return false;
        }
        AVCodecParameters* parameters = format->streams[videoStream]->codecpar;
        const AVCodec* codec = avcodec_find_decoder(parameters->codec_id);
        if (codec == nullptr) {
            return false;
        }
        videoCodec = avcodec_alloc_context3(codec);
        if (videoCodec == nullptr || avcodec_parameters_to_context(videoCodec, parameters) < 0) {
            return false;
        }
        if (avcodec_open2(videoCodec, codec, nullptr) < 0) {
            return false;
        }
        sws = sws_getContext(videoCodec->width, videoCodec->height,
                             static_cast<AVPixelFormat>(videoCodec->pix_fmt),
                             renderWidth, renderHeight, AV_PIX_FMT_RGBA,
                             SWS_BILINEAR, nullptr, nullptr, nullptr);
        if (sws == nullptr) {
            return false;
        }
        if (av_image_alloc(rgbData, rgbLinesize, renderWidth, renderHeight,
                           AV_PIX_FMT_RGBA, 32) < 0) {
            return false;
        }
        frame = av_frame_alloc();
        if (frame == nullptr) {
            return false;
        }
        {
            std::lock_guard<std::mutex> lock(mutex);
            status.durationUs = format->duration == AV_NOPTS_VALUE
                ? 0
                : static_cast<protocol::PositionUs>(
                      static_cast<double>(format->duration) *
                      1'000'000.0 / static_cast<double>(AV_TIME_BASE));
            status.audioAvailable = false;
        }
        qInfo() << "ffmpeg soft video" << videoCodec->width << videoCodec->height
                << "render" << renderWidth << renderHeight
                << "duration" << status.durationUs;
        return true;
    }

    void renderFrame()
    {
        if (window == nullptr || sws == nullptr || rgbData[0] == nullptr) {
            return;
        }
        sws_scale(sws, frame->data, frame->linesize, 0, frame->height,
                  rgbData, rgbLinesize);
        ANativeWindow_Buffer buffer;
        if (ANativeWindow_lock(window, &buffer, nullptr) != 0) {
            return;
        }
        if (!loggedRender_) {
            loggedRender_ = true;
            qInfo() << "ffmpeg soft render buffer" << buffer.width << buffer.height
                    << "stride" << buffer.stride << "rgbStride" << rgbLinesize[0];
        }
        const int w = std::min(renderWidth, buffer.width);
        const int h = std::min(renderHeight, buffer.height);
        const int stride = buffer.stride * 4;
        auto* dst = static_cast<uint8_t*>(buffer.bits);
        for (int y = 0; y < h; ++y) {
            std::memcpy(dst + static_cast<size_t>(y) * stride,
                        rgbData[0] + static_cast<size_t>(y) * rgbLinesize[0],
                        static_cast<size_t>(w) * 4);
        }
        ANativeWindow_unlockAndPost(window);
    }

    void recordRendered(std::int64_t ptsUs)
    {
        std::lock_guard<std::mutex> lock(mutex);
        status.lastFramePtsUs = ptsUs;
        status.lastFramePresentUs = config.localNow();
        ++status.presentedFrames;
        if (!status.firstFrameReady) {
            status.firstFrameReady = true;
            status.clockQualityOk = true;
            if (mode == Mode::Preroll) {
                mode = Mode::Paused;
                status.state = sdk::PlayerPortState::Ready;
                notifyState(sdk::PlayerPortState::Ready);
            }
        }
    }

    void handleSeek()
    {
        protocol::PositionUs pos = 0;
        bool exact = false;
        {
            std::lock_guard<std::mutex> lock(mutex);
            pos = pendingSeekUs;
            exact = pendingExact;
            pendingSeek = false;
            pendingExact = false;
        }
        const double seconds = static_cast<double>(pos) / 1'000'000.0;
        const int64_t ts = static_cast<int64_t>(
            seconds / av_q2d(format->streams[videoStream]->time_base));
        av_seek_frame(format, videoStream, ts, AVSEEK_FLAG_BACKWARD);
        avcodec_flush_buffers(videoCodec);
        {
            std::lock_guard<std::mutex> lock(mutex);
            anchorLocalUs = config.localNow();
            anchorMediaUs = pos;
            rate = 1.0;
            nudgeUntilUs = 0;
            status.positionUs = pos;
            exactTargetUs = pos;
            droppingToExact = exact;
        }
        cv.notify_all();
        qInfo() << "ffmpeg soft seek" << pos << "exact" << exact;
    }

    void decodeLoop()
    {
        AVPacket* packet = av_packet_alloc();
        for (;;) {
            {
                std::unique_lock<std::mutex> lock(mutex);
                cv.wait(lock, [this] {
                    return stopping || pendingSeek || mode == Mode::Preroll ||
                           mode == Mode::Playing;
                });
                if (stopping) {
                    break;
                }
            }
            if (pendingSeek) {
                handleSeek();
                continue;
            }

            const int readResult = av_read_frame(format, packet);
            if (readResult < 0) {
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    pendingSeek = true;
                    pendingSeekUs = 0;
                    pendingExact = false;
                }
                cv.notify_all();
                continue;
            }
            if (packet->stream_index != videoStream) {
                av_packet_unref(packet);
                continue;
            }
            avcodec_send_packet(videoCodec, packet);
            av_packet_unref(packet);
            for (;;) {
                const int receiveResult = avcodec_receive_frame(videoCodec, frame);
                if (receiveResult == AVERROR(EAGAIN) || receiveResult == AVERROR_EOF) {
                    break;
                }
                if (receiveResult < 0) {
                    fail(QStringLiteral("decode failed %1").arg(receiveResult));
                    av_packet_free(&packet);
                    return;
                }
                std::int64_t ptsUs = frame->best_effort_timestamp == AV_NOPTS_VALUE
                    ? frame->pts
                    : frame->best_effort_timestamp;
                ptsUs = static_cast<std::int64_t>(
                    static_cast<double>(ptsUs) *
                    av_q2d(format->streams[videoStream]->time_base) *
                    1'000'000.0);
                bool dropFrame = false;
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    if (droppingToExact && ptsUs < static_cast<std::int64_t>(exactTargetUs)) {
                        dropFrame = true;
                    } else if (droppingToExact) {
                        droppingToExact = false;
                        anchorLocalUs = config.localNow();
                        anchorMediaUs = exactTargetUs;
                        rate = 1.0;
                        nudgeUntilUs = 0;
                        qInfo() << "ffmpeg soft exact frame" << ptsUs;
                    }
                }
                if (dropFrame) {
                    continue;
                }
                if (!waitForPts(ptsUs)) {
                    continue;
                }
                renderFrame();
                recordRendered(ptsUs);
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    status.positionUs = ptsUs;
                }
            }
        }
        av_packet_free(&packet);
    }

    void release()
    {
        {
            std::lock_guard<std::mutex> lock(mutex);
            stopping = true;
        }
        cv.notify_all();
        if (decodeThread.joinable()) {
            decodeThread.join();
        }
        if (sws != nullptr) {
            sws_freeContext(sws);
            sws = nullptr;
        }
        if (rgbData[0] != nullptr) {
            av_freep(&rgbData[0]);
        }
        if (frame != nullptr) {
            av_frame_free(&frame);
        }
        if (videoCodec != nullptr) {
            avcodec_free_context(&videoCodec);
        }
        if (format != nullptr) {
            avformat_close_input(&format);
        }
        destroySurface();
    }
};

FfmpegSoftPlayerPort::FfmpegSoftPlayerPort(FfmpegSoftPlayerConfig config)
    : impl_(std::make_unique<Impl>(std::move(config)))
{
}

FfmpegSoftPlayerPort::~FfmpegSoftPlayerPort()
{
    stop();
}

void FfmpegSoftPlayerPort::setListener(sdk::IPlayerPortListener* listener)
{
    impl_->listener = listener;
}

bool FfmpegSoftPlayerPort::prepare(const std::string& materialPath,
                                   protocol::PositionUs startPositionUs)
{
    if (!impl_->openMedia(materialPath)) {
        impl_->fail(QStringLiteral("open media failed %1").arg(
            QString::fromStdString(materialPath)));
        return false;
    }
    if (!impl_->createSurface()) {
        impl_->fail(QStringLiteral("create native window failed"));
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->mode = Impl::Mode::Preroll;
        impl_->status.state = sdk::PlayerPortState::Preparing;
        impl_->anchorLocalUs = impl_->config.localNow();
        impl_->anchorMediaUs = startPositionUs;
        impl_->status.positionUs = startPositionUs;
    }
    impl_->decodeThread = std::thread([this] { impl_->decodeLoop(); });

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    for (;;) {
        {
            std::lock_guard<std::mutex> lock(impl_->mutex);
            if (impl_->error || impl_->status.firstFrameReady) {
                break;
            }
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            impl_->fail(QStringLiteral("preroll timeout"));
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->error) {
            return false;
        }
        impl_->mode = Impl::Mode::Paused;
        impl_->status.state = sdk::PlayerPortState::Ready;
    }
    return true;
}

bool FfmpegSoftPlayerPort::start(protocol::PositionUs positionUs,
                                 protocol::MonoUs startAtServerMonoUs)
{
    (void)startAtServerMonoUs;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->anchorLocalUs = impl_->config.localNow();
        impl_->anchorMediaUs = positionUs;
        impl_->rate = 1.0;
        impl_->nudgeUntilUs = 0;
        impl_->status.positionUs = positionUs;
        impl_->status.state = sdk::PlayerPortState::Playing;
        impl_->mode = Impl::Mode::Playing;
    }
    impl_->cv.notify_all();
    return true;
}

bool FfmpegSoftPlayerPort::pause()
{
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->anchorMediaUs = impl_->positionLocked(impl_->config.localNow());
        impl_->anchorLocalUs = impl_->config.localNow();
        impl_->status.state = sdk::PlayerPortState::Paused;
        impl_->mode = Impl::Mode::Paused;
    }
    impl_->cv.notify_all();
    return true;
}

bool FfmpegSoftPlayerPort::resume()
{
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->anchorLocalUs = impl_->config.localNow();
        impl_->status.state = sdk::PlayerPortState::Playing;
        impl_->mode = Impl::Mode::Playing;
    }
    impl_->cv.notify_all();
    return true;
}

bool FfmpegSoftPlayerPort::seek(protocol::PositionUs positionUs)
{
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->pendingSeek = true;
        impl_->pendingExact = false;
        impl_->pendingSeekUs = positionUs;
        impl_->status.positionUs = positionUs;
    }
    impl_->cv.notify_all();
    return true;
}

bool FfmpegSoftPlayerPort::seekExact(protocol::PositionUs positionUs)
{
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->pendingSeek = true;
        impl_->pendingExact = true;
        impl_->pendingSeekUs = positionUs;
        impl_->status.positionUs = positionUs;
    }
    impl_->cv.notify_all();
    return true;
}

bool FfmpegSoftPlayerPort::nudgeClock(std::int64_t deltaUs)
{
    constexpr std::int64_t windowUs = 300'000;
    const auto now = impl_->config.localNow();
    double nextRate = 1.0;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->anchorMediaUs = impl_->positionLocked(now);
        impl_->anchorLocalUs = now;
        nextRate = 1.0 + static_cast<double>(deltaUs) / static_cast<double>(windowUs);
        nextRate = std::max(0.75, std::min(1.25, nextRate));
        if (nextRate == 1.0) {
            impl_->rate = 1.0;
            impl_->nudgeUntilUs = 0;
            return true;
        }
        impl_->rate = nextRate;
        impl_->nudgeUntilUs = now + windowUs;
    }
    return true;
}

bool FfmpegSoftPlayerPort::stop()
{
    impl_->release();
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->status.state = sdk::PlayerPortState::Stopped;
    return true;
}

bool FfmpegSoftPlayerPort::setMuted(bool muted)
{
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->muted = muted;
    return true;
}

bool FfmpegSoftPlayerPort::setVolume(std::uint8_t volume)
{
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->volume = volume > 100 ? 100 : volume;
    return true;
}

sdk::PlayerPortStatus FfmpegSoftPlayerPort::status() const
{
    std::lock_guard<std::mutex> lock(impl_->mutex);
    sdk::PlayerPortStatus result = impl_->status;
    if (result.state == sdk::PlayerPortState::Playing ||
        result.state == sdk::PlayerPortState::Paused) {
        result.positionUs = impl_->positionLocked(impl_->config.localNow());
    }
    return result;
}

} // namespace player
} // namespace syncplayer

#else // !(Q_OS_ANDROID && SP_HAVE_ANDROID_FFMPEG)：桌面与未启用 FFmpeg 的 Android 用空实现

namespace syncplayer {
namespace player {

struct FfmpegSoftPlayerPort::Impl {};

FfmpegSoftPlayerPort::FfmpegSoftPlayerPort(FfmpegSoftPlayerConfig) {}
FfmpegSoftPlayerPort::~FfmpegSoftPlayerPort() = default;

void FfmpegSoftPlayerPort::setListener(sdk::IPlayerPortListener*) {}
bool FfmpegSoftPlayerPort::prepare(const std::string&, protocol::PositionUs) { return false; }
bool FfmpegSoftPlayerPort::start(protocol::PositionUs, protocol::MonoUs) { return false; }
bool FfmpegSoftPlayerPort::pause() { return false; }
bool FfmpegSoftPlayerPort::resume() { return false; }
bool FfmpegSoftPlayerPort::seek(protocol::PositionUs) { return false; }
bool FfmpegSoftPlayerPort::seekExact(protocol::PositionUs) { return false; }
bool FfmpegSoftPlayerPort::nudgeClock(std::int64_t) { return false; }
bool FfmpegSoftPlayerPort::stop() { return true; }
bool FfmpegSoftPlayerPort::setMuted(bool) { return false; }
bool FfmpegSoftPlayerPort::setVolume(std::uint8_t) { return false; }
sdk::PlayerPortStatus FfmpegSoftPlayerPort::status() const { return {}; }

} // namespace player
} // namespace syncplayer

#endif
