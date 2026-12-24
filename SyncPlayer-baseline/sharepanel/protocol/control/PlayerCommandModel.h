#pragma once

#include <QJsonObject>

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace spgs::control {

inline constexpr int kPlayerCommandSchemaVersion = 1;

// 16 张 AV 卡片标识，与 LightShowServer/plugins/event/av_playback_plugin.cpp 一一对应。
inline constexpr const char* kCardLoadFile = "av.cmd.loadfile";
inline constexpr const char* kCardSeek = "av.cmd.seek";
inline constexpr const char* kCardPlay = "av.cmd.play";
inline constexpr const char* kCardPause = "av.cmd.pause";
inline constexpr const char* kCardPrevNext = "av.cmd.prevnext";
inline constexpr const char* kCardMute = "av.cmd.mute";
inline constexpr const char* kCardSecondary = "av.cmd.secondary";
inline constexpr const char* kCardFadeIn = "av.cmd.fadein";
inline constexpr const char* kCardFadeOut = "av.cmd.fadeout";
inline constexpr const char* kCardMidi = "av.cmd.midi";
inline constexpr const char* kCardTimecode = "av.cmd.timecode";
inline constexpr const char* kCardFullscreen = "av.cmd.fullscreen";
inline constexpr const char* kCardSnapshot = "av.cmd.snapshot";
inline constexpr const char* kCardVolume = "av.cmd.volume";
inline constexpr const char* kCardSpeed = "av.cmd.speed";
inline constexpr const char* kCardListMode = "av.cmd.listmode";

// 同步语义：prepare 走 Prepare/Ready 屏障；control 走 ControlEvent 顺序；
// load_only 走 prepareLoadOnly；timecode 走 Timecode 广播。
enum class SyncMode {
    Prepare,
    LoadOnly,
    Control,
    Timecode,
};

struct CardActionSpec {
    const char* cardId = nullptr;
    const char* action = nullptr;
    SyncMode syncMode = SyncMode::Control;
};

const std::vector<CardActionSpec>& cardActionSpecs();
bool findCardAction(const std::string& cardId, CardActionSpec* out = nullptr);
bool validateParams(const std::string& action,
                    const QJsonObject& params,
                    std::string* error = nullptr);

// 设备地址：LightShowServer 控制中心通过协议地址指定分组与主播放器。
// 控制中心与主播播放器之间不可见；只有本分组服务器解析该地址。
struct DeviceAddress {
    std::uint32_t groupId = 0;
    std::string primaryGuid; // 主播放器（primary）的 GUID
};

using DeviceAddressResolver =
    std::function<bool(const std::string& address, DeviceAddress* out)>;

// 上行请求：LightShowServer 控制中心 → 分组服务器（管理端）。
struct PlayerCommand {
    std::uint64_t seq = 0;
    std::string deviceAddress;
    std::uint32_t groupId = 0;
    std::string primaryGuid;
    std::string cardId;
    std::string action;
    std::string scope = "all";
    QJsonObject params;
    std::int64_t issuedAtUs = 0;
};

// 下行同步命令：组服务器仲裁后经 BusinessPayload(Json) 广播组内全部播放器。
struct PlayerCommandEvent {
    std::uint64_t seq = 0;
    std::uint32_t groupId = 0;
    std::uint32_t roomId = 0;
    std::string primaryGuid;
    std::uint64_t epoch = 0;
    std::uint64_t playbackId = 0;
    std::uint64_t controlRev = 0;
    std::uint64_t hostSeq = 0;
    std::int64_t startAtHostMonoUs = 0;
    std::string cardId;
    std::string action;
    QJsonObject params;
};

// 播放器回执：播放器 → 组服务器。
struct PlayerCommandAck {
    std::uint64_t seq = 0;
    std::string cardId;
    std::string playerGuid;
    bool ok = false;
    std::string error;
    std::int64_t appliedAtUs = 0;
};

// 汇总回执：组服务器 → LightShowServer。
struct GroupCommandAck {
    std::uint64_t seq = 0;
    std::uint32_t groupId = 0;
    std::string cardId;
    bool ok = false;
    std::string error;
    std::vector<PlayerCommandAck> replies;
};

} // namespace spgs::control
