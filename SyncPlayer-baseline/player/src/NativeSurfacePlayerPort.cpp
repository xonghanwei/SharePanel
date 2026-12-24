// [SYNCPLAYER v2-gpu] A1：原生 MediaCodec -> Surface 直出。
// 绕过 Qt 5.15 Android 的 QMediaPlayer -> QVideoSurface 4K 投递瓶颈。
// 解码/送显只用 NDK media API；SurfaceView 通过 Qt AndroidExtras 创建，
// 不需要新增 Java 文件，也不改动 androiddeployqt 生成的 gradle 工程。

#include "syncplayer/player/NativeSurfacePlayerPort.h"

#include <QDebug>
#include <QGuiApplication>
#include <QRect>
#include <QScreen>

#ifdef Q_OS_ANDROID

#include <QAndroidJniEnvironment>
#include <QAndroidJniObject>
#include <QtAndroid>

#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaExtractor.h>
#include <media/NdkMediaFormat.h>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <limits>
#include <mutex>
#include <thread>

#endif

#include <string>
#include <utility>

namespace syncplayer::player {

#ifndef Q_OS_ANDROID

struct NativeSurfacePlayerPort::Impl {};

NativeSurfacePlayerPort::NativeSurfacePlayerPort(NativeSurfacePlayerConfig, QObject* parent)
    : QObject(parent), impl_(std::make_unique<Impl>())
{
}

NativeSurfacePlayerPort::~NativeSurfacePlayerPort() = default;
void NativeSurfacePlayerPort::setListener(sdk::IPlayerPortListener*) {}
bool NativeSurfacePlayerPort::prepare(const std::string&, protocol::PositionUs) { return false; }
bool NativeSurfacePlayerPort::start(protocol::PositionUs, protocol::MonoUs) { return false; }
bool NativeSurfacePlayerPort::pause() { return false; }
bool NativeSurfacePlayerPort::resume() { return false; }
bool NativeSurfacePlayerPort::seek(protocol::PositionUs) { return false; }
bool NativeSurfacePlayerPort::seekExact(protocol::PositionUs p) { return seek(p); }
bool NativeSurfacePlayerPort::nudgeClock(std::int64_t) { return false; }
bool NativeSurfacePlayerPort::stop() { return true; }
bool NativeSurfacePlayerPort::setMuted(bool) { return true; }
bool NativeSurfacePlayerPort::setVolume(std::uint8_t) { return true; }
sdk::PlayerPortStatus NativeSurfacePlayerPort::status() const { return {}; }
void NativeSurfacePlayerPort::tick() {}
void NativeSurfacePlayerPort::setVideoGeometry(int, int, int, int) {}

#else

namespace {

protocol::MonoUs steadyNowUs()
{
    using namespace std::chrono;
    return duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count();
}

} // namespace

struct NativeSurfacePlayerPort::Impl {
    enum class Mode { Idle, Preroll, Playing, Paused, Stopping };

    explicit Impl(NativeSurfacePlayerConfig cfg)
        : config(std::move(cfg))
    {
        if (!config.localNow) {
            config.localNow = steadyNowUs;
        }
        if (!config.hostNow) {
            config.hostNow = config.localNow;
        }
    }

    ~Impl()
    {
        teardown();
        destroySurface();
    }

    NativeSurfacePlayerConfig config;
    sdk::IPlayerPortListener* listener = nullptr;

    std::mutex mutex;
    std::condition_variable cv;
    sdk::PlayerPortStatus status;
    Mode mode = Mode::Idle;

    protocol::PositionUs startPositionUs = 0;
    protocol::MonoUs startAtHostMonoUs = 0;
    protocol::MonoUs prepareStartedAtUs = 0;
    bool startPending = false;
    bool stopping = false;
    // prepare 重入保护：失败回调里监听者会同步再次 prepare，
    // 外层 prepare 尚未收尾时若允许重入，会互相 teardown 对方的解码器。
    bool preparing = false;
    // 每个解码器只打印一次输入缓冲容量，用于确认 4K 大关键帧是否会被截断。
    bool loggedInputCapacity = false;
    bool pendingSeek = false;
    bool pendingSeekExact = false;
    // 起播追赶的 seek 需要在请求时刻而不是 seek 完成时刻建立锚点，避免 seek 耗时变成滞后。
    bool pendingSeekAnchorAtRequest = false;
    protocol::PositionUs pendingSeekUs = 0;
    protocol::PositionUs exactSeekTargetUs = 0;
    bool exactSeekDecoding = false;
    bool exactSeekVideoReady = false;
    bool exactSeekAudioReady = false;
    bool exactSeekHasAudio = false;
    bool exactSawFlushEos = false;
    bool renderOneFrame = false;
    bool inputEos = false;
    bool outputEos = false;

    protocol::MonoUs anchorLocalUs = 0;
    protocol::PositionUs anchorMediaUs = 0;
    double rate = 1.0;
    protocol::MonoUs nudgeUntilUs = 0;
    bool loggedNudge = false;
    bool loggedFirstFrame = false;

    std::thread decodeThread;
    std::thread audioThread;
    int fd = -1;
    AMediaExtractor* extractor = nullptr;
    AMediaCodec* codec = nullptr;
    ANativeWindow* nativeWindow = nullptr;
    size_t videoTrack = 0;
    int videoWidth = 0;
    int videoHeight = 0;
    std::string mime;

    // 音频轨：独立 extractor/codec，PCM 输出到 android.media.AudioTrack。
    int audioFd = -1;
    AMediaExtractor* audioExtractor = nullptr;
    AMediaCodec* audioCodec = nullptr;
    size_t audioTrack = 0;
    bool hasAudioTrack = false;
    bool audioReady = false;
    bool audioInputEos = false;
    bool audioOutputEos = false;
    int audioSampleRate = 0;
    int audioChannels = 0;
    int audioBufferSize = 0;
    std::atomic<std::uint64_t> audioBytesWritten{0};
    bool audioPrefillRequested = false;
    std::uint8_t lastVolume_ = 100;
    // 静音状态需在 AudioTrack 创建后重新应用，否则进房时下发的静音会丢失。
    bool muted_ = false;
    QAndroidJniObject audioTrackJni;
    std::atomic<std::uint64_t> seekGeneration{0};

    QAndroidJniObject activity;
    QAndroidJniObject decor;
    QAndroidJniObject surfaceView;
    QAndroidJniObject holder;
    QAndroidJniObject surface;
    QAndroidJniObject layoutParams;
    bool viewAttached = false;
    // 已绑定 Surface 的像素尺寸：跨轮复用同一个 SurfaceView，仅在尺寸变化时重绑。
    int surfaceW = 0;
    int surfaceH = 0;
    // 上次布局参数：几何未变时不做 setLayoutParams，避免无谓的 Surface 重建。
    int viewX = -1;
    int viewY = -1;
    int viewW = -1;
    int viewH = -1;
    QRect geometry;

    std::uint64_t renderedFrames = 0;
    protocol::MonoUs fpsWindowStartUs = 0;
    std::uint64_t fpsWindowFrames = 0;
    // 最近一次拿到输出帧的时刻：用于检测解码器停摆并主动重同步。
    protocol::MonoUs lastVideoOutputUs = 0;
    bool stallResyncDone = false;

    protocol::PositionUs positionLocked(protocol::MonoUs now) const
    {
        const double elapsed = static_cast<double>(now >= anchorLocalUs ? now - anchorLocalUs : 0);
        const double advanced = elapsed * rate;
        if (advanced <= 0) {
            return anchorMediaUs;
        }
        const double value = static_cast<double>(anchorMediaUs) + advanced;
        if (value <= 0) {
            return 0;
        }
        if (value >= static_cast<double>(std::numeric_limits<std::int64_t>::max())) {
            return static_cast<protocol::PositionUs>(std::numeric_limits<std::int64_t>::max());
        }
        return static_cast<protocol::PositionUs>(value);
    }

    void setState(sdk::PlayerPortState next)
    {
        sdk::IPlayerPortListener* target = nullptr;
        protocol::PositionUs pos = 0;
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (status.state == next) {
                return;
            }
            status.state = next;
            target = listener;
            pos = positionLocked(config.localNow());
            status.positionUs = pos;
        }
        if (target != nullptr) {
            target->onPlayerStateChanged(next, pos);
        }
    }

