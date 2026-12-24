#pragma once

#include <functional>
#include <string>

namespace syncplayer::sdk::gates {

// 调试用分档锁：仅当显式启用（命令行传 --gate-level）时生效。
// level=0 全部放开；level 每加 1，多锁住一条路径；level>=路径档位即锁住。
// 未启用时默认全放开，且不打印任何门禁日志，行为与未接入门控一致。
enum class Gate {
    JoinPreparePlay = 0,     // 档位 11 进房/prepare 阶段的真实起播（Engine::open 内的 play）
    SnapshotStartIntent,     // 档位 5  Ready 后按快照 startIntent 直接起播
    AutoPlay,                // 档位 6  自动播放（PlayerRuntime::maybeAutoPlay）
    AutoSelect,              // 档位 8  自动选播（PlayerRuntime::maybeAutoSelectPlaylist）
    AutoAdvance,             // 档位 7  自动续播（pumpAdvance → tryAdvancePlaylist）
    StandbyPreload,          // 档位 10 standby 预加载（预热下一条素材）
    DeferredPlayResend,      // 档位 4  tick 补发被推迟的 Play
    RetryJoinPlayback,       // 档位 3  tick 重试加入/起播
    FrozenRecoveryReopen,    // 档位 9  画面冻结自愈重开解码器
    UiPlayCommand,           // 档位 2  界面播放类命令（控制条/菜单/上一下一个/进度条释放）
    AutoPlayAfterPrepare,    // 档位 1  选素材后 Ready 自动起播（autoPlayAfterPrepare_）
    Count,
};

constexpr unsigned kMaxGateLevel = 11;

// 门控总开关：默认关闭（全放开、不记日志）；显式传 --gate-level 时打开。
bool enabled() noexcept;
void setEnabled(bool value) noexcept;

const char* name(Gate gate) noexcept;
unsigned levelOf(Gate gate) noexcept;

// 当前档位（0..kMaxGateLevel）；locked(gate) == level() >= levelOf(gate)。
unsigned level() noexcept;
void setLevel(unsigned value) noexcept;

bool locked(Gate gate) noexcept;

// 判定并写日志：返回是否允许（未锁住）。门控未启用时直接返回 true 且不写日志；
// 启用后无论允许与否都会记录一条判定结果。
bool allow(Gate gate, const std::string& action, const std::string& detail = std::string());

// 设置日志出口（由应用层注入，通常转入统一日志中心）。
void setLogger(std::function<void(const std::string&)> logger);

// 启动时打印档位表：第几档、对应路径、当前锁/放。
void logStates();

} // namespace syncplayer::sdk::gates
