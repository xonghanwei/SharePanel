#pragma once

#include <QImage>
#include <QPoint>
#include <QString>
#include <QWidget>

#include <cstdint>
#include <memory>

#include "syncplayer/player/PlayerUiCore.h"

class ConfigEditorWindow;
class FloatingToolbar;
class GLVideoSurface;
class PlaybackControlBar;
class QEvent;
class QHBoxLayout;
class QLabel;
class QListWidget;
class QTableWidget;
class QMouseEvent;
class QPushButton;
class QResizeEvent;
class QScreen;
class QTimer;
class QToolButton;
struct VideoFrame;

namespace syncplayer::log {
class LogWindow;
}

namespace syncplayer::player::render {
class IVideoRenderer;
}

namespace syncplayer::player {

class PlayerRuntime;
class VideoOutputWindow;
class RoomTabsBar;
class RoomDiscoveryWatcher;

// 无标题窗口的自绘标题栏：图标 + 标题 + 运行态 + 系统菜单/置顶/最小化/最大化/关闭。
// 拖动走系统拖拽阈值后才 startSystemMove，保证双击最大化仍然生效（与 SuperPlayer 一致）。
class WindowTitleBar final : public QWidget {
    Q_OBJECT

public:
    explicit WindowTitleBar(QWidget* parent = nullptr);

    void setTitle(const QString& title);
    void setIconText(const QString& text);
    void setMetaText(const QString& text);
    // 标题栏正中区域（房间标签等），由外层注入；重复调用会替换旧控件。
    void setCenterWidget(QWidget* widget);
    void setMaximized(bool maximized);
    void setStayOnTopChecked(bool on);

signals:
    void menuRequested(const QPoint& globalPos);
    void minimizeRequested();
    void maximizeRequested();
    void stayOnTopToggled(bool on);
    void closeRequested();

protected:
    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mouseDoubleClickEvent(QMouseEvent* event) override;

private:
    QLabel* icon_ = nullptr;
    QLabel* title_ = nullptr;
    QLabel* meta_ = nullptr;
    QWidget* centerHost_ = nullptr;
    QHBoxLayout* centerLayout_ = nullptr;
    QPushButton* stayOnTopButton_ = nullptr;
    QPushButton* maxButton_ = nullptr;
    QPoint pressGlobalPos_;
    bool moveStarted_ = false;
};

// 视频窗口：无标题（frameless）自绘窗口。
// 右上角与底部直接复用 SuperPlayer 的 FloatingToolbar / PlaybackControlBar 组件（原样拷贝）。
class PlayerWindow final : public QWidget {
    Q_OBJECT

public:
    explicit PlayerWindow(PlayerRuntime& runtime, QWidget* parent = nullptr);
    ~PlayerWindow() override;

    // 供命令行/测试环境在启动时开启自动播放（等价于勾选系统菜单）。
    void setAutoPlay(bool on);
    // 启动时是否自动选中播放列表首项（默认关闭）。
    void setAutoSelectPlaylist(bool on);
    // 外部模式（SharePanel AV 桥接）覆盖标题栏元信息；空串恢复默认。
    void setExternalTitleMeta(const QString& text);

    // 启动后按配置进入全屏（分播端生效），需在 show() 之后调用。
    void applyStartupWindowMode();

