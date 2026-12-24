#include "RendererFactory.h"

#include <cstdlib>
#include <cstring>

#include "D3D11Renderer.h"
#include "OffscreenRenderer.h"

#if defined(SP_HAVE_EGL_DMABUF)
#include "EglDmabufRenderer.h"
#endif

namespace syncplayer::player::render {
namespace {

bool requestsBackend(const char* name)
{
    const char* backend = std::getenv("SYNC_RENDER_BACKEND");
    return backend != nullptr && std::strcmp(backend, name) == 0;
}

// 显式要求离屏（含历史标记 rga）时不启用 GPU 直绘。
bool requestsOffscreen()
{
    return requestsBackend("offscreen") || requestsBackend("rga")
        || requestsBackend("none");
}

} // namespace

std::unique_ptr<IVideoRenderer> createRenderer(bool allowGpu)
{
#if defined(_WIN32)
    if (allowGpu && requestsBackend("d3d11")) {
        return std::unique_ptr<IVideoRenderer>(new D3D11Renderer());
    }
#elif defined(SP_HAVE_EGL_DMABUF)
    // Linux 默认策略 auto：未显式指定后端时优先 dmabuf-gl；
    // 配置/呈现失败由调用方回退离屏+RGA（记录 dmabuf-gl fallback）。
    if (allowGpu && !requestsOffscreen()) {
        return std::unique_ptr<IVideoRenderer>(new EglDmabufRenderer());
    }
#else
    (void)allowGpu;
#endif
    return std::unique_ptr<IVideoRenderer>(new OffscreenRenderer());
}

const char* backendName(const IVideoRenderer& renderer)
{
    if (dynamic_cast<const D3D11Renderer*>(&renderer) != nullptr) {
        return "d3d11";
    }
#if defined(SP_HAVE_EGL_DMABUF)
    if (dynamic_cast<const EglDmabufRenderer*>(&renderer) != nullptr) {
        return "dmabuf-gl";
    }
#endif
    return "offscreen";
}

} // namespace syncplayer::player::render
