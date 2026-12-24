#pragma once

#include "syncplayer/player/media/IWallClock.h"

// 时间源适配器：把现有 GlobalClock 单例接到 IWallClock 上。
// 只有本文件依赖 GlobalClock，播放器与管线不直接使用单例。
class GlobalClockWallClock final : public syncplayer::player::IWallClock
{
public:
    double nowSeconds() const override;
};
