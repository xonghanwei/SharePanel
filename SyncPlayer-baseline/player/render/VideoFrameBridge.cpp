#include "VideoFrameBridge.h"

#include "videoframe.h"

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/hwcontext_drm.h>
#include <libavutil/pixfmt.h>
}

namespace syncplayer::player::render {
namespace {

void applyColorInfo(const AVFrame& avFrame, FrameDescriptor& description)
{
    description.fullRange = avFrame.color_range == AVCOL_RANGE_JPEG;
    switch (avFrame.colorspace) {
    case AVCOL_SPC_BT709:
        description.colorMatrix = ColorMatrix::BT709;
        break;
    case AVCOL_SPC_BT470BG:
    case AVCOL_SPC_SMPTE170M:
        description.colorMatrix = ColorMatrix::BT601;
        break;
    case AVCOL_SPC_BT2020_NCL:
    case AVCOL_SPC_BT2020_CL:
        description.colorMatrix = ColorMatrix::BT2020;
        break;
    default:
        // 流未标注色彩空间时与 ffmpeg swscale 的默认口径一致（BT.601），
        // 保证 GPU 直绘与离屏/RGA 参考路径的画面同色。
        description.colorMatrix = ColorMatrix::BT601;
        break;
    }
}

} // namespace

FrameDescriptor describeVideoFrame(const VideoFrame& frame, std::uint64_t frameId)
{
    FrameDescriptor description;
    description.frameId = frameId;
    description.ptsUs = static_cast<std::int64_t>(frame.pts * 1000000.0 + 0.5);

    if (!frame.image.isNull()) {
        // CPU 路径：QImage 为 RGBX8888（字节序 R,G,B,X），按 RGBA8 描述。
        description.format = PixelFormat::RGBA8;
        description.width = frame.image.width();
        description.height = frame.image.height();
        description.data[0] = frame.image.constBits();
        description.stride[0] = frame.image.bytesPerLine();
        return description;
    }

    if (frame.yuvFrame != nullptr) {
        // GPU 直绘路径：解码器交来的是 NV12 的 AVFrame 引用（只映射指针，不拷贝）。
        const auto* avFrame = static_cast<const AVFrame*>(frame.yuvFrame.get());
        if (avFrame == nullptr || avFrame->data[0] == nullptr) {
            return description;
        }

        // Linux 零拷贝：RKMPP 输出的 DRM_PRIME 帧直接映射为 dmabuf 平面。
        if (avFrame->format == AV_PIX_FMT_DRM_PRIME) {
            const auto* descriptor =
                reinterpret_cast<const AVDRMFrameDescriptor*>(avFrame->data[0]);
            if (descriptor->nb_layers < 1) {
                return description;
            }
            const AVDRMLayerDescriptor& layer = descriptor->layers[0];
            if (layer.nb_planes < 2) {
                return description;
            }
            int objectIndices[2] = {layer.planes[0].object_index, layer.planes[1].object_index};
            for (int plane = 0; plane < 2; ++plane) {
                const int index = objectIndices[plane];
                if (index < 0 || index >= descriptor->nb_objects) {
                    return description;
                }
            }

            description.format = PixelFormat::NV12;
            description.width = avFrame->width;
            description.height = avFrame->height;
            description.surfaceType = SurfaceType::Dmabuf;
            description.dmabufPlaneCount = 2;
            for (int plane = 0; plane < 2; ++plane) {
                description.dmabufPlanes[plane].fd =
                    descriptor->objects[objectIndices[plane]].fd;
                description.dmabufPlanes[plane].offset = layer.planes[plane].offset;
                description.dmabufPlanes[plane].pitch = layer.planes[plane].pitch;
            }
            description.dmabufModifier =
                descriptor->objects[objectIndices[0]].format_modifier;
            applyColorInfo(*avFrame, description);
            return description;
        }

        description.format = PixelFormat::NV12;
        description.width = avFrame->width;
        description.height = avFrame->height;
        description.data[0] = avFrame->data[0];
        description.data[1] = avFrame->data[1];
        description.stride[0] = avFrame->linesize[0];
        description.stride[1] = avFrame->linesize[1];
        applyColorInfo(*avFrame, description);
    }

    return description;
}

} // namespace syncplayer::player::render
