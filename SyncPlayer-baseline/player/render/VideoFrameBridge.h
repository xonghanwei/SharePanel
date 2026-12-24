#pragma once

#include <cstdint>

#include "FrameDescriptor.h"

struct VideoFrame;

namespace syncplayer::player::render {

// 把显示层现有的 VideoFrame 适配为 FrameDescriptor（第56章 §3.3）：
// 只做描述与指针映射，不拷贝像素；返回的描述仅在 frame 存活期间有效，
// 因此只适用于同步 present。
FrameDescriptor describeVideoFrame(const VideoFrame& frame, std::uint64_t frameId);

} // namespace syncplayer::player::render
