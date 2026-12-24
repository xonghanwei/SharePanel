#pragma once

#include <QVector>
#include <QWidget>

class QGridLayout;
class QToolButton;
class QTimer;
class QGraphicsOpacityEffect;
class QPropertyAnimation;

// 播放器右上角浮动工具条：半透明背景，悬停加深，空闲自动淡出
class FloatingToolbar : public QWidget
{
    Q_OBJECT
public:
    explicit FloatingToolbar(QWidget* host, bool opaque = false);

    // 工具栏按钮标识：与 device.tool_*_enabled 字段一一对应
    enum class Tool
    {
        Network,
        Secondary,
        Settings,
        Midi,
        Playlist
    };

    // 按数据库配置启用/禁用对应按钮
    void setToolEnabled(Tool tool, bool enabled);

    void setSecondaryActive(bool on);
    // MIDI 时间码开关状态（来自 player_midiport.state，终端只读）；detail 为端口描述
    void setMidiState(bool enabled, const QString& detail = QString());
    // 网络连接状态：true=蓝色高亮，false=灰色；detail 非空时作为悬停提示展示当前运行态
    void setNetworkOnline(bool online, const QString& detail = QString());
    // 按 03 §3.2 控制键置灰工具栏按钮（network/secondary/settings/playlist）
    void setControlEnabled(const QString& key, bool enabled);
    void setAutoHideEnabled(bool on);
    bool autoHideEnabled() const { return m_autoHide; }
    // 服务器权限（上方工具栏开关）：关闭后禁止任何自动显示，重新开启时恢复不透明度
    void setPermissionVisible(bool visible);
    bool permissionVisible() const { return m_permissionVisible; }
    // 无合成器平台关闭透明度淡入淡出，改为直接显示/隐藏
    void setFadeEnabled(bool enabled);

    // 鼠标进入/移动该控件时视为一次操作（如播放器画面）
    void watchWidget(QWidget* widget);
    void notifyActivity();

signals:
    void secondaryToggled(bool on);
    // MIDI 图标只负责打开独立时间码窗口，不在终端切换开关
    void midiToolRequested();
    void settingsToolRequested();
    void playlistToolRequested();
    // 自动隐藏淡入淡出的目标可见性（供播放器信息标签等跟随同节奏显隐）
    void fadeVisibilityChanged(bool visible);

protected:
    void paintEvent(QPaintEvent* event) override;
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    void buildUi();
    void reposition();
    void relayoutButtons(int hostWidth);
    void setActive(QToolButton* button, bool active);
    void setHovered(bool hovered);
    void fadeTo(bool visible);
    void checkHoverSoon();

    QWidget* m_host = nullptr;
    QToolButton* m_networkButton = nullptr;    // 网络连接状态图标（只读指示）
    QToolButton* m_secondaryButton = nullptr;
    QToolButton* m_midiButton = nullptr;       // MIDI 时间码：点击打开独立信息窗口
    QToolButton* m_settingsButton = nullptr;
    QToolButton* m_playlistButton = nullptr;

    QGridLayout* m_grid = nullptr;
    QVector<QToolButton*> m_buttons;
    int m_columns = 0;
    int m_scaledButtonSize = 0;

    QGraphicsOpacityEffect* m_opacity = nullptr;
    QPropertyAnimation* m_fade = nullptr;
    bool m_opaque = false;
    QTimer* m_idleTimer = nullptr;
    QTimer* m_pulseTimer = nullptr;

    bool m_networkOnline = false;       // 网络连接状态
    bool m_secondaryActive = false;
    bool m_autoHide = true;
    bool m_permissionVisible = true;    // server.systemTool：false 时禁止自动显示
    bool m_hovered = false;
    bool m_pulseOn = false;
    bool m_fadeVisible = true;
};