    void fail(const std::string& message)
    {
        qCritical() << "A1 error" << QString::fromStdString(message);
        {
            std::lock_guard<std::mutex> lock(mutex);
            status.firstFrameReady = false;
            status.audioAvailable = false;
            status.clockQualityOk = false;
            stopping = true;
            mode = Mode::Stopping;
        }
        cv.notify_all();
        if (audioThread.joinable()) {
            audioThread.join();
        }
        if (decodeThread.joinable()) {
            decodeThread.join();
        }
        teardown();
        {
            std::lock_guard<std::mutex> lock(mutex);
            status.state = sdk::PlayerPortState::Error;
        }
        if (listener != nullptr) {
            listener->onPlayerError(message);
            listener->onPlayerStateChanged(sdk::PlayerPortState::Error, 0);
        }
    }

    bool ensureGeometry()
    {
        if (!geometry.isValid()) {
            QScreen* screen = QGuiApplication::primaryScreen();
            if (screen == nullptr) {
                geometry = QRect(0, 0, 1280, 720);
            } else {
                const QRect area = screen->geometry();
                const int bar = qMin(48, area.height() / 6);
                const QSize available(area.width(), area.height() - bar);
                const QSize target = available.width() * 9 <= available.height() * 16
                    ? QSize(available.width(), available.width() * 9 / 16)
                    : QSize(available.height() * 16 / 9, available.height());
                geometry = QRect((area.width() - target.width()) / 2,
                                 bar + (available.height() - target.height()) / 2,
                                 target.width(), target.height());
            }
        }
        return true;
    }

    bool createSurface()
    {
        if (!config.attachSurfaceView) {
            return true;
        }
        // 跨轮复用已附加的 SurfaceView：每轮重建 Surface 会引入 Surface 代际切换、
        // 旧缓冲残留等竞争，是 4K 播放花屏/闪黑的主要来源。
        if (viewAttached && surfaceView.isValid() && nativeWindow != nullptr) {
            return true;
        }
        activity = QtAndroid::androidActivity();
        if (!activity.isValid()) {
            qCritical() << "A1 no Android activity";
            return false;
        }
        const QAndroidJniObject window =
            activity.callObjectMethod("getWindow", "()Landroid/view/Window;");
        decor = window.callObjectMethod("getDecorView", "()Landroid/view/View;");
        if (!decor.isValid()) {
            qCritical() << "A1 no decor view";
            return false;
        }

        ensureGeometry();
        QScreen* primary = QGuiApplication::primaryScreen();
        const qreal appDpr = primary != nullptr ? primary->devicePixelRatio() : 1.0;
        const qreal dpr = appDpr > 0 ? appDpr : 1.0;
        const int x = static_cast<int>(geometry.x() * dpr);
        const int y = static_cast<int>(geometry.y() * dpr);
        const int w = qMax(16, static_cast<int>(geometry.width() * dpr));
        const int h = qMax(16, static_cast<int>(geometry.height() * dpr));

        const auto checkJni = [](const char* where) {
            QAndroidJniEnvironment env;
            JNIEnv* jni = static_cast<JNIEnv*>(env);
            if (jni != nullptr && jni->ExceptionCheck()) {
                qCritical() << "A1 JNI exception at" << where;
                jni->ExceptionDescribe();
                jni->ExceptionClear();
            }
        };

        // Qt 的 native 主线程不是 Android UI 线程，View 操作必须切到 UI 线程。
        QtAndroid::runOnAndroidThreadSync([this, x, y, w, h, checkJni] {
            surfaceView = QAndroidJniObject("android/view/SurfaceView",
                                            "(Landroid/content/Context;)V",
                                            activity.object());
            if (!surfaceView.isValid()) {
                qCritical() << "A1 create SurfaceView failed";
                return;
            }
            checkJni("SurfaceView ctor");

            surfaceView.callMethod<void>("setClickable", "(Z)V", false);
            surfaceView.callMethod<void>("setFocusable", "(Z)V", false);
            checkJni("setClickable/setFocusable");

            holder = surfaceView.callObjectMethod(
                "getHolder", "()Landroid/view/SurfaceHolder;");
            checkJni("getHolder");
            if (holder.isValid()) {
                // 必须在 addView（surface 创建）之前设置，否则 WMS 层序不会改变。
                holder.callMethod<void>("setZOrderMediaOverlay", "(Z)V", true);
                holder.callMethod<void>("setZOrderOnTop", "(Z)V", true);
                checkJni("setZOrder");
            }

            layoutParams = QAndroidJniObject("android/widget/FrameLayout$LayoutParams",
                                             "(II)V", w, h);
            layoutParams.setField<int>("leftMargin", x);
            layoutParams.setField<int>("topMargin", y);
            checkJni("LayoutParams");
            decor.callMethod<void>("addView",
                                   "(Landroid/view/View;Landroid/view/ViewGroup$LayoutParams;)V",
                                   surfaceView.object(), layoutParams.object());
            checkJni("addView");
            viewAttached = true;
        });

        if (!holder.isValid()) {
            qCritical() << "A1 no SurfaceHolder";
            return false;
        }
        qInfo() << "A1 SurfaceView geometry" << x << y << w << h << "dpr" << dpr;
        return true;
    }

    void destroySurface()
    {
        if (nativeWindow != nullptr) {
            ANativeWindow_release(nativeWindow);
            nativeWindow = nullptr;
        }
        surface = QAndroidJniObject();
        holder = QAndroidJniObject();
        if (viewAttached && decor.isValid() && surfaceView.isValid()) {
            const QAndroidJniObject targetDecor = decor;
            const QAndroidJniObject targetView = surfaceView;
            QtAndroid::runOnAndroidThreadSync([targetDecor, targetView] {
                targetDecor.callMethod<void>("removeView", "(Landroid/view/View;)V",
                                             targetView.object());
            });
        }
        viewAttached = false;
        layoutParams = QAndroidJniObject();
        surfaceView = QAndroidJniObject();
        decor = QAndroidJniObject();
        activity = QAndroidJniObject();
    }

    void applySurfaceLayout()
    {
        if (!viewAttached || !surfaceView.isValid() || !layoutParams.isValid()) {
            return;
        }
        ensureGeometry();
        QScreen* primary = QGuiApplication::primaryScreen();
        const qreal appDpr = primary != nullptr ? primary->devicePixelRatio() : 1.0;
        const qreal dpr = appDpr > 0 ? appDpr : 1.0;
        const int newW = qMax(16, static_cast<int>(geometry.width() * dpr));
        const int newH = qMax(16, static_cast<int>(geometry.height() * dpr));
        const int newX = static_cast<int>(geometry.x() * dpr);
        const int newY = static_cast<int>(geometry.y() * dpr);
        if (newX == viewX && newY == viewY && newW == viewW && newH == viewH) {
            return;
        }
        viewX = newX;
        viewY = newY;
        viewW = newW;
        viewH = newH;
        QAndroidJniObject params = layoutParams;
        QAndroidJniObject view = surfaceView;
        QtAndroid::runOnAndroidThreadSync([params, view, newW, newH, newX, newY]() mutable {
            params.setField<int>("width", newW);
            params.setField<int>("height", newH);
            params.setField<int>("leftMargin", newX);
            params.setField<int>("topMargin", newY);
            view.callMethod<void>("setLayoutParams",
                                  "(Landroid/view/ViewGroup$LayoutParams;)V",
                                  params.object());
        });
        // 视图尺寸变化可能触发 Surface 重建，旧窗口绑定作废，下次预热重新绑定。
        if (nativeWindow != nullptr) {
            ANativeWindow_release(nativeWindow);
            nativeWindow = nullptr;
            surface = QAndroidJniObject();
            surfaceW = 0;
            surfaceH = 0;
        }
    }

