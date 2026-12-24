#pragma once

#include <cstdint>

namespace syncplayer::player {

// 播放器状态（纯数据，不含任何行为、定时器或通知）。
// 数值与旧 MediaPlayer::State 的上报值保持一致，避免 stateChanged(int) 语义变化。
enum class PlayerState : std::uint8_t {
    Stopped = 0,
    Playing = 1,
    Paused = 2,
    Error = 3,
};

// 播放器状态 store（纯数据）：状态、首帧、时钟质量与位置。
// S5 起由 PlayerPlaybackCore 持有并更新；MediaPlayer 不再另立状态类型。
struct PlayerStateData {
    PlayerState state = PlayerState::Stopped;
    // 本次起播/定位后是否已呈现过有效帧。
    bool firstFrameReady = false;
    // 时钟质量：无音轨或音频设备未开时按墙钟视为健康；有音频时钟时以音频时钟可用为准。
    bool clockQualityOk = false;
    // 当前播放位置（秒），与 position() 同源。
    double positionSeconds = 0.0;
};

} // namespace syncplayer::player
