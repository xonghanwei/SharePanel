#pragma once

namespace syncplayer::player {

// 时间源接口：只负责提供单调递增的秒数，不参与播放状态与倍速计算。
// 播放器时钟的基准、倍速、是否走钟属于 MediaDecodePipeline 的数据成员，不单独建时钟类。
class IWallClock
{
public:
    virtual ~IWallClock() = default;
    virtual double nowSeconds() const = 0;
};

} // namespace syncplayer::player