    bool waitForSurface()
    {
        if (!config.attachSurfaceView) {
            return false;
        }
        // 输出面尺寸封顶 1920 宽（等比）：平板屏幕本身只有 1920x1200，
        // 4K 输出到 4K Surface 再缩回屏幕只会放大合成/带宽压力，
        // 也是超出该机硬解规格时出现块状花屏的高风险路径。
        int outWidth = videoWidth;
        int outHeight = videoHeight;
        if (outWidth > 1920 && outHeight > 0) {
            outHeight = static_cast<int>(
                static_cast<long long>(outHeight) * 1920 / outWidth) & ~1;
            outWidth = 1920;
        }
        // 复用已有 Surface：输出尺寸未变时直接返回，避免每轮 setFixedSize 引起的重建。
        if (nativeWindow != nullptr && outWidth == surfaceW && outHeight == surfaceH) {
            return true;
        }
        if (nativeWindow != nullptr) {
            // 素材分辨率变化，旧窗口绑定失效，重新取一次 Surface。
            ANativeWindow_release(nativeWindow);
            nativeWindow = nullptr;
            surface = QAndroidJniObject();
            surfaceW = 0;
            surfaceH = 0;
        }
        if (outWidth > 0 && outHeight > 0) {
            holder.callMethod<void>("setFixedSize", "(II)V", outWidth, outHeight);
        }
        const auto deadline = std::chrono::steady_clock::now() +
            std::chrono::milliseconds(config.surfaceWaitMs > 0 ? config.surfaceWaitMs : 3000);
        for (;;) {
            surface = holder.callObjectMethod("getSurface", "()Landroid/view/Surface;");
            if (surface.isValid() && surface.callMethod<jboolean>("isValid", "()Z")) {
                break;
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                qCritical() << "A1 Surface not valid in time";
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        QAndroidJniEnvironment env;
        nativeWindow = ANativeWindow_fromSurface(static_cast<JNIEnv*>(env),
                                                 surface.object());
        if (nativeWindow == nullptr) {
            qCritical() << "A1 ANativeWindow_fromSurface failed";
            return false;
        }
        surfaceW = outWidth > 0 ? outWidth : videoWidth;
        surfaceH = outHeight > 0 ? outHeight : videoHeight;
        // 显式把生产端缓冲几何限制到输出尺寸，让解码器直接缩放后再交给合成器。
        if (ANativeWindow_setBuffersGeometry(nativeWindow, surfaceW, surfaceH, 0) != 0) {
            qWarning() << "A1 setBuffersGeometry failed" << surfaceW << surfaceH;
        }
        return true;
    }

    bool openMedia(const std::string& path)
    {
        fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            qCritical() << "A1 open failed" << QString::fromStdString(path)
                        << QString::fromStdString(std::strerror(errno));
            return false;
        }
        struct stat st {};
        if (::fstat(fd, &st) != 0 || st.st_size <= 0) {
            qCritical() << "A1 fstat failed";
            return false;
        }
        extractor = AMediaExtractor_new();
        if (extractor == nullptr) {
            return false;
        }
        const media_status_t ds = AMediaExtractor_setDataSourceFd(
            extractor, fd, 0, static_cast<off64_t>(st.st_size));
        if (ds != AMEDIA_OK) {
            qCritical() << "A1 setDataSourceFd failed" << static_cast<int>(ds);
            return false;
        }

        const size_t tracks = AMediaExtractor_getTrackCount(extractor);
        for (size_t i = 0; i < tracks; ++i) {
            AMediaFormat* format = AMediaExtractor_getTrackFormat(extractor, i);
            if (format == nullptr) {
                continue;
            }
            const char* trackMime = nullptr;
            AMediaFormat_getString(format, AMEDIAFORMAT_KEY_MIME, &trackMime);
            const bool isVideo = trackMime != nullptr &&
                std::strncmp(trackMime, "video/", 6) == 0;
            const bool isAudio = trackMime != nullptr &&
                std::strncmp(trackMime, "audio/", 6) == 0;
            qInfo() << "A1 track" << i << (trackMime != nullptr ? trackMime : "?");
            if (isVideo && videoTrack == 0) {
                videoTrack = i;
            } else if (isAudio && !hasAudioTrack) {
                audioTrack = i;
                hasAudioTrack = true;
            }
            AMediaFormat_delete(format);
        }
        if (hasAudioTrack) {
            audioFd = ::dup(fd);
            if (audioFd < 0) {
                qCritical() << "A1 dup fd for audio failed";
                return false;
            }
        }

        AMediaFormat* format = AMediaExtractor_getTrackFormat(extractor, videoTrack);
        if (format == nullptr) {
            qCritical() << "A1 no video track format";
            return false;
        }
        const char* mimeText = nullptr;
        AMediaFormat_getString(format, AMEDIAFORMAT_KEY_MIME, &mimeText);
        mime = mimeText != nullptr ? mimeText : "video/avc";
        AMediaFormat_getInt32(format, AMEDIAFORMAT_KEY_WIDTH, &videoWidth);
        AMediaFormat_getInt32(format, AMEDIAFORMAT_KEY_HEIGHT, &videoHeight);
        int64_t durationUs = 0;
        if (!AMediaFormat_getInt64(format, AMEDIAFORMAT_KEY_DURATION, &durationUs)) {
            durationUs = 0;
        }
        AMediaFormat_delete(format);

        AMediaExtractor_selectTrack(extractor, videoTrack);
        {
            std::lock_guard<std::mutex> lock(mutex);
            status.durationUs = durationUs > 0
                ? static_cast<protocol::PositionUs>(durationUs) : 0;
        }
        qInfo() << "A1 media" << QString::fromStdString(mime) << videoWidth << videoHeight
                << "durationUs" << durationUs;
        return true;
    }

    bool configureCodec()
    {
        AMediaFormat* format = AMediaExtractor_getTrackFormat(extractor, videoTrack);
        if (format == nullptr) {
            return false;
        }
        codec = AMediaCodec_createDecoderByType(mime.c_str());
        if (codec == nullptr) {
            AMediaFormat_delete(format);
            qCritical() << "A1 create decoder failed" << QString::fromStdString(mime);
            return false;
        }
        int32_t declaredMaxInput = 0;
        if (AMediaFormat_getInt32(format, AMEDIAFORMAT_KEY_MAX_INPUT_SIZE, &declaredMaxInput)) {
            qInfo() << "A1 declared max-input-size" << declaredMaxInput;
        }
        // 4K 素材关键帧可达 26–29 万字节；若解码器默认输入缓冲更小，
        // 样本会被静默截断并解出整屏花屏。显式抬高输入缓冲上限。
        AMediaFormat_setInt32(format, AMEDIAFORMAT_KEY_MAX_INPUT_SIZE, 4 * 1024 * 1024);
        const media_status_t cfg =
            AMediaCodec_configure(codec, format, nativeWindow, nullptr, 0);
        AMediaFormat_delete(format);
        if (cfg != AMEDIA_OK) {
            qCritical() << "A1 configure failed" << static_cast<int>(cfg);
            return false;
        }
        const media_status_t started = AMediaCodec_start(codec);
        if (started != AMEDIA_OK) {
            qCritical() << "A1 codec start failed" << static_cast<int>(started);
            return false;
        }
        qInfo() << "A1 codec started" << QString::fromStdString(mime)
                << "surface" << (nativeWindow != nullptr);
        return true;
    }

    bool configureAudio()
    {
        if (!hasAudioTrack) {
            return true;
        }
        struct stat st {};
        if (::fstat(audioFd, &st) != 0 || st.st_size <= 0) {
            qCritical() << "A1 audio fstat failed";
            return false;
        }
        audioExtractor = AMediaExtractor_new();
        if (audioExtractor == nullptr ||
            AMediaExtractor_setDataSourceFd(audioExtractor, audioFd, 0,
                                            static_cast<off64_t>(st.st_size)) != AMEDIA_OK) {
            qCritical() << "A1 audio setDataSourceFd failed";
            return false;
        }
        AMediaExtractor_selectTrack(audioExtractor, audioTrack);

        AMediaFormat* format = AMediaExtractor_getTrackFormat(audioExtractor, audioTrack);
        if (format == nullptr) {
            qCritical() << "A1 no audio track format";
            return false;
        }
        const char* audioMime = nullptr;
        AMediaFormat_getString(format, AMEDIAFORMAT_KEY_MIME, &audioMime);
        const std::string audioMimeText = audioMime != nullptr ? audioMime : "audio/mp4a-latm";
        AMediaFormat_getInt32(format, AMEDIAFORMAT_KEY_SAMPLE_RATE, &audioSampleRate);
        AMediaFormat_getInt32(format, AMEDIAFORMAT_KEY_CHANNEL_COUNT, &audioChannels);
        AMediaFormat_setInt32(format, "pcm-encoding", 2); // ENCODING_PCM_16BIT

        audioCodec = AMediaCodec_createDecoderByType(audioMimeText.c_str());
        if (audioCodec == nullptr ||
            AMediaCodec_configure(audioCodec, format, nullptr, nullptr, 0) != AMEDIA_OK ||
            AMediaCodec_start(audioCodec) != AMEDIA_OK) {
            AMediaFormat_delete(format);
            qCritical() << "A1 audio codec start failed"
                        << QString::fromStdString(audioMimeText);
            return false;
        }
        AMediaFormat_delete(format);

        const int channelConfig = audioChannels >= 2 ? 12 /* CHANNEL_OUT_STEREO */
                                                    : 4 /* CHANNEL_OUT_MONO */;
        const int bytesPerSample = 2;
        const int minBuffer = QAndroidJniObject::callStaticMethod<jint>(
            "android/media/AudioTrack", "getMinBufferSize", "(III)I",
            audioSampleRate, channelConfig, bytesPerSample == 2 ? 2 : 3);
        const int bufferSize = qMax(minBuffer,
            audioSampleRate * qMax(1, audioChannels) * bytesPerSample / 5);
        audioTrackJni = QAndroidJniObject(
            "android/media/AudioTrack", "(IIIIII)V",
            3 /* STREAM_MUSIC */, audioSampleRate, channelConfig,
            2 /* ENCODING_PCM_16BIT */, bufferSize, 1 /* MODE_STREAM */);
        if (!audioTrackJni.isValid()) {
            qCritical() << "A1 AudioTrack create failed";
            return false;
        }
        audioBufferSize = bufferSize;
        audioBytesWritten = 0;
        audioReady = true;
        // AudioTrack 创建前可能已收到服务端 SetPortVolume（进房即下发）：
        // 这里补应用一次，避免起播后回到系统默认音量/未静音。
        const float initialLevel = muted_ ? 0.0f : (lastVolume_ / 100.0f);
        audioTrackJni.callMethod<void>("setVolume", "(FF)V",
                                        initialLevel, initialLevel);
        qInfo() << "A1 audio ready" << QString::fromStdString(audioMimeText)
                << audioSampleRate << audioChannels << "buffer" << bufferSize;
        return true;
    }

    void feedAudioInput()
    {
        if (audioInputEos || audioCodec == nullptr || audioExtractor == nullptr) {
            return;
        }
        const ssize_t index = AMediaCodec_dequeueInputBuffer(audioCodec, 10'000);
        if (index < 0) {
            return;
        }
        size_t capacity = 0;
        uint8_t* buffer = AMediaCodec_getInputBuffer(audioCodec, static_cast<size_t>(index),
                                                     &capacity);
        if (buffer == nullptr || capacity == 0) {
            return;
        }
        const ssize_t sampleSize =
            AMediaExtractor_readSampleData(audioExtractor, buffer, capacity);
        if (sampleSize < 0) {
            AMediaCodec_queueInputBuffer(audioCodec, static_cast<size_t>(index), 0, 0, 0,
                                         AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
            audioInputEos = true;
            return;
        }
        const int64_t pts = AMediaExtractor_getSampleTime(audioExtractor);
        AMediaCodec_queueInputBuffer(audioCodec, static_cast<size_t>(index), 0,
                                     static_cast<size_t>(sampleSize),
                                     static_cast<uint64_t>(pts < 0 ? 0 : pts), 0);
        AMediaExtractor_advance(audioExtractor);
    }

    bool waitForAudioPts(int64_t ptsUs)
    {
        for (;;) {
            std::unique_lock<std::mutex> lock(mutex);
            if (stopping || pendingSeek) {
                return false;
            }
            if (exactSeekDecoding) {
                return true;
            }
            if (renderOneFrame || audioPrefillRequested || mode == Mode::Preroll) {
                return true;
            }
            if (mode != Mode::Playing) {
                return false;
            }
            const double target = static_cast<double>(anchorLocalUs) +
                (static_cast<double>(ptsUs) - static_cast<double>(anchorMediaUs)) / rate;
            const protocol::MonoUs now = config.localNow();
            if (static_cast<double>(now) >= target) {
                return true;
            }
            cv.wait_for(lock, std::chrono::milliseconds(2));
        }
    }

    void applyAudioRate(double value)
    {
        if (!audioReady || !audioTrackJni.isValid() || audioSampleRate <= 0) {
            return;
        }
        const int newRate = static_cast<int>(audioSampleRate * value);
        const jint result = audioTrackJni.callMethod<jint>(
            "setPlaybackRate", "(IF)I", newRate, 1.0f);
        if (result < 0) {
            qWarning() << "A1 AudioTrack setPlaybackRate failed" << result;
        }
    }

    bool writeAudioPcm(uint8_t* data, size_t size)
    {
        if (!audioTrackJni.isValid() || data == nullptr || size == 0) {
            return false;
        }
        QAndroidJniEnvironment env;
        JNIEnv* jni = static_cast<JNIEnv*>(env);
        if (jni == nullptr) {
            return false;
        }
        jbyteArray array = jni->NewByteArray(static_cast<jsize>(size));
        if (array == nullptr) {
            return false;
        }
        jni->SetByteArrayRegion(array, 0, static_cast<jsize>(size),
                                reinterpret_cast<const jbyte*>(data));
        const jint written = audioTrackJni.callMethod<jint>(
            "write", "([BII)I", array, 0, static_cast<jint>(size));
        jni->DeleteLocalRef(array);
        if (written < 0) {
            qWarning() << "A1 AudioTrack write failed" << written;
            return false;
        }
        audioBytesWritten += static_cast<std::uint64_t>(written);
        return true;
    }

    void audioLoop()
    {
        std::uint64_t generation = seekGeneration;
        for (;;) {
            {
                std::unique_lock<std::mutex> lock(mutex);
                cv.wait(lock, [this] {
                    return stopping || exactSeekDecoding ||
                           mode == Mode::Preroll || mode == Mode::Playing;
                });
                if (stopping) {
                    break;
                }
            }
            if (generation != seekGeneration.load()) {
                generation = seekGeneration.load();
                protocol::PositionUs pos = 0;
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    pos = exactSeekDecoding ? exactSeekTargetUs : anchorMediaUs;
                    if (exactSeekDecoding) {
                        exactSeekAudioReady = !exactSeekHasAudio;
                    }
                }
                if (audioCodec != nullptr) {
                    AMediaCodec_flush(audioCodec);
                }
                if (audioExtractor != nullptr) {
                    AMediaExtractor_seekTo(audioExtractor,
                        static_cast<int64_t>(pos),
                        AMEDIAEXTRACTOR_SEEK_PREVIOUS_SYNC);
                }
                if (audioTrackJni.isValid()) {
                    audioTrackJni.callMethod<void>("flush", "()V");
                }
                audioInputEos = false;
                audioOutputEos = false;
                audioBytesWritten = 0;
                continue;
            }
            if (!audioReady || audioOutputEos) {
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
                continue;
            }
            {
                std::unique_lock<std::mutex> lock(mutex);
                if ((mode == Mode::Preroll || audioPrefillRequested) &&
                    audioBytesWritten.load() >=
                        static_cast<std::uint64_t>(audioBufferSize / 2)) {
                    // 预热只填半缓冲，避免把整条音轨提前解完并误判 EOS。
                    cv.wait_for(lock, std::chrono::milliseconds(5));
                    continue;
                }
            }

            feedAudioInput();
            AMediaCodecBufferInfo info {};
            const ssize_t index = AMediaCodec_dequeueOutputBuffer(audioCodec, &info, 10'000);
            if (index < 0) {
                continue;
            }
            bool exactDecoding = false;
            {
                std::lock_guard<std::mutex> lock(mutex);
                exactDecoding = exactSeekDecoding;
            }
            if (info.size > 0) {
                if (exactDecoding) {
                    const std::int64_t target =
                        static_cast<std::int64_t>(exactSeekTargetUs);
                    const bool eos =
                        (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) != 0;
                    if (info.presentationTimeUs < target) {
                        AMediaCodec_releaseOutputBuffer(
                            audioCodec, static_cast<size_t>(index), false);
                        if (eos) {
                            std::lock_guard<std::mutex> lock(mutex);
                            exactSeekAudioReady = true;
                        }
                        continue;
                    }
                    {
                        std::lock_guard<std::mutex> lock(mutex);
                        exactSeekAudioReady = true;
                    }
                    qInfo() << "A1 exact audio ready pts"
                            << info.presentationTimeUs << "target" << target;
                    cv.notify_all();
                    {
                        std::unique_lock<std::mutex> lock(mutex);
                        cv.wait(lock, [this] {
                            return stopping || pendingSeek || !exactSeekDecoding;
                        });
                        if (stopping || pendingSeek) {
                            lock.unlock();
                            AMediaCodec_releaseOutputBuffer(
                                audioCodec, static_cast<size_t>(index), false);
                            continue;
                        }
                    }
                }
                if (!waitForAudioPts(info.presentationTimeUs)) {
                    AMediaCodec_releaseOutputBuffer(audioCodec, static_cast<size_t>(index), false);
                    continue;
                }
                size_t capacity = 0;
                uint8_t* data = AMediaCodec_getOutputBuffer(
                    audioCodec, static_cast<size_t>(index), &capacity);
                if (data != nullptr && static_cast<size_t>(info.size) <= capacity) {
                    writeAudioPcm(data + static_cast<size_t>(info.offset),
                                  static_cast<size_t>(info.size));
                }
            }
            AMediaCodec_releaseOutputBuffer(audioCodec, static_cast<size_t>(index), false);
            if ((info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) != 0) {
                audioOutputEos = true;
                if (exactDecoding) {
                    std::lock_guard<std::mutex> lock(mutex);
                    exactSeekAudioReady = true;
                    qInfo() << "A1 exact audio eos ready";
                }
                cv.notify_all();
                qInfo() << "A1 audio end of stream";
            }
        }
    }

    bool requestSeek(protocol::PositionUs positionUs, bool exact)
    {
        sdk::PlayerPortState state = sdk::PlayerPortState::Idle;
        {
            std::lock_guard<std::mutex> lock(mutex);
            state = status.state;
        }
        if (state == sdk::PlayerPortState::Idle ||
            state == sdk::PlayerPortState::Error) {
            return false;
        }
        {
            std::lock_guard<std::mutex> lock(mutex);
            pendingSeek = true;
            pendingSeekExact = exact;
            pendingSeekAnchorAtRequest = false;
            pendingSeekUs = positionUs;
            nudgeUntilUs = 0;
            rate = 1.0;
            status.positionUs = positionUs;
        }
        cv.notify_all();
        return true;
    }

    void seekInternal(protocol::PositionUs pos, bool exact = false,
                      bool anchorAtRequest = false)
    {
        const protocol::MonoUs requestedAtUs = config.localNow();
        if (codec != nullptr) {
            AMediaCodec_flush(codec);
        }
        if (extractor != nullptr) {
            const media_status_t seekStatus = AMediaExtractor_seekTo(
                extractor, static_cast<int64_t>(pos),
                AMEDIAEXTRACTOR_SEEK_PREVIOUS_SYNC);
            qInfo() << "A1 extractor seekTo" << pos
                    << "status" << static_cast<int>(seekStatus);
        }
        inputEos = false;
        outputEos = false;
        {
            std::lock_guard<std::mutex> lock(mutex);
            const protocol::MonoUs now = config.localNow();
            anchorLocalUs = anchorAtRequest ? requestedAtUs : now;
            anchorMediaUs = pos;
            rate = 1.0;
            nudgeUntilUs = 0;
            status.positionUs = pos;
            status.lastFramePtsUs = 0;
            status.lastFramePresentUs = 0;
            if (exact) {
                exactSeekTargetUs = pos;
                exactSeekDecoding = true;
                exactSeekVideoReady = false;
                exactSeekHasAudio = hasAudioTrack && audioReady;
                exactSeekAudioReady = !exactSeekHasAudio;
                exactSawFlushEos = false;
                qInfo() << "A1 exact seek" << pos;
            } else {
                exactSeekDecoding = false;
                exactSeekVideoReady = false;
                exactSeekAudioReady = false;
                exactSeekHasAudio = false;
                if (mode == Mode::Paused || mode == Mode::Preroll) {
                    renderOneFrame = true;
                }
                qInfo() << "A1 seek" << pos;
            }
        }
        ++seekGeneration;
        cv.notify_all();
    }

    bool waitForPts(int64_t ptsUs)
    {
        for (;;) {
            std::unique_lock<std::mutex> lock(mutex);
            if (stopping || pendingSeek) {
                return false;
            }
            if (exactSeekDecoding) {
                return true;
            }
            if (renderOneFrame || mode == Mode::Preroll) {
                return true;
            }
            if (mode != Mode::Playing) {
                return false;
            }
            const double target = static_cast<double>(anchorLocalUs) +
                (static_cast<double>(ptsUs) - static_cast<double>(anchorMediaUs)) / rate;
            const protocol::MonoUs now = config.localNow();
            if (static_cast<double>(now) >= target) {
                return true;
            }
            cv.wait_for(lock, std::chrono::milliseconds(2));
        }
    }

    void recordRendered(int64_t ptsUs)
    {
        std::lock_guard<std::mutex> lock(mutex);
        if (renderOneFrame) {
            renderOneFrame = false;
        }
        status.lastFramePtsUs = ptsUs > 0 ? static_cast<protocol::PositionUs>(ptsUs) : 0;
        status.lastFramePresentUs = config.localNow();
        ++status.presentedFrames;
        ++renderedFrames;
        ++fpsWindowFrames;

        const protocol::MonoUs now = status.lastFramePresentUs;
        if (fpsWindowStartUs == 0) {
            fpsWindowStartUs = now;
        } else if (now >= fpsWindowStartUs + 1'000'000) {
            const double fps = static_cast<double>(fpsWindowFrames) * 1'000'000.0 /
                static_cast<double>(now - fpsWindowStartUs);
            const jint audioHead = audioReady && audioTrackJni.isValid()
                ? audioTrackJni.callMethod<jint>("getPlaybackHeadPosition", "()I")
                : -1;
            qInfo() << "A1 render fps" << QString::number(fps, 'f', 2)
                    << "frames" << renderedFrames << "pts" << ptsUs
                    << "audioHead" << audioHead;
            fpsWindowStartUs = now;
            fpsWindowFrames = 0;
        }

        if (mode == Mode::Preroll) {
            status.firstFrameReady = true;
            status.audioAvailable = hasAudioTrack ? audioReady : true;
            status.clockQualityOk = true;
            status.positionUs = anchorMediaUs;
            mode = Mode::Paused;
            status.state = sdk::PlayerPortState::Ready;
            if (!loggedFirstFrame) {
                loggedFirstFrame = true;
                qInfo() << "A1 first frame" << videoWidth << videoHeight
                        << "pts" << ptsUs;
            }
            cv.notify_all();
        }
    }

    void feedInput()
    {
        if (inputEos || codec == nullptr || extractor == nullptr) {
            return;
        }
        const ssize_t index = AMediaCodec_dequeueInputBuffer(codec, 10'000);
        if (index < 0) {
            return;
        }
        size_t capacity = 0;
        uint8_t* buffer = AMediaCodec_getInputBuffer(codec, static_cast<size_t>(index), &capacity);
        if (buffer == nullptr || capacity == 0) {
            return;
        }
        if (!loggedInputCapacity) {
            loggedInputCapacity = true;
            qInfo() << "A1 video input capacity" << capacity;
        }
        const ssize_t sampleSize = AMediaExtractor_readSampleData(extractor, buffer, capacity);
        if (sampleSize < 0) {
            AMediaCodec_queueInputBuffer(codec, static_cast<size_t>(index), 0, 0, 0,
                                         AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
            inputEos = true;
            return;
        }
        if (static_cast<size_t>(sampleSize) >= capacity) {
            qWarning() << "A1 input sample truncated" << sampleSize << ">=" << capacity;
        }
        const int64_t pts = AMediaExtractor_getSampleTime(extractor);
        const media_status_t queued = AMediaCodec_queueInputBuffer(
            codec, static_cast<size_t>(index), 0, static_cast<size_t>(sampleSize),
            static_cast<uint64_t>(pts < 0 ? 0 : pts), 0);
        if (queued != AMEDIA_OK) {
            qWarning() << "A1 queueInputBuffer failed" << static_cast<int>(queued);
            return;
        }
        AMediaExtractor_advance(extractor);
    }

    void decodeLoop()
    {
        lastVideoOutputUs = config.localNow();
        stallResyncDone = false;
        for (;;) {
            {
                std::unique_lock<std::mutex> lock(mutex);
                cv.wait(lock, [this] {
                    return stopping || pendingSeek || exactSeekDecoding ||
                           mode == Mode::Preroll || mode == Mode::Playing;
                });
                if (stopping) {
                    break;
                }
            }
            // 4K OMX 偶发卡死：输出完全停住时主动 flush 并从同步帧重取一次。
            // 只做一次，避免反复冲刷；仍无输出则由下一轮 prepare 重建解码器恢复。
            if (!stallResyncDone && codec != nullptr && !pendingSeek &&
                !exactSeekDecoding && mode == Mode::Playing &&
                lastVideoOutputUs != 0 &&
                config.localNow() - lastVideoOutputUs > 3'000'000) {
                stallResyncDone = true;
                qWarning() << "A1 output stall >3s, resync";
                seekInternal(positionLocked(config.localNow()));
                lastVideoOutputUs = config.localNow();
                continue;
            }

            if (pendingSeek) {
                protocol::PositionUs pos = 0;
                bool exact = false;
                bool anchorAtRequest = false;
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    pos = pendingSeekUs;
                    exact = pendingSeekExact;
                    anchorAtRequest = pendingSeekAnchorAtRequest;
                    pendingSeek = false;
                    pendingSeekExact = false;
                    pendingSeekAnchorAtRequest = false;
                }
                seekInternal(pos, exact, anchorAtRequest);
                continue;
            }

            feedInput();
            if (codec == nullptr) {
                break;
            }

            AMediaCodecBufferInfo info {};
            const ssize_t index = AMediaCodec_dequeueOutputBuffer(codec, &info, 10'000);
            if (index >= 0) {
                lastVideoOutputUs = config.localNow();
                bool exactPending = false;
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    exactPending = exactSeekDecoding;
                }
                if (exactPending) {
                    const std::int64_t target =
                        static_cast<std::int64_t>(exactSeekTargetUs);
                    const bool eos = (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) != 0;
                    if (info.presentationTimeUs < target) {
                        AMediaCodec_releaseOutputBuffer(
                            codec, static_cast<size_t>(index), false);
                        if (eos) {
                            if (!exactSawFlushEos) {
                                exactSawFlushEos = true;
                                qInfo() << "A1 exact seek ignored flush EOS";
                            } else {
                                // 目标帧超过素材末尾：结束定位，不渲染旧帧。
                                {
                                    std::lock_guard<std::mutex> lock(mutex);
                                    exactSeekVideoReady = true;
                                    exactSeekDecoding = false;
                                    anchorLocalUs = config.localNow();
                                    anchorMediaUs = exactSeekTargetUs;
                                    rate = 1.0;
                                    nudgeUntilUs = 0;
                                }
                                qInfo() << "A1 exact seek target beyond EOF" << target;
                                cv.notify_all();
                            }
                        }
                        continue;
                    }
                    {
                        std::lock_guard<std::mutex> lock(mutex);
                        exactSeekVideoReady = true;
                    }
                    qInfo() << "A1 exact video ready pts"
                            << info.presentationTimeUs << "target" << target;
                    cv.notify_all();
                    {
                        std::unique_lock<std::mutex> lock(mutex);
                        cv.wait(lock, [this] {
                            return stopping || pendingSeek || !exactSeekDecoding ||
                                   (exactSeekVideoReady && exactSeekAudioReady);
                        });
                        if (stopping || pendingSeek || !exactSeekDecoding) {
                            lock.unlock();
                            AMediaCodec_releaseOutputBuffer(
                                codec, static_cast<size_t>(index), false);
                            continue;
                        }
                        exactSeekDecoding = false;
                        anchorLocalUs = config.localNow();
                        anchorMediaUs = exactSeekTargetUs;
                        rate = 1.0;
                        nudgeUntilUs = 0;
                        qInfo() << "A1 exact video finish target"
                                << exactSeekTargetUs;
                        if (mode == Mode::Paused || mode == Mode::Preroll) {
                            renderOneFrame = true;
                        }
                    }
                    cv.notify_all();
                    const media_status_t released = AMediaCodec_releaseOutputBuffer(
                        codec, static_cast<size_t>(index), true);
                    if (released == AMEDIA_OK) {
                        recordRendered(info.presentationTimeUs);
                    } else {
                        qWarning() << "A1 releaseOutputBuffer failed"
                                   << static_cast<int>(released);
                    }
                    continue;
                }
                // 落后超过一帧：不提交到 Surface，直接丢帧追赶计划轴。
                bool dropLagging = false;
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    if (mode == Mode::Playing && !exactSeekDecoding) {
                        const protocol::PositionUs due = positionLocked(config.localNow());
                        if (info.presentationTimeUs + 33'000 < due) {
                            ++status.droppedFrames;
                            dropLagging = true;
                        }
                    }
                }
                if (dropLagging) {
                    AMediaCodec_releaseOutputBuffer(codec, static_cast<size_t>(index), false);
                    continue;
                }
                if (!waitForPts(info.presentationTimeUs)) {
                    AMediaCodec_releaseOutputBuffer(codec, static_cast<size_t>(index), false);
                    continue;
                }
                const media_status_t released =
                    AMediaCodec_releaseOutputBuffer(codec, static_cast<size_t>(index), true);
                if (released != AMEDIA_OK) {
                    qWarning() << "A1 releaseOutputBuffer failed" << static_cast<int>(released);
                } else {
                    recordRendered(info.presentationTimeUs);
                }
                if ((info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) != 0 &&
                    !outputEos) {
                    outputEos = true;
                    qInfo() << "A1 end of stream, loop to 0";
                    {
                        std::lock_guard<std::mutex> lock(mutex);
                        pendingSeek = true;
                        pendingSeekExact = false;
                        pendingSeekUs = 0;
                    }
                    cv.notify_all();
                }
            } else if (index == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
                AMediaFormat* outputFormat = AMediaCodec_getOutputFormat(codec);
                if (outputFormat != nullptr) {
                    qInfo() << "A1 output format" << AMediaFormat_toString(outputFormat);
                    AMediaFormat_delete(outputFormat);
                }
            }
        }
    }

    void teardown()
    {
        if (audioTrackJni.isValid()) {
            audioTrackJni.callMethod<void>("stop", "()V");
            audioTrackJni.callMethod<void>("release", "()V");
            audioTrackJni = QAndroidJniObject();
        }
        if (audioCodec != nullptr) {
            AMediaCodec_stop(audioCodec);
            AMediaCodec_delete(audioCodec);
            audioCodec = nullptr;
        }
        if (audioExtractor != nullptr) {
            AMediaExtractor_delete(audioExtractor);
            audioExtractor = nullptr;
        }
        if (audioFd >= 0) {
            ::close(audioFd);
            audioFd = -1;
        }
        audioReady = false;
        hasAudioTrack = false;
        audioInputEos = false;
        audioOutputEos = false;
        audioPrefillRequested = false;
        if (codec != nullptr) {
            AMediaCodec_stop(codec);
            AMediaCodec_delete(codec);
            codec = nullptr;
        }
        if (extractor != nullptr) {
            AMediaExtractor_delete(extractor);
            extractor = nullptr;
        }
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
        // 注意：这里不销毁 SurfaceView。渲染面跨轮复用可避免 4K 每轮重建带来的
        // 花屏与闪黑；仅由析构或预热彻底失败时显式销毁（见 destroySurface 调用点）。
    }

    // 每次预热尝试开始前复位状态：连素材轨道索引一起清，避免上一轮 4K 轨道残留。
    void resetForPrepare(protocol::PositionUs startPositionUs)
    {
        std::lock_guard<std::mutex> lock(mutex);
        status = {};
        status.state = sdk::PlayerPortState::Preparing;
        status.positionUs = startPositionUs;
        mode = Mode::Preroll;
        this->startPositionUs = startPositionUs;
        prepareStartedAtUs = config.localNow();
        stopping = false;
        startPending = false;
        pendingSeek = false;
        pendingSeekExact = false;
        exactSeekDecoding = false;
        exactSeekVideoReady = false;
        exactSeekAudioReady = false;
        exactSeekHasAudio = false;
        renderOneFrame = true;
        inputEos = false;
        outputEos = false;
        anchorLocalUs = prepareStartedAtUs;
        anchorMediaUs = startPositionUs;
        rate = 1.0;
        nudgeUntilUs = 0;
        renderedFrames = 0;
        fpsWindowStartUs = 0;
        fpsWindowFrames = 0;
        loggedFirstFrame = false;
        loggedInputCapacity = false;
        stallResyncDone = false;
        lastVideoOutputUs = 0;
        videoTrack = 0;
        audioTrack = 0;
        hasAudioTrack = false;
        audioReady = false;
        audioInputEos = false;
        audioOutputEos = false;
        audioPrefillRequested = false;
        audioFd = -1;
        audioExtractor = nullptr;
        audioCodec = nullptr;
        audioTrackJni = QAndroidJniObject();
        seekGeneration = 0;
    }

    // 单次预热尝试失败后的收尾：停线程、释放解码器与 Surface，等待下一次重试。
    void abortAttempt()
    {
        {
            std::lock_guard<std::mutex> lock(mutex);
            stopping = true;
            if (mode != Mode::Idle) {
                mode = Mode::Stopping;
            }
        }
        cv.notify_all();
        if (audioThread.joinable()) {
            audioThread.join();
        }
        if (decodeThread.joinable()) {
            decodeThread.join();
        }
        teardown();
    }

    void doStart(protocol::PositionUs pos)
    {
        // 音频预填只发请求，不阻塞起播锚点；音频线程会按模式继续填充。
        if (audioReady && audioTrackJni.isValid()) {
            {
                std::lock_guard<std::mutex> lock(mutex);
                audioPrefillRequested = true;
            }
            cv.notify_all();
            qInfo() << "A1 audio prefill async" << audioBytesWritten.load()
                    << "of" << audioBufferSize;
        }
        protocol::PositionUs target = pos;
        bool catchUp = false;
        {
            std::lock_guard<std::mutex> lock(mutex);
            // 以计划起播时刻为锚点：已经迟到就跳过落后内容，由解码线程丢帧追赶。
            const protocol::MonoUs hostNowUs = config.hostNow();
            if (startAtHostMonoUs != 0 && hostNowUs > startAtHostMonoUs) {
                target = pos + (hostNowUs - startAtHostMonoUs);
                if (status.durationUs > 0 && target > status.durationUs) {
                    target = status.durationUs;
                }
                catchUp = target > pos;
                if (catchUp) {
                    pendingSeek = true;
                    pendingSeekUs = target;
                    pendingSeekExact = false;
                    pendingSeekAnchorAtRequest = true;
                }
            }
            startPending = false;
            anchorLocalUs = config.localNow();
            anchorMediaUs = target;
            rate = 1.0;
            nudgeUntilUs = 0;
            renderOneFrame = false;
            audioPrefillRequested = false;
            mode = Mode::Playing;
            status.state = sdk::PlayerPortState::Playing;
            status.positionUs = target;
        }
        if (catchUp) {
            qInfo() << "A1 start catch-up" << (target - pos) << "us target" << target;
        }
        cv.notify_all();
        if (audioReady && audioTrackJni.isValid()) {
            audioTrackJni.callMethod<void>("play", "()V");
        }
        if (listener != nullptr) {
            listener->onPlayerStateChanged(sdk::PlayerPortState::Playing, target);
        }
    }
};

NativeSurfacePlayerPort::NativeSurfacePlayerPort(NativeSurfacePlayerConfig config,
                                                 QObject* parent)
    : QObject(parent), impl_(std::make_unique<Impl>(std::move(config)))
{
}

NativeSurfacePlayerPort::~NativeSurfacePlayerPort()
{
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->stopping = true;
    }
    impl_->cv.notify_all();
    if (impl_->audioThread.joinable()) {
        impl_->audioThread.join();
    }
    if (impl_->decodeThread.joinable()) {
        impl_->decodeThread.join();
    }
}

void NativeSurfacePlayerPort::setListener(sdk::IPlayerPortListener* listener)
{
    impl_->listener = listener;
}

bool NativeSurfacePlayerPort::prepare(const std::string& materialPath,
                                      protocol::PositionUs startPositionUs)
{
    if (materialPath.empty()) {
        impl_->fail("material path is empty");
        return false;
    }
    if (impl_->preparing) {
        // 播放器错误回调里监听者会同步重入 prepare；此时外层尚未返回，
        // 允许重入会破坏刚建好的解码器，直接忽略，由外层重试负责恢复。
        qWarning() << "A1 prepare re-entered, ignored";
        return false;
    }
    impl_->preparing = true;
    if (impl_->decodeThread.joinable()) {
        // 上一轮自然播完后线程尚未回收（Follow 模式轮间不经过 stop），
        // 直接拒绝会让下一轮 prepare 失败；这里先完成上一轮收尾再准备新素材。
        {
            std::lock_guard<std::mutex> lock(impl_->mutex);
            impl_->stopping = true;
            if (impl_->mode != Impl::Mode::Idle) {
                impl_->mode = Impl::Mode::Stopping;
            }
        }
        impl_->cv.notify_all();
        if (impl_->audioThread.joinable()) {
            impl_->audioThread.join();
        }
        impl_->decodeThread.join();
        impl_->teardown();
    }
    // 首次尝试才通知 Preparing：重试对外仍是一次预热。
    impl_->resetForPrepare(startPositionUs);
    if (impl_->listener != nullptr) {
        impl_->listener->onPlayerStateChanged(sdk::PlayerPortState::Preparing, startPositionUs);
    }

    // 4K 硬解偶发 OMX 错误（0x80001005）后 dequeueOutputBuffer 永远返回 -1。
    // prepare 由 UI 线程调用，等待首帧必须严格限时，否则解码器一卡顿整个界面
    // （含状态栏时间码）就会冻结数秒。超时后不重试、不判失败：解码线程继续跑，
    // 首帧晚到就晚播；下一轮 prepare 会重建解码器，自动恢复。
    constexpr int kMaxAttempts = 3;
    constexpr int kPrerollWaitMs = 1000;
    bool ready = false;
    for (int attempt = 0; attempt < kMaxAttempts && !ready; ++attempt) {
        if (attempt > 0) {
            impl_->resetForPrepare(startPositionUs);
        }
        if (!impl_->openMedia(materialPath)) {
            qWarning() << "A1 preroll attempt" << attempt << "open media failed";
            impl_->abortAttempt();
            continue;
        }
        if (!impl_->createSurface()) {
            qWarning() << "A1 preroll attempt" << attempt << "create surface failed";
            impl_->abortAttempt();
            continue;
        }
        if (!impl_->waitForSurface()) {
            qWarning() << "A1 preroll attempt" << attempt << "surface not ready";
            impl_->abortAttempt();
            continue;
        }
        // 先定位再启动解码器：对刚 start 的 OMX 解码器立即 flush 会触发错误。
        impl_->seekInternal(startPositionUs);
        if (!impl_->configureCodec()) {
            qWarning() << "A1 preroll attempt" << attempt << "configure codec failed";
            impl_->abortAttempt();
            continue;
        }
        if (!impl_->configureAudio()) {
            qWarning() << "A1 preroll attempt" << attempt << "configure audio failed";
            impl_->abortAttempt();
            continue;
        }

        impl_->decodeThread = std::thread([this] { impl_->decodeLoop(); });
        if (impl_->hasAudioTrack) {
            impl_->audioThread = std::thread([this] { impl_->audioLoop(); });
        }

        const auto deadline = std::chrono::steady_clock::now() +
            std::chrono::milliseconds(kPrerollWaitMs);
        bool timedOut = false;
        for (;;) {
            sdk::PlayerPortState state = sdk::PlayerPortState::Idle;
            {
                std::lock_guard<std::mutex> lock(impl_->mutex);
                state = impl_->status.state;
            }
            if (state == sdk::PlayerPortState::Ready) {
                ready = true;
                break;
            }
            if (state == sdk::PlayerPortState::Error) {
                break;
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                qWarning() << "A1 preroll wait exceeded" << kPrerollWaitMs
                           << "ms, continue async";
                timedOut = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        if (timedOut) {
            // 保留已启动的解码线程，首帧到达后状态会自然转为 Ready。
            impl_->preparing = false;
            return true;
        }
        if (!ready) {
            impl_->abortAttempt();
        }
    }
    if (!ready) {
        // 所有尝试都在建链阶段失败：销毁渲染面，下一轮重新创建。
        impl_->destroySurface();
        impl_->fail("preroll failed");
        impl_->preparing = false;
        return false;
    }
    impl_->preparing = false;
    qInfo() << "A1 prepared" << materialPath.c_str() << "start" << startPositionUs;
    return true;
}

bool NativeSurfacePlayerPort::start(protocol::PositionUs positionUs,
                                    protocol::MonoUs startAtHostMonoUs)
{
    sdk::PlayerPortState state = sdk::PlayerPortState::Idle;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        state = impl_->status.state;
    }
    if (state != sdk::PlayerPortState::Ready) {
        return false;
    }
    impl_->startPositionUs = positionUs;
    impl_->startAtHostMonoUs = startAtHostMonoUs;
    if (startAtHostMonoUs != 0 && impl_->config.hostNow() < startAtHostMonoUs) {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->startPending = true;
        return true;
    }
    impl_->doStart(positionUs);
    return true;
}

bool NativeSurfacePlayerPort::pause()
{
    sdk::PlayerPortState state = sdk::PlayerPortState::Idle;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        state = impl_->status.state;
    }
    if (state != sdk::PlayerPortState::Playing) {
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        const protocol::MonoUs now = impl_->config.localNow();
        impl_->anchorMediaUs = impl_->positionLocked(now);
        impl_->anchorLocalUs = now;
        impl_->rate = 1.0;
        impl_->nudgeUntilUs = 0;
        impl_->mode = Impl::Mode::Paused;
        impl_->status.state = sdk::PlayerPortState::Paused;
        impl_->status.positionUs = impl_->anchorMediaUs;
    }
    if (impl_->audioTrackJni.isValid()) {
        impl_->audioTrackJni.callMethod<void>("pause", "()V");
    }
    impl_->cv.notify_all();
    return true;
}

bool NativeSurfacePlayerPort::resume()
{
    sdk::PlayerPortState state = sdk::PlayerPortState::Idle;
    protocol::PositionUs pos = 0;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        state = impl_->status.state;
        pos = impl_->anchorMediaUs;
    }
    if (state != sdk::PlayerPortState::Paused) {
        return false;
    }
    impl_->doStart(pos);
    return true;
}

bool NativeSurfacePlayerPort::seek(protocol::PositionUs positionUs)
{
    return impl_->requestSeek(positionUs, false);
}

bool NativeSurfacePlayerPort::seekExact(protocol::PositionUs positionUs)
{
    return impl_->requestSeek(positionUs, true);
}

bool NativeSurfacePlayerPort::nudgeClock(std::int64_t deltaUs)
{
    sdk::PlayerPortState state = sdk::PlayerPortState::Idle;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        state = impl_->status.state;
    }
    if (state != sdk::PlayerPortState::Playing) {
        return false;
    }
    if (deltaUs == 0) {
        return true;
    }
    constexpr std::int64_t kWindowUs = 300'000;
    double correction = static_cast<double>(deltaUs) / static_cast<double>(kWindowUs);
    double nextRate = 1.0 + correction;
    nextRate = std::max(0.75, std::min(1.25, nextRate));
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        const protocol::MonoUs now = impl_->config.localNow();
        impl_->anchorMediaUs = impl_->positionLocked(now);
        impl_->anchorLocalUs = now;
        impl_->rate = nextRate;
        impl_->nudgeUntilUs = now + static_cast<protocol::MonoUs>(kWindowUs);
    }
    impl_->applyAudioRate(nextRate);
    if (!impl_->loggedNudge) {
        impl_->loggedNudge = true;
        qInfo() << "A1 nudgeClock first" << deltaUs << "rate" << nextRate;
    }
    return true;
}

