#pragma once

#include <memory>

#include "IVideoRenderer.h"

namespace syncplayer::player::render {

// 创建默认渲染器（第59章 §15.2 / 第56章 §7.1）：
// - 默认返回离屏实现（第58章），保证无条件可用；
// - Windows 下仅当环境变量 SYNC_RENDER_BACKEND=d3d11 且 allowGpu=true 时创建 D3D11 实现；
// - Linux 下 allowGpu=true 时默认（auto）优先 dmabuf-gl，SYNC_RENDER_BACKEND=offscreen/rga
//   可显式退回离屏；
// - 调用方在 configure/present 失败时应自行回退到离屏实现并记录 dmabuf-gl fallback。
std::unique_ptr<IVideoRenderer> createRenderer(bool allowGpu);

// 后端名称，用于日志：offscreen / d3d11。
const char* backendName(const IVideoRenderer& renderer);

} // namespace syncplayer::player::render
