#pragma once

#include <QHash>
#include <QWidget>

#include "loopmode.h"

class QGridLayout;
class QLabel;
class QMenu;
class QSlider;
class QToolButton;
class QTimer;
class QGraphicsOpacityEffect;
class QPropertyAnimation;
class MediaContainer;

namespace sp {
namespace playerdb {
struct ToolPermissions;
}
}

// 播放器底部半透明悬浮控制条：播放 / 暂停 / 停止 / 进度 / 倍速 / 音量 / 循环模式，空闲 3 秒自动隐藏
class PlaybackControlBar : public QWidget
{
    Q_OBJECT
public:
    explicit PlaybackControlBar(QWidget* host, bool opaque = false);

    // 状态快照：控制条只读该快照，不再直接读取 MediaPlayer。
    struct ViewState {
        int state = 0;          // 0=Stopped 1=Playing 2=Paused 3=Error
        double position = 0.0;  // 秒
        double duration = 0.0;  // 秒
        int volume = 100;
        bool muted = false;
    };
    void applyViewState(const ViewState& state);

    // [LEGACY-S4] 直连播放容器的入口，保留签名供旧调用方编译，内部不再绑定。
    void attachPlayer(MediaContainer* player);
    // [LEGACY-S4] MediaPlayer* player() const { return m_player; }

    // 循环模式由播放模块统一维护，此处只负责显示与点击切换
    void setLoopMode(sp::LoopMode mode);
    sp::LoopMode loopMode() const { return m_loopMode; }

    // 用户正在拖动进度条：拖动期间不下发也不接受远端进度对齐
    bool isScrubbing() const { return m_scrubbing; }

    void setAutoHideEnabled(bool on);
    bool autoHideEnabled() const { return m_autoHide; }
    // 服务器权限（下方工具栏开关）：关闭后禁止任何自动显示
    void setPermissionVisible(bool visible);
    bool permissionVisible() const { return m_permissionVisible; }
    // 无合成器平台关闭透明度淡入淡出，改为直接显示/隐藏
    void setFadeEnabled(bool enabled);

    void notifyActivity();
    void resetView();

    // 供播放器在载入 / 关闭素材后同步控件显示
    void syncFromPlayer();

    // 播放列表上一条 / 下一条按钮的可用状态（由播放器按播放列表情况下发）
    void setNavigationEnabled(bool previous, bool next);

    // 快照按钮可用状态（由播放器的工具权限下发）
    void setSnapshotEnabled(bool on);

    // 文件工具按钮可用状态（由播放器的工具权限下发）
    void setFileEnabled(bool on);

    // 按 03 §3.2 控制键置灰（play/pause/stop/prev/next/seek/loop/shuffle/clear/snapshot/file）；
    // 与播放态、导航态叠加生效，任一来源要求禁用即置灰
    void setControlEnabled(const QString& key, bool enabled);

    // 放大模式状态：放大/还原按钮高亮
    void setFullscreenActive(bool on);
    // 控件使能（player_controls 宽表）：逐项控制本控制条控件可用状态
    void setControlPermissions(const sp::playerdb::ToolPermissions& tools);

signals:
    void stateDirty();                // 控制条本地交互完成，请求刷新并上报播放状态
    void volumeChanged(int volume);
    void mutedChanged(bool muted);
    void loopModeChanged(int mode);   // sp::LoopMode
    void previousRequested();         // 切换到播放列表上一条
    void nextRequested();             // 切换到播放列表下一条
    void jumpBackwardRequested(double deltaSec); // 相对快退（默认 −5 s）
    void jumpForwardRequested(double deltaSec);  // 相对快进（默认 +5 s）
    void stepBackwardRequested();     // 逐帧后退（暂停态，仅 Sync-Lock 主播端 + seek 开关）
    void stepForwardRequested();      // 逐帧前进（同上）
    void snapshotRequested();         // 保存当前画面快照
    void fileRequested();             // 打开本地文件
    void playlistRequested();         // 显示/隐藏本地播放列表
    void fullscreenRequested();       // 全屏 / 退出全屏

    // 以下信号在 PlaybackControlBar 已本地调用 MediaPlayer 后 emit，
    // PlayerTile 接到后只需 emit remoteCommandRequested 下发同步指令。
    void playRequested();
    void pauseRequested();
    void stopRequested();
    void seekRequested(double position);
    void rateRequested(double rate);
    void volumeControlRequested(int volume);
    void muteControlRequested(bool muted);

protected:
    void paintEvent(QPaintEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    void enterEvent(QEvent* event) override;
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    void buildUi();
    void reposition();
    void applyAdaptiveLayout();
    void placeControls(int rows);
    void updateLoopButton();
    void flashLoopHint(const QString& text);
    void updateVolumeIcon();
    void updateSpeedButton(double rate);
    void updateTransportButtons();
    void updateTimeLabels(double position, double duration);
    void setHovered(bool hovered);
    void showBar();
    void hideBar();
    void updateHoverSoon();
    bool interactionActive() const;
    QString formatTime(double seconds) const;
    bool controlAllowed(const QString& key) const;

    QWidget* m_host = nullptr;
    // [LEGACY-S4] MediaPlayer* m_player = nullptr;
    ViewState m_view;
    bool m_hasView = false;

    QGridLayout* m_grid = nullptr;
    QToolButton* m_playButton = nullptr;
    QToolButton* m_pauseButton = nullptr;
    QToolButton* m_stopButton = nullptr;
    QToolButton* m_prevButton = nullptr;
    QToolButton* m_nextButton = nullptr;
    QToolButton* m_jumpBackwardButton = nullptr;
    QToolButton* m_jumpForwardButton = nullptr;
    QToolButton* m_stepBackwardButton = nullptr;
    QToolButton* m_stepForwardButton = nullptr;
    QSlider* m_progress = nullptr;
    QLabel* m_currentLabel = nullptr;
    QLabel* m_totalLabel = nullptr;
    QToolButton* m_speedButton = nullptr;
    QMenu* m_speedMenu = nullptr;
    QToolButton* m_muteButton = nullptr;
    QSlider* m_volumeSlider = nullptr;
    QToolButton* m_loopButton = nullptr;
    QToolButton* m_snapshotButton = nullptr;
    QToolButton* m_fileButton = nullptr;
    QToolButton* m_playlistButton = nullptr;
    QToolButton* m_fullscreenButton = nullptr;

    QTimer* m_idleTimer = nullptr;
    bool m_opaque = false;
    QGraphicsOpacityEffect* m_opacity = nullptr;
    QPropertyAnimation* m_fade = nullptr;

    QList<QWidget*> m_watchedChildren;
    double m_duration = 0.0;
    int m_volume = 100;
    bool m_muted = false;
    bool m_autoHide = true;
    bool m_permissionVisible = true;    // server.playerTool：false 时禁止自动显示
    bool m_hovered = false;
    bool m_fadeVisible = true;
    bool m_seekWasPlaying = false;
    bool m_scrubbing = false;
    bool m_navPrevious = false;
    bool m_navNext = false;
    sp::LoopMode m_loopMode = sp::LoopMode::Sequential;
    QHash<QString, bool> m_controlEnabled;  // 模型下发的按键使能，缺省视为允许
};
