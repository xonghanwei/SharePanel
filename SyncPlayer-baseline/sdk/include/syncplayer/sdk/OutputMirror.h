#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace syncplayer::sdk {

// F12 调试用的输出镜像快照：只记录，不参与出光。
struct MirrorFrame {
    bool listening = false;
    bool valid = false;
    std::uint64_t packets = 0;
    std::size_t bytes = 0;
    std::array<std::uint8_t, 32> head{};
};

// 在 127.0.0.1:port 绑定只读监听口；幂等，端口变化时自动重绑。
// 返回 false 表示监听不可用（不影响真实出光目标）。
bool startOutputMirror(std::uint16_t port);
void stopOutputMirror();
MirrorFrame outputMirrorSnapshot();

} // namespace syncplayer::sdk
