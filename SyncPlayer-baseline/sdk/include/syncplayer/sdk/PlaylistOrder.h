#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace syncplayer::sdk {

// 播放列表顺序的唯一事实来源：各端都按服务器素材库顺序持有 sha256 列表，
// 因此只要 hash 列表一致，序号与相邻关系必然一致。
inline int playlistIndexOf(const std::vector<std::string>& hashes, const std::string& hash)
{
    for (std::size_t i = 0; i < hashes.size(); ++i) {
        if (hashes[i] == hash) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

// 下一项序号；index < 0 表示从列表头开始，wrap 为真时末尾回到 0。
inline int playlistNextIndex(int count, int index, bool wrap)
{
    if (count <= 0) {
        return -1;
    }
    if (index < 0) {
        return 0;
    }
    if (index + 1 < count) {
        return index + 1;
    }
    return wrap ? 0 : -1;
}

// 从当前项之后按循环模式找下一个可播放项；skip 标记本次会话要跳过的素材。
// loopMode：0=顺序（末尾返回 -1），1=列表循环，2=单曲循环。
// currentIndex < 0 时从列表头开始；全部素材被跳过或无可播放项时返回 -1。
inline int playlistAdvanceIndex(int count, int currentIndex, int loopMode,
                                const std::vector<bool>& skip)
{
    if (count <= 0) {
        return -1;
    }
    const auto playable = [count, &skip](int index) {
        if (index < 0 || index >= count) {
            return false;
        }
        return index >= static_cast<int>(skip.size()) || !skip[static_cast<std::size_t>(index)];
    };
    // 单曲循环：当前项可播放则重播；当前项已被跳过时继续向后找。
    if (loopMode == 2 && playable(currentIndex)) {
        return currentIndex;
    }
    const bool wrap = loopMode != 0;
    int index = currentIndex;
    for (int step = 0; step < count; ++step) {
        index = playlistNextIndex(count, index, wrap);
        if (index < 0) {
            return -1;
        }
        if (playable(index)) {
            return index;
        }
    }
    return -1;
}

// 上一项序号；index < 0 表示从列表尾开始，wrap 为真时首项回到末尾。
inline int playlistPreviousIndex(int count, int index, bool wrap)
{
    if (count <= 0) {
        return -1;
    }
    if (index < 0) {
        return wrap ? count - 1 : -1;
    }
    if (index == 0) {
        return wrap ? count - 1 : -1;
    }
    return index >= count ? count - 1 : index - 1;
}

} // namespace syncplayer::sdk