    QSize sizeHint() const override;

protected:
    void paintEvent(QPaintEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    void mouseDoubleClickEvent(QMouseEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void leaveEvent(QEvent* event) override;
    void enterEvent(QEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    void changeEvent(QEvent* event) override;
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    void onVideoFrame(const VideoFrame& frame);
    // 轮播切换保留末帧：通知渲染器固化/释放末帧快照，并在保留期重绘。
    void onHoldLastFrame(bool hold);
    // S3：帧呈现统一经渲染器（第57章）。
    void ensureRenderer();
    void configureRenderer();
    void presentVideoFrame(const VideoFrame& frame);
    const QImage* renderedImage() const;
    void onClientStateChanged(int state);
    void onPlaybackStateChanged(int state, qint64 positionUs, bool firstFrameReady,
                                bool audioAvailable, bool clockQualityOk);
    void onRuntimeError(const QString& message);
    void onClockSynced(qint64 offsetUs, quint64 rttUs);
    void onMaterialUploadState(const QString& text);
    void onMaterialDownloadState(const QString& text);
    void onMaterialLibraryChanged();
    void onMaterialLibraryStatus(const QString& text);

    void buildUi();
    void buildTitleBar();
    void buildMaterialPanel();

    void layoutChildren();
    // 视频区应出画的分辨率（设备像素）：GPU 可用且显示屏为 4K 时保留 4K，
    // 否则上限压到 1080P，避免无谓的高分辨率解码/回读/放大。
    QSize playbackTargetBox() const;
    // 当前窗口所在显示屏的原生分辨率（设备像素）。
    QSize currentScreenPixels() const;
    void toggleFullScreen();
    void toggleMaximized();
    void setStayOnTop(bool on);
    void setMaterialPanelVisible(bool visible);
    // 齿轮：打开配置文件编辑窗口（与播放列表面板同形态的浮窗）。
    void openConfigEditor();
    void applyTheme(const QString& themeId);
    void toggleLogWindow();
    // F12：切换主播/服务端/分播时间调试面板。
    void toggleSyncOverlay();
    void showSystemMenu(const QPoint& globalPos);
    void toggleSecondaryOutput(bool on);
    QScreen* targetScreen() const;
    void showToast(const QString& text);
    void showTransfer(const QString& text);
    void layoutTransferLabel();
    void revealToolbars();
    void updateControlButtons();
    // 按能力表放开/收回定位、±5s 跳转与变速（仅 Sync-Lock 主播端开关打开时可用）。
    void applySeekRateControls();
    void updateNetworkIndicator();
    void updateTitleMeta();
    // 房间标签：当前房间高亮 + 分播数量，空闲房间可点击切换。
    void updateRoomTabs();

    Qt::Edges edgesAt(const QPoint& pos) const;
    QRect contentRect() const;
    int titleBarHeight() const;
    QRect videoRect() const;

    void chooseMaterial();
    void chooseLocalFiles();
    void toggleLocalPlaylist();
    void setLocalPlaylistVisible(bool visible);
    void refreshLocalPlaylist();
    void playLocalIndex(int index);
    void chooseMaterialFolder();
    void chooseUsbMaterials();
    void selectListedMaterial();
    void sendHostCommand(int command);
    void refreshMaterialList();
    // 画面左上角素材名提示：素材加载完成/切换素材时显示，几秒后自动隐藏。
    void updateMaterialNameLabel();
    void showMaterialNameHint();
    // 素材下载进度：复用画面左上角的素材名提示位，不再用浮动横幅遮挡标题栏。
    void showMaterialDownloadState(const QString& name, int percent);
    QString currentMaterialDisplayName() const;
    void refreshLightingList();
    void updateMaterialButtons();
    QString selectedMaterialHash() const;
    void playAdjacentMaterial(int direction);
    void saveSnapshot();

    PlayerRuntime& runtime_;
    // 播放者核心（界面侧）：角色权限、播放/同步决策与房间/播放器操作的唯一出口。
    PlayerUiCore uiCore_;
    QImage frame_;
    // 是否已有可呈现的画面（GPU 直绘时 frame_ 为空，不能用 frame_.isNull() 判断）。
    bool hasVideoFrame_ = false;
    // 轮播切换保留末帧：true 时渲染器用自持快照上屏，空帧与 flush 都不清黑。
    bool holdingLastFrame_ = false;
    QTimer* holdFrameTimer_ = nullptr;
    // 诊断：hold 期间兜底重绘计数/起始时刻，hold 结束时打印一次平均间隔（不刷屏）。
    int holdRepaintCount_ = 0;
    qint64 holdRepaintStartMs_ = 0;
    // GPU 直绘：GL 呈现面与开关状态；环境变量 SYNC_DISABLE_GPU_RENDER=1 可强制关闭。
    // [LEGACY-S3] 旧 GL 直连路径已停用，成员保留以便对照与回退。
    GLVideoSurface* glSurface_ = nullptr;
    bool gpuRenderEnabled_ = false;
    bool gpuDisabledByEnv_ = false;
    // S3：渲染器（第57章）。离屏实现产出 QImage 由窗口绘制；D3D11 直接画到窗口。
    std::unique_ptr<render::IVideoRenderer> renderer_;
    bool rendererPresentsToWindow_ = false;
    bool rendererConfigured_ = false;
    // 原生呈现面是否已出过帧：首帧之前不能 show 原生子窗口，
    // 否则无合成器的 X11 会露出未绘制的窗口区域（表现为窗口透明）。
    bool rendererHasFrame_ = false;
    // 一旦 GPU 后端配置/呈现失败，后续固定使用离屏实现（第57章 §5 单向回退）。
    bool rendererForceOffscreen_ = false;
    std::uint64_t renderFrameId_ = 0;
    QSize lastVideoTargetBox_;
    // 诊断：最近一帧到达时间与上次打印绘制延迟的时间（判断窗口绘制是否落后于解码呈现）
    qint64 frameArrivedMs_ = 0;
    qint64 paintLagLoggedMs_ = 0;
    // 诊断：绘制耗时累加，每 2 秒打印一次平均/最大（验证 4K 缩放是否已下沉到解码线程）
    qint64 paintTotalUs_ = 0;
    qint64 paintMaxUs_ = 0;
    qint64 paintFrames_ = 0;
    qint64 paintDiagLastMs_ = 0;

    WindowTitleBar* titleBar_ = nullptr;
    RoomTabsBar* roomTabs_ = nullptr;
    RoomDiscoveryWatcher* roomWatcher_ = nullptr;
    ConfigEditorWindow* configEditor_ = nullptr;
    // 视频区域宿主：浮动工具条挂在这里，布局逻辑与 SuperPlayer PlayerTile 一致
    QWidget* videoHost_ = nullptr;
    // EGL/damabuf 直绘面：仅窗口型渲染器启用时创建原生子窗口，离屏渲染时隐藏，
    // 让视频区露出窗口 paintEvent 绘制的图像（第56章 §7.1）。
    QWidget* eglSurface_ = nullptr;
    // 画在最上层的 1px 圆角边框（视频控件会盖住窗口自身的描边）。
    QWidget* frameOverlay_ = nullptr;
    FloatingToolbar* floatingToolbar_ = nullptr;
    PlaybackControlBar* controlBar_ = nullptr;
    QTimer* toastTimer_ = nullptr;
    QLabel* toastLabel_ = nullptr;
    // 画面左上角素材名提示（半透明底），切换素材时显示，定时自动隐藏。
    QLabel* materialNameLabel_ = nullptr;
    QTimer* materialHintTimer_ = nullptr;
    // 最近一次已提示过的素材哈希：用于判断是否真的切换了素材。
    QString lastNotifiedMaterialHash_;
    // 鼠标是否停留在画面区：悬停时保持素材名提示，移开后延时隐藏。
    bool videoHovered_ = false;
    // 素材名提示当前是否用于展示下载进度（下载期间保持显示，结束后恢复素材名）。
    bool downloadHintActive_ = false;
    // 素材上传/下载的浮动状态：显示文件名与百分比。
    QTimer* transferTimer_ = nullptr;
    QLabel* transferLabel_ = nullptr;
    // F12 调试面板：主播播放时间 / 服务端时钟 / 本端播放时间。
    QLabel* syncLabel_ = nullptr;
    QTimer* syncTimer_ = nullptr;

    // 素材库独立子窗口（无边框工具窗），内含“素材 / 灯光文件”两个只读明细表。
    QWidget* localPlaylistPanel_ = nullptr;
    QListWidget* localPlaylistList_ = nullptr;
    QStringList localPlaylist_;
    int localPlaylistIndex_ = -1;
    bool localMode_ = false;

    QWidget* materialPanel_ = nullptr;
    QWidget* materialHeader_ = nullptr;
    QTableWidget* materialList_ = nullptr;
    QTableWidget* lightingList_ = nullptr;
    QPoint materialDragOffset_;
    bool materialDragging_ = false;
    // 用户手动点选的素材（与“当前播放素材”区分：重建列表时不要覆盖用户选择）。
    QString userPickedMaterialHash_;
    QLabel* materialStatusLabel_ = nullptr;
    QLabel* currentMaterialLabel_ = nullptr;
    QLabel* uploadStatusLabel_ = nullptr;
    QPushButton* materialButton_ = nullptr;
    QPushButton* cancelUploadButton_ = nullptr;
    QPushButton* selectMaterialButton_ = nullptr;
    QPushButton* refreshMaterialsButton_ = nullptr;

    log::LogWindow* logWindow_ = nullptr;
    VideoOutputWindow* secondaryOutput_ = nullptr;
    int secondaryScreenIndex_ = -1;  // -1 = 自动（第一个非主屏）
    bool secondaryEnabled_ = false;

    QString externalTitleMeta_;
    QString materialText_;
    QString materialSyncText_;
    int playbackState_ = 0;
    int clientState_ = 0;
    bool materialPanelVisible_ = false;
    bool topMost_ = false;
    // 当前平台是否有合成器（决定子控件透明度淡入淡出是否可用）
    bool composited_ = true;
    // 无合成器平台（eglfs/linuxfb）：窗口不透明、不做圆角/半透明。
    bool opaqueWindow_ = false;
    bool toolbarAutoHide_ = true;
    bool startupFullscreen_ = false;
};

} // namespace syncplayer::player
