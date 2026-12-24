#pragma once

#include <cstdint>
#include <functional>

namespace syncplayer::player::render {

// 像素格式（第56章 §7.1）。
enum class PixelFormat {
    Unknown,
    I420,
    NV12,
    P010,
    RGBA8,
    BGRA8,
};

// 无拷贝表面类型（第56章 §7.2）。
enum class SurfaceType {
    None,
    D3D11Texture2D,
    GLTexture,
    AndroidHardwareBuffer,
    AndroidSurface,
    // Linux dmabuf（第56章 §7.1 扩展）：NV12 双平面分别导入 EGLImage。
    Dmabuf,
};

// dmabuf 平面描述：fd 归解码器所有，present 返回前保持有效。
struct DmabufPlane {
    int fd = -1;
    int offset = 0;
    int pitch = 0;
};

// YUV→RGB 使用的色彩矩阵（第57章 §4.4，第56章 §15.2 “待扩展”项）。
enum class ColorMatrix {
    BT601 = 0,
    BT709 = 1,
    BT2020 = 2,
};

// 解码器与呈现器之间的统一帧描述（第56章 §7.3）。
// 不含所有权：CPU 平面在 present 返回前有效；无拷贝表面由消费者调用
// releaseSurface 恰好一次（第57章 §5）。
struct FrameDescriptor {
    PixelFormat format = PixelFormat::Unknown;
    int width = 0;
    int height = 0;
    std::int64_t ptsUs = 0;
    std::uint64_t frameId = 0;

    // CPU 路径：仅拷贝模式有效。
    const std::uint8_t* data[3] = {nullptr, nullptr, nullptr};
    int stride[3] = {0, 0, 0};

    // 无拷贝路径：GPU 表面句柄 + 释放回调；releaseSurface 为空表示 CPU 帧。
    SurfaceType surfaceType = SurfaceType::None;
    void* nativeSurface = nullptr;
    std::function<void(void*)> releaseSurface;

    // dmabuf 路径：NV12 时 planes[0]=Y(R8)、planes[1]=UV(GR88)。
    // fd 由解码器的 AVFrame 持有，present 同步返回前不得释放。
    DmabufPlane dmabufPlanes[2];
    int dmabufPlaneCount = 0;
    std::uint64_t dmabufModifier = 0;

    // 色彩信息：默认按高清惯例 BT.709 + limited range。
    ColorMatrix colorMatrix = ColorMatrix::BT709;
    bool fullRange = false;
};

} // namespace syncplayer::player::render