bool NativeSurfacePlayerPort::stop()
{
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->stopping = true;
        if (impl_->mode != Impl::Mode::Idle) {
            impl_->mode = Impl::Mode::Stopping;
        }
    }
    impl_->cv.notify_all();
    if (impl_->audioThread.joinable()) {
        impl_->audioThread.join();
    }
    if (impl_->decodeThread.joinable()) {
        impl_->decodeThread.join();
    }
    impl_->teardown();
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->status = {};
        impl_->status.state = sdk::PlayerPortState::Stopped;
        impl_->mode = Impl::Mode::Idle;
        impl_->startPending = false;
    }
    if (impl_->listener != nullptr) {
        impl_->listener->onPlayerStateChanged(sdk::PlayerPortState::Stopped, 0);
    }
    return true;
}

bool NativeSurfacePlayerPort::setMuted(bool muted)
{
    impl_->muted_ = muted;
    if (!impl_->audioTrackJni.isValid()) {
        // 音轨尚未创建：状态已记录，configureAudio 创建后补应用。
        return true;
    }
    const float level = muted ? 0.0f : (impl_->lastVolume_ / 100.0f);
    impl_->audioTrackJni.callMethod<void>("setVolume", "(FF)V", level, level);
    return true;
}

bool NativeSurfacePlayerPort::setVolume(std::uint8_t volume)
{
    // IPlayerPort 契约是 0-100 百分比，AudioTrack 需要 0.0-1.0 增益。
    impl_->lastVolume_ = volume > 100 ? 100 : volume;
    if (!impl_->audioTrackJni.isValid()) {
        // 音轨尚未创建：状态已记录，configureAudio 创建后补应用。
        return true;
    }
    const float level = impl_->muted_ ? 0.0f : (impl_->lastVolume_ / 100.0f);
    impl_->audioTrackJni.callMethod<void>("setVolume", "(FF)V", level, level);
    return true;
}

