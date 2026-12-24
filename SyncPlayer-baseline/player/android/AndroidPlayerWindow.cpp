// [SYNCPLAYER v2-gpu] 修改文件：GPU 直绘模式下嵌入 QVideoWidget。
// 原始版本见 SyncPlayer-baseline/player/android/AndroidPlayerWindow.cpp。
#include "AndroidPlayerWindow.h"

#include <QCloseEvent>
#include <QHBoxLayout>
#include <QLabel>
#include <QMouseEvent>
#include <QPainter>
#include <QPushButton>
#include <QSlider>
#include <QTimer>
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <string>
#include <utility>

#ifdef Q_OS_ANDROID
#include <QAndroidJniObject>
#include <QtAndroid>
#endif

#include "syncplayer/player/QtMultimediaPlayerRuntime.h"

namespace syncplayer::player {
namespace {

// 状态聚合开关：默认开启；SYNC_PLAYER_STATE_JSON=0/false/off/no 时回退旧状态文本。
bool syncStateJsonEnabled()
{
    static const bool enabled = [] {
        const char* value = std::getenv("SYNC_PLAYER_STATE_JSON");
        if (value == nullptr || *value == '\0') {
            return true;
        }
        std::string text(value);
        std::transform(text.begin(), text.end(), text.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return !(text == "0" || text == "false" || text == "off" || text == "no");
    }();
    return enabled;
}

// 只把“需要用户注意”的素材状态常驻显示，完成提示不长期占用画面。
bool isMaterialHint(const QString& text)
{
    return text.contains(QStringLiteral("没有素材")) ||
        text.contains(QStringLiteral("不完整")) ||
        text.contains(QStringLiteral("同步中")) ||
        text.contains(QStringLiteral("正在同步")) ||
        text.contains(QStringLiteral("等待素材")) ||
        text.contains(QStringLiteral("未就绪")) ||
        text.contains(QStringLiteral("失败"));
}

#ifdef Q_OS_ANDROID
void setNativeText(QAndroidJniObject view, const QString& text)
{
    const QAndroidJniObject value = QAndroidJniObject::fromString(text);
    view.callMethod<void>("setText", "(Ljava/lang/CharSequence;)V", value.object());
}

// 悬浮层贴在左下角，距边 20dp。
void showNativePopup(const QAndroidJniObject& popup)
{
    const QAndroidJniObject activity = QtAndroid::androidActivity();
    if (!activity.isValid()) {
        return;
    }
    const QAndroidJniObject window = activity.callObjectMethod(
        "getWindow", "()Landroid/view/Window;");
    const QAndroidJniObject decor = window.callObjectMethod(
        "getDecorView", "()Landroid/view/View;");
    const QAndroidJniObject resources = activity.callObjectMethod(
        "getResources", "()Landroid/content/res/Resources;");
    const QAndroidJniObject metrics = resources.callObjectMethod(
        "getDisplayMetrics", "()Landroid/util/DisplayMetrics;");
    const jfloat density = metrics.getField<jfloat>("density");
    const auto dp = [density](int value) {
        return static_cast<jint>(value * density + 0.5f);
    };
    popup.callMethod<void>("showAtLocation", "(Landroid/view/View;III)V",
                           decor.object(), static_cast<jint>(0x53),
                           dp(20), dp(20));
}
#endif

} // namespace

AndroidPlayerWindow::AndroidPlayerWindow(QtMultimediaPlayerRuntime& runtime,
                                         QWidget* parent)
    : QWidget(parent)
    , runtime_(runtime)
{
    setWindowTitle(QStringLiteral("SyncPlayer"));
    nativeSurface_ = runtime.config().player.videoStrategy ==
        VideoOutputStrategy::NativeSurface;
    setAttribute(Qt::WA_OpaquePaintEvent, !nativeSurface_);
    if (nativeSurface_) {
        // A1 的 SurfaceView 使用 ZOrderOnTop，位于 Qt 控件之上；Qt 窗口本身不是
        // 真正透明窗口，无法通过换层序让控件浮在视频上，因此音量条改用原生悬浮层。
        setAttribute(Qt::WA_TranslucentBackground, true);
    }

    // GPU 直绘模式：把 QVideoWidget 作为子控件嵌入，Qt 用 shader 直接渲染
    // GLTextureHandle，避免每帧 FBO 读回（4K 下读回会成为主要瓶颈）。
    gpuVideo_ = runtime.config().player.gpuVideoOutput;
    if (gpuVideo_) {
        QWidget* video = runtime.videoWidget();
        if (video != nullptr) {
            video->setParent(this);
            video->show();
            updateGpuVideoGeometry();
        }
    }

    presentTimer_.setSingleShot(true);
    presentTimer_.setInterval(16);
    QObject::connect(&presentTimer_, &QTimer::timeout,
                     this, &AndroidPlayerWindow::presentPendingFrame);
    // 解码/抓取线程只投递最新帧，UI 线程按刷新节拍取帧，避免每帧都触发重绘。
    QObject::connect(&runtime_, &QtMultimediaPlayerRuntime::videoFrameReady,
                     this, &AndroidPlayerWindow::onVideoFrame,
                     Qt::QueuedConnection);
    QObject::connect(&runtime_, &QtMultimediaPlayerRuntime::clientStateChanged,
                     this, [this](int) { updateStatus(); });
    QObject::connect(&runtime_, &QtMultimediaPlayerRuntime::playbackStateChanged,
                     this, [this](int, qint64, bool, bool, bool) { updateStatus(); });
    QObject::connect(&runtime_, &QtMultimediaPlayerRuntime::clockSynced,
                     this, [this](qint64, quint64) { updateStatus(); });
    QObject::connect(&runtime_, &QtMultimediaPlayerRuntime::runtimeError,
                     this, [this](const QString& message) {
                         lastError_ = message;
                         updateStatus();
                     });
    // 素材状态直接映射到界面：本地没有文件、同步进度等都要可见。
    QObject::connect(&runtime_, &QtMultimediaPlayerRuntime::materialLibraryStatus,
                     this, [this](const QString& message) {
                         materialStatus_ = message;
                         updateStatus();
                     });

    // 本地音量滑杆：贴底左侧浮层，拖动即改本机音量，并上报给服务端。
    volumeBar_ = new QWidget(this);
    volumeBar_->setObjectName(QStringLiteral("VolumeBar"));
    volumeBar_->setStyleSheet(
        QStringLiteral("#VolumeBar { background-color: rgba(0, 0, 0, 150);"
                       " border-radius: 8px; }"));
    auto* volumeLayout = new QHBoxLayout(volumeBar_);
    volumeLayout->setContentsMargins(12, 4, 12, 4);
    volumeLayout->setSpacing(8);
    volumeTitle_ = new QLabel(QStringLiteral("音量"), volumeBar_);
    volumeTitle_->setStyleSheet(QStringLiteral("color: #dddddd;"));
    volumeSlider_ = new QSlider(Qt::Horizontal, volumeBar_);
    volumeSlider_->setRange(0, 100);
    volumeSlider_->setSingleStep(1);
    volumeSlider_->setPageStep(5);
    volumeSlider_->setMinimumWidth(120);
    volumeSlider_->setStyleSheet(QStringLiteral(
        "QSlider::groove:horizontal { height: 4px; background: #555555;"
        " border-radius: 2px; }"
        "QSlider::sub-page:horizontal { background: #4da3ff;"
        " border-radius: 2px; }"
        "QSlider::handle:horizontal { width: 16px; margin: -6px 0;"
        " border-radius: 8px; background: #ffffff; }"));
    volumeSlider_->setValue(runtime_.muted() ? 0 : runtime_.volume());
    // 点按/拖动一律按 x 比例定位，避免默认 pageStep 只能一档一档跳。
    volumeSlider_->installEventFilter(this);
    volumeValueLabel_ = new QLabel(QString::number(volumeSlider_->value()), volumeBar_);
    volumeValueLabel_->setMinimumWidth(28);
    volumeValueLabel_->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    volumeValueLabel_->setStyleSheet(QStringLiteral("color: #dddddd;"));
    muteButton_ = new QPushButton(
        runtime_.muted() ? QStringLiteral("已静音") : QStringLiteral("静音"), volumeBar_);
    muteButton_->setFocusPolicy(Qt::NoFocus);
    muteButton_->setStyleSheet(QStringLiteral(
        "QPushButton { color: #dddddd; background: rgba(255, 255, 255, 30);"
        " border: 1px solid #666666; border-radius: 4px; padding: 2px 8px; }"
        "QPushButton:pressed { background: rgba(77, 163, 255, 120); }"));
    volumeLayout->addWidget(volumeTitle_);
    volumeLayout->addWidget(volumeSlider_, 1);
    volumeLayout->addWidget(volumeValueLabel_);
    volumeLayout->addWidget(muteButton_);
    volumeBar_->raise();

    QObject::connect(volumeSlider_, &QSlider::valueChanged, this, [this](int value) {
        if (volumeValueLabel_ != nullptr) {
            volumeValueLabel_->setText(QString::number(value));
        }
        if (syncingVolume_) {
            return;
        }
        // 拖动即视为解除静音；setVolume 内部会向服务端上报。
        if (runtime_.muted()) {
            (void)runtime_.setMuted(false);
        }
        (void)runtime_.setVolume(value);
        restartVolumeHideTimer();
    });
    // 静音键：切换本机静音并上报；显示由 portVolumeChanged 统一回显。
    QObject::connect(muteButton_, &QPushButton::clicked, this, [this] {
        (void)runtime_.setMuted(!runtime_.muted());
        restartVolumeHideTimer();
    });
    // 服务端下发或本地修改后回显，避免循环触发。
    QObject::connect(&runtime_, &QtMultimediaPlayerRuntime::portVolumeChanged,
                     this, [this](int volume, bool muted) {
                         if (volumeSlider_ == nullptr) {
                             return;
                         }
                         const int shown = muted ? 0 : volume;
                         syncingVolume_ = true;
                         volumeSlider_->setValue(shown);
                         syncingVolume_ = false;
                         if (volumeValueLabel_ != nullptr) {
                             volumeValueLabel_->setText(QString::number(shown));
                         }
                         if (muteButton_ != nullptr) {
                             muteButton_->setText(muted ? QStringLiteral("已静音")
                                                        : QStringLiteral("静音"));
                         }
#ifdef Q_OS_ANDROID
                         if (nativeReady_) {
                             const int nativeShown = muted ? 0 : volume;
                             nativeLastProgress_ = nativeShown;
                             const QAndroidJniObject seek = nativeSeek_;
                             const QAndroidJniObject value = nativeValueLabel_;
                             const QAndroidJniObject mute = nativeMuteButton_;
                             const QAndroidJniObject popup = nativePopup_;
                             QtAndroid::runOnAndroidThread(
                                 [seek, value, mute, popup, nativeShown, muted] {
                                     seek.callMethod<void>("setProgress", "(I)V",
                                                           nativeShown);
                                     setNativeText(value,
                                                   QString::number(nativeShown));
                                     setNativeText(
                                         mute,
                                         muted ? QStringLiteral("已静音")
                                               : QStringLiteral("静音"));
                                     popup.callMethod<void>("update", "()V");
                                 });
                         }
#endif
                     });
    layoutVolumeBar();
    // 触摸界面才显示音量滑块，无操作 3 秒自动隐藏。
    volumeHideTimer_ = new QTimer(this);
    volumeHideTimer_->setSingleShot(true);
    volumeHideTimer_->setInterval(3000);
    QObject::connect(volumeHideTimer_, &QTimer::timeout, this, [this] {
#ifdef Q_OS_ANDROID
        if (nativeReady_) {
            if (nativeCollapsed_) {
                return;
            }
            nativeCollapsed_ = true;
            applyNativeOverlayCollapsed();
            return;
        }
#endif
        if (volumeCollapsed_) {
            return;
        }
        volumeCollapsed_ = true;
        applyVolumeBarCollapsed();
    });
    restartVolumeHideTimer();

#ifdef Q_OS_ANDROID
    if (nativeSurface_) {
        // 视频 SurfaceView 在 Qt 控件之上，Qt 音量条会被完全遮挡；原生直出改用
        // Android PopupWindow 悬浮层。
        volumeBar_->hide();
        createNativeVolumeOverlay();
    } else
#endif
    {
        applyVolumeBarCollapsed();
    }

    updateStatus();
}

void AndroidPlayerWindow::onVideoFrame(const QImage& image)
{
    if (image.isNull()) {
        return;
    }
    if (!pendingFrame_.isNull()) {
        ++droppedFrames_;
    }
    pendingFrame_ = image;
    if (!presentTimer_.isActive()) {
        presentTimer_.start();
    }
}

void AndroidPlayerWindow::presentPendingFrame()
{
    if (pendingFrame_.isNull()) {
        return;
    }
    frame_ = std::move(pendingFrame_);
    pendingFrame_ = QImage();
    scaledFrame_ = QImage();
    update();
}

void AndroidPlayerWindow::resizeEvent(QResizeEvent* event)
{
    QWidget::resizeEvent(event);
    if (gpuVideo_) {
        updateGpuVideoGeometry();
    }
    layoutVolumeBar();
    scaledFrame_ = QImage();
#ifdef Q_OS_ANDROID
    // 横竖屏切换后 PopupWindow 的触摸区域不会跟随系统重新映射，重建一次。
    if (nativeReady_) {
        const bool collapsed = nativeCollapsed_;
        destroyNativeVolumeOverlay();
        nativeCollapsed_ = collapsed;
        createNativeVolumeOverlay();
        applyNativeOverlayCollapsed();
    }
#endif
}

void AndroidPlayerWindow::mousePressEvent(QMouseEvent* event)
{
#ifdef Q_OS_ANDROID
    if (nativeReady_) {
        if (nativeCollapsed_) {
            nativeCollapsed_ = false;
            applyNativeOverlayCollapsed();
        } else {
            restartVolumeHideTimer();
        }
        QWidget::mousePressEvent(event);
        return;
    }
#endif
    if (volumeCollapsed_) {
        volumeCollapsed_ = false;
        applyVolumeBarCollapsed();
    } else {
        restartVolumeHideTimer();
    }
    QWidget::mousePressEvent(event);
}

bool AndroidPlayerWindow::eventFilter(QObject* watched, QEvent* event)
{
    if (volumeSlider_ != nullptr && watched == volumeSlider_) {
        const QEvent::Type type = event->type();
        if (type == QEvent::MouseButtonPress || type == QEvent::MouseMove) {
            auto* mouse = static_cast<QMouseEvent*>(event);
            // 只处理左键拖动；普通移动不改变音量。
            if (type == QEvent::MouseButtonPress ||
                (mouse->buttons() & Qt::LeftButton)) {
                const int width = volumeSlider_->width();
                if (width > 0) {
                    const int value = qBound(0, (mouse->pos().x() * 100) / width, 100);
                    volumeSlider_->setValue(value);
                }
                return true;
            }
        }
    }
    return QWidget::eventFilter(watched, event);
}

void AndroidPlayerWindow::layoutVolumeBar()
{
    if (volumeBar_ == nullptr) {
        return;
    }
    if (volumeCollapsed_) {
        const int buttonWidth = qBound(64, width() / 10, 96);
        const int buttonHeight = qBound(30, height() / 18, 40);
        volumeBar_->setGeometry(20, height() - buttonHeight - 20,
                                buttonWidth, buttonHeight);
        volumeBar_->raise();
        return;
    }
    const int barHeight = qBound(36, height() / 12, 52);
    const int barWidth = qBound(320, width() / 3, 560);
    volumeBar_->setGeometry(20, height() - barHeight - 20, barWidth, barHeight);
    volumeBar_->raise();
}

void AndroidPlayerWindow::applyVolumeBarCollapsed()
{
    if (volumeBar_ == nullptr) {
        restartVolumeHideTimer();
        return;
    }
    volumeBar_->setVisible(!volumeCollapsed_);
    layoutVolumeBar();
    volumeBar_->updateGeometry();
    volumeBar_->update();
    update();
    repaint();
    restartVolumeHideTimer();
}

void AndroidPlayerWindow::restartVolumeHideTimer()
{
    if (volumeHideTimer_ == nullptr) {
        return;
    }
    bool collapsed = volumeCollapsed_;
#ifdef Q_OS_ANDROID
    if (nativeReady_) {
        collapsed = nativeCollapsed_;
    }
#endif
    if (collapsed) {
        volumeHideTimer_->stop();
        return;
    }
    volumeHideTimer_->start();
}

void AndroidPlayerWindow::createNativeVolumeOverlay()
{
#ifdef Q_OS_ANDROID
    if (nativeReady_) {
        return;
    }
    QtAndroid::runOnAndroidThreadSync([this] {
        const QAndroidJniObject activity = QtAndroid::androidActivity();
        if (!activity.isValid()) {
            return;
        }
        const QAndroidJniObject window = activity.callObjectMethod(
            "getWindow", "()Landroid/view/Window;");
        const QAndroidJniObject decor = window.callObjectMethod(
            "getDecorView", "()Landroid/view/View;");
        if (!decor.isValid()) {
            return;
        }
        const QAndroidJniObject resources = activity.callObjectMethod(
            "getResources", "()Landroid/content/res/Resources;");
        const QAndroidJniObject metrics = resources.callObjectMethod(
            "getDisplayMetrics", "()Landroid/util/DisplayMetrics;");
        const jfloat density = metrics.getField<jfloat>("density");
        const auto dp = [density](int value) {
            return static_cast<jint>(value * density + 0.5f);
        };

        QAndroidJniObject root("android/widget/LinearLayout",
                               "(Landroid/content/Context;)V", activity.object());
        root.callMethod<void>("setOrientation", "(I)V", 0);
        root.callMethod<void>("setGravity", "(I)V", 16);
        root.callMethod<void>("setPadding", "(IIII)V",
                              dp(10), dp(4), dp(10), dp(4));
        root.callMethod<void>("setBackgroundColor", "(I)V",
                              static_cast<jint>(0x99000000));

        const auto addChild = [&root, &activity, &dp](
                                  const char* className,
                                  QAndroidJniObject& slot,
                                  int widthDp, int heightDp, bool stretch) {
            slot = QAndroidJniObject(className,
                                     "(Landroid/content/Context;)V",
                                     activity.object());
            QAndroidJniObject params(
                "android/widget/LinearLayout$LayoutParams", "(II)V",
                widthDp < 0 ? -2 : dp(widthDp),
                heightDp < 0 ? -2 : dp(heightDp));
            if (stretch) {
                params.setField<jint>("width", dp(180));
                params.setField<jfloat>("weight", 1.0f);
            }
            params.callMethod<void>("setMargins", "(IIII)V", 0, 0, dp(8), 0);
            root.callMethod<void>(
                "addView",
                "(Landroid/view/View;Landroid/view/ViewGroup$LayoutParams;)V",
                slot.object(), params.object());
        };

        const int initial = runtime_.muted() ? 0 : runtime_.volume();

        addChild("android/widget/SeekBar", nativeSeek_, 180, 36, true);
        nativeSeek_.callMethod<void>("setMax", "(I)V", 100);
        nativeSeek_.callMethod<void>("setProgress", "(I)V", initial);

        addChild("android/widget/TextView", nativeValueLabel_, 36, -1, false);
        nativeValueLabel_.callMethod<void>("setTextColor", "(I)V",
                                           static_cast<jint>(0xFFDDDDDD));
        nativeValueLabel_.callMethod<void>("setTextSize", "(IF)V", 2, 14.0f);
        setNativeText(nativeValueLabel_, QString::number(initial));

        addChild("android/widget/Button", nativeMuteButton_, -1, -1, false);
        nativeMuteButton_.callMethod<void>("setTextSize", "(IF)V", 2, 13.0f);
        setNativeText(nativeMuteButton_, runtime_.muted()
                                             ? QStringLiteral("已静音")
                                             : QStringLiteral("静音"));

        // 平板主播手动控制：播放/暂停、跳过当前项（服务端换下一项）。
        addChild("android/widget/Button", nativePlayButton_, -1, -1, false);
        nativePlayButton_.callMethod<void>("setTextSize", "(IF)V", 2, 13.0f);
        setNativeText(nativePlayButton_, runtime_.controller().playing()
                                             ? QStringLiteral("暂停")
                                             : QStringLiteral("播放"));
        nativePlayLabelState_ = runtime_.controller().playing() ? 1 : 0;

        addChild("android/widget/Button", nativeNextButton_, -1, -1, false);
        nativeNextButton_.callMethod<void>("setTextSize", "(IF)V", 2, 13.0f);
        setNativeText(nativeNextButton_, QStringLiteral("下一集"));

        nativePopup_ = QAndroidJniObject(
            "android/widget/PopupWindow", "(Landroid/view/View;IIZ)V",
            root.object(), -2, -2, JNI_FALSE);
        nativePopup_.callMethod<void>("setFocusable", "(Z)V", JNI_FALSE);
        nativePopup_.callMethod<void>("setOutsideTouchable", "(Z)V", JNI_FALSE);

        nativeLastProgress_ = initial;
        // 初始不显示，触摸界面后再弹出。
        nativeReady_ = true;
    });

    if (!nativeReady_) {
        return;
    }
    nativePollTimer_ = new QTimer(this);
    nativePollTimer_->setInterval(30);
    QObject::connect(nativePollTimer_, &QTimer::timeout,
                     this, &AndroidPlayerWindow::pollNativeOverlay);
    nativePollTimer_->start();
#endif
}

void AndroidPlayerWindow::pollNativeOverlay()
{
#ifdef Q_OS_ANDROID
    if (!nativeReady_ || nativeCollapsed_) {
        return;
    }
    // 读取必须切到 Android UI 线程；后续状态处理留在 Qt 线程，避免跨线程操作 QTimer。
    jint progress = 0;
    jboolean muteDown = JNI_FALSE;
    jboolean playDown = JNI_FALSE;
    jboolean nextDown = JNI_FALSE;
    QtAndroid::runOnAndroidThreadSync(
        [this, &progress, &muteDown, &playDown, &nextDown] {
            progress = nativeSeek_.callMethod<jint>("getProgress", "()I");
            muteDown = nativeMuteButton_.callMethod<jboolean>("isPressed", "()Z");
            playDown = nativePlayButton_.callMethod<jboolean>("isPressed", "()Z");
            nextDown = nativeNextButton_.callMethod<jboolean>("isPressed", "()Z");
        });

    // 程序侧同步（服务端下发）都会立即更新 nativeLastProgress_，因此进度差即用户拖动。
    if (progress != nativeLastProgress_) {
        nativeLastProgress_ = progress;
        const QAndroidJniObject value = nativeValueLabel_;
        const int shown = static_cast<int>(progress);
        QtAndroid::runOnAndroidThread([value, shown] {
            setNativeText(value, QString::number(shown));
        });
        if (progress > 0 && runtime_.muted()) {
            (void)runtime_.setMuted(false);
        }
        (void)runtime_.setVolume(static_cast<int>(progress));
        restartVolumeHideTimer();
    }

    if (muteDown && !nativeMuteDown_) {
        (void)runtime_.setMuted(!runtime_.muted());
        restartVolumeHideTimer();
    }
    nativeMuteDown_ = muteDown;

    if (playDown && !nativePlayDown_) {
        if (runtime_.controller().playing()) {
            (void)runtime_.controller().pause();
        } else {
            (void)runtime_.controller().play();
        }
        restartVolumeHideTimer();
    }
    nativePlayDown_ = playDown;

    if (nextDown && !nativeNextDown_) {
        runtime_.hostSkipCurrent();
        restartVolumeHideTimer();
    }
    nativeNextDown_ = nextDown;

    // 播放状态变化时同步按钮文案。
    const int playState = runtime_.controller().playing() ? 1 : 0;
    if (playState != nativePlayLabelState_) {
        nativePlayLabelState_ = playState;
        const QAndroidJniObject button = nativePlayButton_;
        const QString text = playState ? QStringLiteral("暂停") : QStringLiteral("播放");
        QtAndroid::runOnAndroidThread([button, text] {
            setNativeText(button, text);
        });
    }
#endif
}

void AndroidPlayerWindow::applyNativeOverlayCollapsed()
{
#ifdef Q_OS_ANDROID
    if (!nativeReady_) {
        return;
    }
    const bool collapsed = nativeCollapsed_;
    const QAndroidJniObject seek = nativeSeek_;
    const QAndroidJniObject value = nativeValueLabel_;
    const QAndroidJniObject mute = nativeMuteButton_;
    const QAndroidJniObject play = nativePlayButton_;
    const QAndroidJniObject next = nativeNextButton_;
    const QAndroidJniObject popup = nativePopup_;
    QtAndroid::runOnAndroidThread([seek, value, mute, play, next, popup, collapsed] {
        const jint visibility = collapsed ? 8 : 0;
        seek.callMethod<void>("setVisibility", "(I)V", visibility);
        value.callMethod<void>("setVisibility", "(I)V", visibility);
        mute.callMethod<void>("setVisibility", "(I)V", visibility);
        play.callMethod<void>("setVisibility", "(I)V", visibility);
        next.callMethod<void>("setVisibility", "(I)V", visibility);
        if (collapsed) {
            popup.callMethod<void>("dismiss", "()V");
        } else {
            const jboolean showing =
                popup.callMethod<jboolean>("isShowing", "()Z");
            if (!showing) {
                showNativePopup(popup);
            } else {
                popup.callMethod<void>("update", "()V");
            }
        }
    });
    restartVolumeHideTimer();
#endif
}

void AndroidPlayerWindow::destroyNativeVolumeOverlay()
{
#ifdef Q_OS_ANDROID
    if (nativePollTimer_ != nullptr) {
        nativePollTimer_->stop();
        nativePollTimer_ = nullptr;
    }
    if (nativePopup_.isValid()) {
        const QAndroidJniObject popup = nativePopup_;
        QtAndroid::runOnAndroidThreadSync([popup] {
            popup.callMethod<void>("dismiss", "()V");
        });
    }
    nativePopup_ = QAndroidJniObject();
    nativeSeek_ = QAndroidJniObject();
    nativeValueLabel_ = QAndroidJniObject();
    nativeMuteButton_ = QAndroidJniObject();
    nativePlayButton_ = QAndroidJniObject();
    nativeNextButton_ = QAndroidJniObject();
    nativePlayLabelState_ = -1;
    nativeReady_ = false;
#endif
}

void AndroidPlayerWindow::paintEvent(QPaintEvent* event)
{
    (void)event;
    QPainter painter(this);
    if (!nativeSurface_) {
        painter.fillRect(rect(), Qt::black);
    } else {
        // 半透明窗口：显式清空旧内容，否则隐藏/缩小音量浮层后原位置会残留残影。
        painter.setCompositionMode(QPainter::CompositionMode_Source);
        painter.fillRect(rect(), Qt::transparent);
        painter.setCompositionMode(QPainter::CompositionMode_SourceOver);
    }

    if (gpuVideo_) {
        // QVideoWidget 作为子控件绘制视频，这里只保留状态条。
    } else if (!frame_.isNull()) {
        const QSize target = frame_.size().scaled(size(), Qt::KeepAspectRatio);
        if (scaledFrame_.isNull() || scaledFrame_.size() != target) {
            const qreal ratio = frame_.width() > 0
                ? static_cast<qreal>(target.width()) / frame_.width()
                : 1.0;
            scaledFrame_ = frame_.scaled(
                target, Qt::KeepAspectRatio,
                ratio < 0.5 ? Qt::FastTransformation : Qt::SmoothTransformation);
        }
        const QRect destination(QPoint((width() - scaledFrame_.width()) / 2,
                                       (height() - scaledFrame_.height()) / 2),
                                scaledFrame_.size());
        painter.drawImage(destination, scaledFrame_);
    } else if (!isMaterialHint(materialStatus_)) {
        painter.setPen(QColor(170, 170, 170));
        painter.drawText(rect(), Qt::AlignCenter, QStringLiteral("等待视频画面..."));
    }

    const int barHeight = qMin(48, height() / 6);
    painter.fillRect(QRect(0, 0, width(), barHeight), QColor(0, 0, 0, 170));
    painter.setPen(Qt::white);
    painter.drawText(QRect(12, 0, width() - 24, barHeight),
                     Qt::AlignLeft | Qt::AlignVCenter, statusText_);

    // 未起播时把素材提示（例如“本地没有素材文件”）显著地显示在画面中央。
    const sdk::PlayerPortState playerState = runtime_.playerStatus().state;
    if (isMaterialHint(materialStatus_) &&
        playerState != sdk::PlayerPortState::Playing &&
        playerState != sdk::PlayerPortState::Paused) {
        const QRect box = rect().adjusted(40, barHeight + 20, -40, -40);
        if (box.width() > 0 && box.height() > 0) {
            painter.fillRect(box, QColor(0, 0, 0, 150));
            painter.setPen(QColor(230, 230, 230));
            QFont font = painter.font();
            if (font.pointSizeF() > 0.0) {
                font.setPointSizeF(font.pointSizeF() * 1.15);
            } else if (font.pixelSize() > 0) {
                font.setPixelSize(qMax(12, qRound(font.pixelSize() * 1.15)));
            }
            painter.setFont(font);
            painter.drawText(box.adjusted(16, 16, -16, -16),
                             Qt::AlignCenter | Qt::TextWordWrap, materialStatus_);
        }
    }
}

void AndroidPlayerWindow::closeEvent(QCloseEvent* event)
{
    runtime_.stop();
    destroyNativeVolumeOverlay();
    QWidget::closeEvent(event);
}

void AndroidPlayerWindow::updateGpuVideoGeometry()
{
    const int barHeight = qMin(48, height() / 6);
    // 把视频区缩到 16:9，减少合成像素；A1 的 SurfaceView 也用同一块区域。
    const QSize area(width(), height() - barHeight);
    const QSize target = area.width() * 9 <= area.height() * 16
        ? QSize(area.width(), area.width() * 9 / 16)
        : QSize(area.height() * 16 / 9, area.height());
    const QRect videoRect((width() - target.width()) / 2,
                          barHeight + (area.height() - target.height()) / 2,
                          target.width(), target.height());

    // A1 原生 SurfaceView 没有 Qt 控件，仍需同步几何。
    runtime_.setVideoGeometry(videoRect);

    QWidget* video = runtime_.videoWidget();
    if (video == nullptr) {
        return;
    }
    // 软解画面不拦截触摸，点视频区域也能唤出音量滑块。
    video->setAttribute(Qt::WA_TransparentForMouseEvents, true);
    video->setGeometry(videoRect);
}

void AndroidPlayerWindow::updateStatus()
{
    if (!syncStateJsonEnabled()) {
        // 回滚路径：保持迁移前完全一致的旧状态文本。
        const sdk::PlayerPortStatus status = runtime_.playerStatus();
        const auto sid = runtime_.sessionId();
        const QString sidHex = QString::fromLatin1(
            QByteArray(reinterpret_cast<const char*>(sid.data()),
                       static_cast<int>(sid.size())).toHex());
        statusText_ =
            QStringLiteral("%1 | room=%2 | session=%3 | player=%4 | pos=%5ms%6%7")
                .arg(QString::fromStdString(
                    sdk::clientStateName(runtime_.client().state())))
                .arg(runtime_.client().config().roomId)
                .arg(sidHex)
                .arg(static_cast<int>(status.state))
                .arg(status.positionUs / 1000)
                .arg(lastError_.isEmpty()
                         ? QString()
                         : QStringLiteral(" | %1").arg(lastError_))
                .arg(droppedFrames_ > 0
                         ? QStringLiteral(" | drop=%1").arg(droppedFrames_)
                         : QString());
    } else {
        // 状态文本统一从聚合根向下取值：rooms[0].timeline / players[0]。
        const model::SyncState state = runtime_.snapshot();
        const model::RoomState* room =
            state.rooms.empty() ? nullptr : &state.rooms.front();
        const model::PlayerState* player =
            (room != nullptr && !room->players.empty()) ? &room->players.front() : nullptr;

        QString session;
        if (player != nullptr) {
            session = QString::fromStdString(player->sessionId);
            session.remove(QLatin1Char('-'));
        }
        const QString clientState = player != nullptr
            ? QString::fromLatin1(model::toString(player->clientState))
            : QStringLiteral("idle");
        const std::uint64_t roomId = room != nullptr
            ? room->room.roomId
            : runtime_.client().config().roomId;
        const std::uint64_t positionUs = room != nullptr ? room->timeline.positionUs : 0;
        const QString phase = room != nullptr
            ? QString::fromLatin1(model::toString(room->timeline.phase))
            : QStringLiteral("idle");
        const std::uint64_t dropped = room != nullptr
            ? room->timeline.droppedFrames
            : droppedFrames_;
        // 以聚合根里的错误为准并同步本地缓存：错误被清除后不能再残留旧提示
        // （例如开盘前的“加入房间被拒绝”会一直挂在状态栏）。
        QString error;
        if (player != nullptr) {
            error = QString::fromStdString(player->lastError);
            lastError_ = error;
        } else {
            error = lastError_;
        }

        statusText_ = QStringLiteral("%1 | room=%2 | session=%3 | phase=%4 | pos=%5ms%6%7")
                          .arg(clientState)
                          .arg(roomId)
                          .arg(session)
                          .arg(phase)
                          .arg(positionUs / 1000)
                          .arg(error.isEmpty()
                                   ? QString()
                                   : QStringLiteral(" | %1").arg(error))
                          .arg(dropped > 0
                                   ? QStringLiteral(" | drop=%1").arg(dropped)
                                   : QString());
    }
    if (isMaterialHint(materialStatus_)) {
        statusText_ += QStringLiteral(" | 素材: %1").arg(materialStatus_);
    }
    update();
}

} // namespace syncplayer::player
