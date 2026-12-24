#pragma once

#include <QString>

#include <cstdint>

#include "syncplayer/protocol/WireTypes.h"

namespace syncplayer::player {

class PlayerRuntime;

// 主播端/分播端界面拆分的总开关。
// 默认开启：窗口只读能力表与视图数据、只发命令，角色判定与播放/房间决策收口到
// PlayerUiCore。设为 0（环境变量 SP_PLAYER_UI_SPLIT=0）时，命令类方法回退到窗口内
// 保留的旧实现，行为与拆分前一致。
bool playerUiSplitEnabled() noexcept;

// 角色权限（由 PlayerUiCore 根据角色与配置推导）。界面只读，不得自行判断角色。
struct PlayerUiCapabilities {
    bool isHost = false;
    // 文件工具：控制条文件按钮、系统菜单“打开素材/添加U盘素材”。
    bool canUseFileTool = false;
    // 播放控制：播放/暂停/停止/上一项/下一项（菜单与控制条）。
    bool canControlPlayback = false;
    // 定位与快速跳转：仅 Sync-Lock 主播端在开关打开时可用。
    bool canSeek = false;
    // 变速：仅 Sync-Lock 主播端在变速开关打开时可用。
    bool canSetRate = false;
    // 循环模式：由主播端决定并随房间下发。
    bool canChangeLoopMode = false;
    // 素材库“选择播放”（主播专用）。
    bool canSelectMaterial = false;
    // 自动播放开关（主播专用）。
    bool canUseAutoPlay = false;
    // 启动时全屏（分播端专用）。
    bool canSetStartupFullscreen = false;
    // 接管主播身份：预留能力，当前版本不生效。
    bool canTakeOver = false;
    bool takeOverConfigured = false;
};

// 标题栏视图：窗口标题 + 运行态元信息。
struct PlayerUiTitleView {
    // 为空表示不修改窗口标题（主播端由启动参数决定）。
    QString windowTitle;
    QString metaText;
};

// 网络指示灯视图。
struct PlayerUiNetworkView {
    bool online = false;
    QString tooltip;
};

// 房间标签视图。
struct PlayerUiRoomTabsView {
    std::uint32_t currentRoom = 0;
    bool canSwitch = false;
    QString reason;
};

// 命令回执的展示位置：界面只负责按类型显示，不参与判定。
enum class PlayerUiNotice {
    None,            // 不提示（命令被静默忽略或已内部处理）
    Toast,           // 浮动提示
    MaterialStatus,  // 素材库状态行（失败原因）
};

struct PlayerUiCommandResult {
    PlayerUiNotice notice = PlayerUiNotice::None;
    QString text;
};

// 播放者核心（界面侧）：角色权限、播放/同步决策与房间/播放器操作的唯一出口。
// 不依赖任何 QWidget；界面通过 capabilities()/titleView() 等只读数据渲染，
// 通过 request*() 发命令。
class PlayerUiCore final {
public:
    explicit PlayerUiCore(PlayerRuntime& runtime);

    PlayerUiCapabilities capabilities() const;

    PlayerUiTitleView titleView(int clientState) const;
    PlayerUiNetworkView networkView(int clientState) const;
    PlayerUiRoomTabsView roomTabsView() const;
    // 当前素材的显示名（素材列表未到时返回空）。
    QString currentMaterialDisplayName() const;

    // 播放控制（控制条/菜单）：Play/Pause/Stop/Previous/Next。
    PlayerUiCommandResult requestPlaybackCommand(protocol::CommandType command);
    // 播放列表上一条/下一条（direction < 0 为上一条）。
    PlayerUiCommandResult requestAdjacentMaterial(int direction);
    // 素材库“选择播放”。
    PlayerUiCommandResult requestSelectMaterial(const QString& materialHash);
    // 房间切换 / 设置房号 / 重新进房。
    PlayerUiCommandResult requestRoomSwitch(std::uint32_t roomId);
    PlayerUiCommandResult requestSetRoomId(std::uint32_t roomId);
    PlayerUiCommandResult requestRejoinRoom();

    // 同步起播开关（主播端同步决策）。
    bool scheduledStartEnabled() const;
    void setScheduledStartEnabled(bool on);
    // 自动播放开关（主播专用，否则忽略）。
    void toggleAutoPlay();

private:
    PlayerRuntime& runtime_;
};

} // namespace syncplayer::player