sdk::PlayerPortStatus NativeSurfacePlayerPort::status() const
{
    std::lock_guard<std::mutex> lock(impl_->mutex);
    sdk::PlayerPortStatus result = impl_->status;
    if (impl_->mode == Impl::Mode::Playing || impl_->mode == Impl::Mode::Paused) {
        result.positionUs = impl_->positionLocked(impl_->config.localNow());
    }
    return result;
}

void NativeSurfacePlayerPort::tick()
{
    const protocol::MonoUs now = impl_->config.localNow();
    bool doStart = false;
    bool nudgeEnded = false;
    protocol::PositionUs startPos = 0;
    std::string timeout;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        sdk::PlayerPortState state = impl_->status.state;
        if (state == sdk::PlayerPortState::Preparing &&
            impl_->prepareStartedAtUs != 0 &&
            now >= impl_->prepareStartedAtUs &&
            now - impl_->prepareStartedAtUs >
                static_cast<protocol::MonoUs>(impl_->config.prepareTimeoutMs) * 1000) {
            timeout = "prepare timeout";
        }
        if (impl_->startPending && impl_->startAtHostMonoUs != 0 &&
            impl_->config.hostNow() >= impl_->startAtHostMonoUs) {
            doStart = true;
            startPos = impl_->startPositionUs;
        }
        if (impl_->nudgeUntilUs != 0 && now >= impl_->nudgeUntilUs) {
            impl_->anchorMediaUs = impl_->positionLocked(now);
            impl_->anchorLocalUs = now;
            impl_->rate = 1.0;
            impl_->nudgeUntilUs = 0;
            nudgeEnded = true;
        }
    }
    if (!timeout.empty()) {
        impl_->fail(timeout);
        return;
    }
    if (nudgeEnded) {
        impl_->applyAudioRate(1.0);
        qInfo() << "A1 nudge reset rate 1.0";
    }
    if (doStart) {
        impl_->doStart(startPos);
    }
}

void NativeSurfacePlayerPort::setVideoGeometry(int x, int y, int width, int height)
{
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->geometry = QRect(x, y, width, height);
    }
    impl_->applySurfaceLayout();
}

#endif

} // namespace syncplayer::player
