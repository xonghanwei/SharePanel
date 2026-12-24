#pragma once

#include <QString>

namespace sp {

// 循环播放模式：点击按钮按 顺序 → 列表 → 单曲 → 顺序 循环切换
enum class LoopMode {
    Sequential = 0,   // 顺序播放：播放结束即停在末尾
    ListLoop = 1,     // 列表循环：结束后跳到下一路有素材的播放器，末尾回到第一路
    SingleLoop = 2    // 单曲循环：结束后从头重播当前播放器
};

// 点击按钮后的下一模式
inline LoopMode nextLoopMode(LoopMode mode)
{
    switch (mode) {
    case LoopMode::Sequential:
        return LoopMode::ListLoop;
    case LoopMode::ListLoop:
        return LoopMode::SingleLoop;
    case LoopMode::SingleLoop:
        return LoopMode::Sequential;
    }
    return LoopMode::Sequential;
}

// 配置值（越界时回退到顺序播放）
inline LoopMode loopModeFromValue(int value)
{
    switch (value) {
    case 0:
        return LoopMode::Sequential;
    case 1:
        return LoopMode::ListLoop;
    case 2:
        return LoopMode::SingleLoop;
    default:
        return LoopMode::Sequential;
    }
}

inline QString loopModeName(LoopMode mode)
{
    switch (mode) {
    case LoopMode::Sequential:
        return QStringLiteral("顺序播放");
    case LoopMode::ListLoop:
        return QStringLiteral("列表循环");
    case LoopMode::SingleLoop:
        return QStringLiteral("单曲循环");
    }
    return QStringLiteral("顺序播放");
}

} // namespace sp
