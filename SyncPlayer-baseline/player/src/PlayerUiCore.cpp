#include "syncplayer/player/PlayerUiCore.h"

#include <cstdlib>
#include <string>

#include "syncplayer/log/Log.h"
#include "syncplayer/player/PlayerRuntime.h"
#include "syncplayer/protocol/RoomSwitchFeature.h"
#include "syncplayer/sdk/FeatureGates.h"

namespace syncplayer::player {
namespace {

QString utf8(const std::string& value)
{
    return QString::fromUtf8(value.data(), static_cast<int>(value.size()));
}

QString clientStateText(sdk::ClientState state)
{
    switch (state) {
    case sdk::ClientState::Idle:
        return QStringLiteral("空闲");
    case sdk::ClientState::Connecting:
        return QStringLiteral("连接中");
    case sdk::ClientState::Handshaking:
        return QStringLiteral("握手中");
    case sdk::ClientState::Connected:
        return QStringLiteral("已连接（未进房）");
    case sdk::ClientState::Ready:
        return QStringLiteral("已连接");
    case sdk::ClientState::Closing:
        return QStringLiteral("断开中");
    case sdk::ClientState::Closed:
        return QStringLiteral("已断开");
    }
    return QStringLiteral("未知");
}

// 房间状态文案：房内 / 房间外等待 / 未进房。
QString roomLabel(const PlayerRuntime& runtime)
{
    if (runtime.isJoined()) {
        const auto room = runtime.activeRoomId();
        return room == protocol::kAutoRoomId ? QStringLiteral("房间（自动）")
                                             : QStringLiteral("房间 %1").arg(room);
    }
    if (runtime.isWaitingOutsideRoom()) {
        return QStringLiteral("房间外等待");
    }
    return QStringLiteral("未进房");
}

} // namespace

bool playerUiSplitEnabled() noexcept
{
    const char* value = std::getenv("SP_PLAYER_UI_SPLIT");
    if (value == nullptr) {
        return true;
    }
    const std::string text(value);
    return !(text == "0" || text == "false" || text == "off");
}

PlayerUiCore::PlayerUiCore(PlayerRuntime& runtime)
    : runtime_(runtime)
{
}

PlayerUiCapabilities PlayerUiCore::capabilities() const
{
    const bool host = runtime_.config().client.role == protocol::Role::Host;
    // Sync-Lock 才开放主播端定位/变速；Follow 或分播端一律不给。
    const bool syncLock = runtime_.controller().syncStrictness() != 0;
    PlayerUiCapabilities caps;
    caps.isHost = host;
    caps.canUseFileTool = host;
    caps.canControlPlayback = host;
    caps.canSeek = host && syncLock && runtime_.seekEnabled();
    caps.canSetRate = host && syncLock && runtime_.rateEnabled();
    caps.canChangeLoopMode = host;
    // Follow 播放态禁止切素材；Sync-Lock 保持原能力，不叠加这条限制。
    const protocol::Phase phase = runtime_.controller().phase();
    const bool playingPhase = phase == protocol::Phase::Scheduled ||
        phase == protocol::Phase::Playing || phase == protocol::Phase::Paused;
    caps.canSelectMaterial = host && (syncLock || !playingPhase);
    caps.canUseAutoPlay = host;
    caps.canSetStartupFullscreen = !host;
    caps.canTakeOver = false;
    caps.takeOverConfigured = runtime_.config().replicaControlEnabled;
    return caps;
}

PlayerUiTitleView PlayerUiCore::titleView(int clientState) const
{
    PlayerUiTitleView view;
    const PlayerUiCapabilities caps = capabilities();
    // 分播端身份标识：窗口标题栏带上本端名称与 session id。
    if (!caps.isHost) {
        const QString clientName = utf8(runtime_.config().client.name);
        // 分播身份序号：使用房层分配的 slot（主播占 0，分播从 1 起）。
        const auto slot = runtime_.client().slot();
        const QString sessionText = slot == protocol::kUnassignedSlot
            ? QStringLiteral("--")
            : QString::number(slot);
        view.windowTitle = QStringLiteral("SyncPlayer · %1 · session %2")
                               .arg(clientName.isEmpty() ? QStringLiteral("（未命名）")
                                                         : clientName,
                                    sessionText);
    }
    QString meta = QStringLiteral("%1:%2 · %3 · %4")
                       .arg(QString::fromStdString(runtime_.config().serverHost),
                            QString::number(runtime_.config().serverPort),
                            roomLabel(runtime_),
                            clientStateText(static_cast<sdk::ClientState>(clientState)));
    if (runtime_.config().enableLighting) {
        meta += QStringLiteral(" · %1").arg(runtime_.lightingStatusText());
    }
    view.metaText = meta;
    return view;
}

PlayerUiNetworkView PlayerUiCore::networkView(int clientState) const
{
    PlayerUiNetworkView view;
    const auto state = static_cast<sdk::ClientState>(clientState);
    // 连接级语义：TCP 已建立（握手/已连接/已进房）即在线，与是否在房间无关。
    view.online = state == sdk::ClientState::Handshaking ||
        state == sdk::ClientState::Connected ||
        state == sdk::ClientState::Ready ||
        state == sdk::ClientState::Closing;
    view.tooltip = QStringLiteral("%1 · %2:%3 · %4")
                       .arg(clientStateText(state),
                            QString::fromStdString(runtime_.config().serverHost),
                            QString::number(runtime_.config().serverPort),
                            roomLabel(runtime_));
    return view;
}

PlayerUiRoomTabsView PlayerUiCore::roomTabsView() const
{
    PlayerUiRoomTabsView view;
    view.currentRoom = static_cast<std::uint32_t>(runtime_.activeRoomId());
    view.canSwitch = runtime_.canSwitchRoom(&view.reason);
    if (!kRoomSwitchEnabled && runtime_.isJoined()) {
        // 总开关关闭：标签保持可见但不可点击，避免发起切房。
        view.canSwitch = false;
        view.reason = QStringLiteral("房间切换暂未开放");
    }
    return view;
}

QString PlayerUiCore::currentMaterialDisplayName() const
{
    const QString currentHash = utf8(runtime_.currentMaterialHash());
    if (currentHash.isEmpty()) {
        return QString();
    }
    const auto views = runtime_.materials().materials();
    for (const fileserver::MaterialView& view : views) {
        if (currentHash.compare(utf8(view.entry.sha256), Qt::CaseInsensitive) == 0) {
            return utf8(view.entry.materialId);
        }
    }
    return QString();
}

PlayerUiCommandResult PlayerUiCore::requestPlaybackCommand(protocol::CommandType command)
{
    PlayerUiCommandResult result;
    bool ok = false;
    switch (command) {
    case protocol::CommandType::Play: {
        if (!sdk::gates::allow(sdk::gates::Gate::UiPlayCommand,
                               "界面播放命令（控制条/菜单）",
                               "playbackId=" +
                                   std::to_string(runtime_.controller().playbackId()))) {
            return result;
        }
        // 播放列表驱动：房间还没有轮次时自动选中首项并预热，一次点击即可开播。
        if (runtime_.controller().playbackId() == 0) {
            if (!runtime_.selectFirstPlaylistItem()) {
                result.notice = PlayerUiNotice::Toast;
                result.text = QStringLiteral("素材列表为空，请先添加素材");
                return result;
            }
            result.notice = PlayerUiNotice::Toast;
            result.text = QStringLiteral("正在准备播放列表首项，就绪后请再点一次播放");
            return result;
        }
        // 停止后本地播放器回到空闲，服务端也没有可用轮次：重新点选当前素材，
        // 由 Prepare→就绪自动起播重建轮次，避免直接发 Play 被服务端 InvalidPhase 拒绝。
        const sdk::PlayerPortState portState = runtime_.playerPortState();
        if (portState == sdk::PlayerPortState::Idle ||
            portState == sdk::PlayerPortState::Stopped) {
            const std::string current = runtime_.controller().preparedMaterialHash();
            bool requested = false;
            if (!current.empty()) {
                // 到点起播（服务端统一裁定）开启时由 Control(Play) 起播，主播端不自行 Play。
                runtime_.controller().setAutoPlayAfterPrepare(
                    !runtime_.controller().scheduledStartEnabled());
                requested = runtime_.selectMaterial(current);
                if (!requested) {
                    runtime_.controller().setAutoPlayAfterPrepare(false);
                }
            }
            if (!requested) {
                requested = runtime_.selectFirstPlaylistItem();
                if (requested) {
                    runtime_.controller().setAutoPlayAfterPrepare(
                        !runtime_.controller().scheduledStartEnabled());
                }
            }
            result.notice = PlayerUiNotice::Toast;
            result.text = requested ? QStringLiteral("正在准备当前素材，就绪后自动播放")
                                    : QStringLiteral("素材列表为空，请先添加素材");
            return result;
        }
        ok = runtime_.controller().play();
        break;
    }
    case protocol::CommandType::Pause: {
        // 空闲/仅加载时暂停没有意义：不下发，避免服务端 InvalidPhase 的误报。
        const sdk::PlayerPortState state = runtime_.playerPortState();
        if (state != sdk::PlayerPortState::Playing &&
            state != sdk::PlayerPortState::Paused) {
            return result;
        }
        ok = runtime_.controller().pause();
        break;
    }
    case protocol::CommandType::Stop: {
        const sdk::PlayerPortState state = runtime_.playerPortState();
        if (state != sdk::PlayerPortState::Playing &&
            state != sdk::PlayerPortState::Paused) {
            return result;
        }
        ok = runtime_.stopPlayback();
        break;
    }
    default:
        break;
    }
    if (!ok) {
        result.notice = PlayerUiNotice::Toast;
        result.text = QStringLiteral("播放控制发送失败：素材尚未就绪");
        SP_LOG_WARN(QStringLiteral("Player"),
                    QStringLiteral("播放控制发送失败，命令 %1")
                        .arg(static_cast<int>(command)));
    }
    return result;
}

PlayerUiCommandResult PlayerUiCore::requestAdjacentMaterial(int direction)
{
    PlayerUiCommandResult result;
    if (!capabilities().isHost) {
        return result;
    }
    if (runtime_.materials().materials().empty()) {
        result.notice = PlayerUiNotice::Toast;
        result.text = QStringLiteral("播放列表为空");
        return result;
    }
    // 上一个/下一个同样是播放中的手动切换，受同一套三层管控约束。
    const auto decision = runtime_.manualSwitchDecision();
    if (decision != PlayerRuntime::ManualSwitchDecision::Allowed) {
        result.notice = PlayerUiNotice::Toast;
        result.text = decision == PlayerRuntime::ManualSwitchDecision::DeniedAutoPlay
            ? QStringLiteral("自动播放模式下禁止手动切换素材")
            : QStringLiteral("配置已禁止播放中手动切换素材");
        return result;
    }
    if (!sdk::gates::allow(sdk::gates::Gate::UiPlayCommand,
                           direction < 0 ? "界面上一个命令" : "界面下一个命令",
                           "playbackId=" +
                               std::to_string(runtime_.controller().playbackId()))) {
        return result;
    }
    // 上一个/下一个由服务端推进 playlistIndex 并下发 Prepare，三端游标一致。
    const bool ok = direction < 0 ? runtime_.controller().previous()
                                  : runtime_.controller().next();
    if (!ok) {
        // 区分真正的原因：没有播放轮次（还没加载素材）与连接未就绪（重连/加入中）。
        result.notice = PlayerUiNotice::Toast;
        result.text = runtime_.controller().playbackId() == 0
            ? QStringLiteral("还没有加载素材，请先选择素材")
            : QStringLiteral("连接尚未就绪，请稍后重试");
    }
    return result;
}

PlayerUiCommandResult PlayerUiCore::requestSelectMaterial(const QString& materialHash)
{
    PlayerUiCommandResult result;
    if (materialHash.isEmpty() || !capabilities().isHost) {
        return result;
    }
    // 三层管控：自动播放恒禁止；配置可禁；允许时走手动停止流程。
    const auto decision = runtime_.manualSwitchDecision();
    if (decision == PlayerRuntime::ManualSwitchDecision::DeniedAutoPlay) {
        result.notice = PlayerUiNotice::Toast;
        result.text = QStringLiteral("自动播放模式下禁止手动切换素材");
        return result;
    }
    if (decision == PlayerRuntime::ManualSwitchDecision::DeniedByConfig) {
        result.notice = PlayerUiNotice::Toast;
        result.text = QStringLiteral("配置已禁止播放中手动切换素材");
        return result;
    }
    // 点选素材：到点起播关闭时由主播端在 Ready 后自动发 Play；开启时等 Control(Play)。
    SP_LOG_INFO(QStringLiteral("Gate"),
                QStringLiteral("[Gate] autoPlayAfterPrepare 置位：素材点选 %1")
                    .arg(materialHash));
    runtime_.controller().setAutoPlayAfterPrepare(
        !runtime_.controller().scheduledStartEnabled());
    QString reason;
    if (!runtime_.requestManualSwitch(materialHash.toStdString(), reason)) {
        runtime_.controller().setAutoPlayAfterPrepare(false);
        result.notice = PlayerUiNotice::MaterialStatus;
        result.text = reason.isEmpty()
            ? QStringLiteral("选择播放请求发送失败，请检查连接")
            : reason;
        return result;
    }
    if (runtime_.controller().phase() != protocol::Phase::Idle) {
        result.notice = PlayerUiNotice::Toast;
        result.text = QStringLiteral("已结束当前素材，等各端回执后切换");
    }
    return result;
}

PlayerUiCommandResult PlayerUiCore::requestRoomSwitch(std::uint32_t roomId)
{
    PlayerUiCommandResult result;
    const auto target = static_cast<protocol::RoomId>(roomId);
    if (target == 0) {
        return result;
    }
    if (target == runtime_.activeRoomId() && runtime_.isJoined()) {
        return result;
    }
    if (!kRoomSwitchEnabled && runtime_.isJoined()) {
        result.notice = PlayerUiNotice::Toast;
        result.text = QStringLiteral("房间切换暂未开放");
        return result;
    }
    if (runtime_.requestRoomSwitch(target)) {
        result.notice = PlayerUiNotice::Toast;
        result.text = QStringLiteral("正在切换到房间 %1").arg(roomId);
    }
    return result;
}

PlayerUiCommandResult PlayerUiCore::requestSetRoomId(std::uint32_t roomId)
{
    PlayerUiCommandResult result;
    runtime_.setRoomId(static_cast<protocol::RoomId>(roomId));
    result.notice = PlayerUiNotice::Toast;
    result.text = roomId == 0 ? QStringLiteral("正在切换到自动分配房间")
                              : QStringLiteral("正在切换到房间 %1").arg(roomId);
    return result;
}

PlayerUiCommandResult PlayerUiCore::requestRejoinRoom()
{
    PlayerUiCommandResult result;
    result.notice = PlayerUiNotice::Toast;
    if (runtime_.rejoinRoom()) {
        result.text = QStringLiteral("正在重新进入房间");
    } else if (runtime_.isJoined()) {
        result.text = QStringLiteral("已在房间中");
    } else {
        result.text = QStringLiteral("当前连接尚未恢复，请稍后再试");
    }
    return result;
}

bool PlayerUiCore::scheduledStartEnabled() const
{
    return runtime_.controller().scheduledStartEnabled();
}

void PlayerUiCore::setScheduledStartEnabled(bool on)
{
    runtime_.controller().setScheduledStartEnabled(on);
}

void PlayerUiCore::toggleAutoPlay()
{
    if (!capabilities().canUseAutoPlay) {
        return;
    }
    runtime_.setAutoPlay(!runtime_.autoPlay());
}

} // namespace syncplayer::player
