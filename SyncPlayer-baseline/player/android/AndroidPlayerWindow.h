#pragma once

// [SYNCPLAYER v2-gpu] 修改文件：新增 gpuVideo_ 成员。
// 原始版本见 SyncPlayer-baseline/player/android/AndroidPlayerWindow.h。

#include <QImage>
#include <QResizeEvent>
#include <QTimer>
#include <QWidget>

#ifdef Q_OS_ANDROID
#include <QAndroidJniObject>
#endif

class QLabel;
class QMouseEvent;
class QPushButton;
class QSlider;
class QTimer;
class QEvent;

namespace syncplayer::player {

class QtMultimediaPlayerRuntime;

// Android 外壳：全屏绘制解码帧 + 顶部状态条。
class AndroidPlayerWindow final : public QWidget {
    Q_OBJECT

public:
    explicit AndroidPlayerWindow(QtMultimediaPlayerRuntime& runtime,
                                 QWidget* parent = nullptr);

protected:
    void paintEvent(QPaintEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    void closeEvent(QCloseEvent* event) override;
    // 触摸界面时显示音量滑块，3 秒无操作自动隐藏。
    void mousePressEvent(QMouseEvent* event) override;
    // 音量滑杆：点按/拖动按 x 比例直接定位，替代默认的 pageStep 步进。
    bool eventFilter(QObject* watched, QEvent* event) override;

private slots:
    void onVideoFrame(const QImage& image);
    void presentPendingFrame();

private:
    void updateGpuVideoGeometry();
    void updateStatus();
    // 本地音量滑杆：贴底左侧浮层，拖动即改本机音量并上报服务端。
    void layoutVolumeBar();
    // 隐藏时整条滑杆不可见，触摸界面才重新显示。
    void applyVolumeBarCollapsed();
    // 显示状态下 3 秒无操作自动隐藏；任意交互重新计时。
    void restartVolumeHideTimer();
    // 原生直出时视频 SurfaceView 用 ZOrderOnTop 盖住 Qt 控件，音量条改由
    // Android PopupWindow 承载，保证横屏全屏播放时仍浮在视频上方。
    void createNativeVolumeOverlay();
    void destroyNativeVolumeOverlay();
    void applyNativeOverlayCollapsed();
    void pollNativeOverlay();

    QtMultimediaPlayerRuntime& runtime_;
    QImage frame_;
    QImage scaledFrame_;
    QImage pendingFrame_;
    QTimer presentTimer_;
    QString statusText_;
    // 素材库/启动检查提示：本地没有文件等状态需要在界面上直接可见。
    QString materialStatus_;
    QString lastError_;
    QWidget* volumeBar_ = nullptr;
    QLabel* volumeTitle_ = nullptr;
    QSlider* volumeSlider_ = nullptr;
    QLabel* volumeValueLabel_ = nullptr;
    QPushButton* muteButton_ = nullptr;
    QTimer* volumeHideTimer_ = nullptr;
    bool volumeCollapsed_ = true;
    bool syncingVolume_ = false;
#ifdef Q_OS_ANDROID
    QAndroidJniObject nativePopup_;
    QAndroidJniObject nativeSeek_;
    QAndroidJniObject nativeValueLabel_;
    QAndroidJniObject nativeMuteButton_;
    QAndroidJniObject nativePlayButton_;
    QAndroidJniObject nativeNextButton_;
    QTimer* nativePollTimer_ = nullptr;
    int nativeLastProgress_ = -1;
    bool nativeMuteDown_ = false;
    bool nativePlayDown_ = false;
    bool nativeNextDown_ = false;
    int nativePlayLabelState_ = -1;
    bool nativeCollapsed_ = true;
    bool nativeReady_ = false;
#endif
    bool gpuVideo_ = false;
    bool nativeSurface_ = false;
    qint64 droppedFrames_ = 0;
};

} // namespace syncplayer::player
