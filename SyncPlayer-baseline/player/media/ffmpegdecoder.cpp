#include "ffmpegdecoder.h"

#include <QDebug>
#include <QFileInfo>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <mutex>

#include "logger.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavdevice/avdevice.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/channel_layout.h>
#include <libavutil/cpu.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_drm.h>
#include <libavutil/imgutils.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

namespace {

QString ffError(int code)
{
    char buffer[256] = {0};
    av_strerror(code, buffer, sizeof(buffer));
    return QString::fromUtf8(buffer);
}

double framePts(const AVFrame* frame, AVRational timeBase, bool deviceInput, double fallback,
                double wallClock)
{
    int64_t timestamp = frame->best_effort_timestamp;
    if (timestamp == AV_NOPTS_VALUE)
        timestamp = frame->pts;
    if (timestamp == AV_NOPTS_VALUE)
        return deviceInput ? wallClock : fallback;
    return double(timestamp) * av_q2d(timeBase);
}

// 平台硬件解码后端：Windows 为 D3D11VA，Linux（RK3576）为 DRM 渲染节点上的 rkmpp。
#if defined(Q_OS_WIN)
constexpr AVHWDeviceType kHwDeviceType = AV_HWDEVICE_TYPE_D3D11VA;
constexpr const char* kHwDeviceName = "D3D11VA";
#elif defined(Q_OS_LINUX)
constexpr AVHWDeviceType kHwDeviceType = AV_HWDEVICE_TYPE_DRM;
constexpr const char* kHwDeviceName = "DRM/RKMPP";
#endif

// 进程级解码策略：由启动参数 --video-decode 设置，决定是否尝试硬件解码。
std::atomic<syncplayer::player::VideoDecodePolicy> g_videoDecodePolicy{
    syncplayer::player::VideoDecodePolicy::Auto};

#if defined(Q_OS_LINUX)
// FFmpeg 的 rkmpp 解码器按名称注册（h264_rkmpp 等），未编译 rkmpp 时回落到通用解码器。
const AVCodec* preferRockchipDecoder(const AVCodec* fallback)
{
    if (fallback == nullptr)
        return nullptr;
    const char* name = nullptr;
    switch (fallback->id) {
    case AV_CODEC_ID_H264: name = "h264_rkmpp"; break;
    case AV_CODEC_ID_HEVC: name = "hevc_rkmpp"; break;
    case AV_CODEC_ID_VP9: name = "vp9_rkmpp"; break;
    case AV_CODEC_ID_AV1: name = "av1_rkmpp"; break;
    default: break;
    }
    if (name == nullptr)
        return fallback;
    const AVCodec* decoder = avcodec_find_decoder_by_name(name);
    return decoder != nullptr ? decoder : fallback;
}

// DRM_PRIME 是否可走零拷贝直送：单层 NV12、双平面且句柄有效。
// 不满足时继续走原 RGA/回读路径，避免把未知布局交给渲染器。
bool drmPrimeIsNv12(const AVFrame* frame)
{
    if (frame == nullptr || frame->format != AV_PIX_FMT_DRM_PRIME || frame->data[0] == nullptr)
        return false;
    const auto* descriptor = reinterpret_cast<const AVDRMFrameDescriptor*>(frame->data[0]);
    if (descriptor->nb_layers < 1)
        return false;
    const AVDRMLayerDescriptor& layer = descriptor->layers[0];
    // DRM 图层格式用 fourcc 表示（'NV12' = 0x3231564E），个别实现直接填 AVPixelFormat 值。
    constexpr uint32_t kDrmFormatNv12 = 0x3231564E;
    if (layer.nb_planes < 2 ||
        (layer.format != kDrmFormatNv12 && layer.format != AV_PIX_FMT_NV12))
        return false;
    for (int plane = 0; plane < 2; ++plane) {
        const int index = layer.planes[plane].object_index;
        if (index < 0 || index >= descriptor->nb_objects || descriptor->objects[index].fd < 0)
            return false;
    }
    return frame->width > 0 && frame->height > 0;
}
#endif

} // namespace

namespace syncplayer::player {

void setVideoDecodePolicy(VideoDecodePolicy policy)
{
    g_videoDecodePolicy.store(policy, std::memory_order_relaxed);
}

VideoDecodePolicy videoDecodePolicy()
{
    return g_videoDecodePolicy.load(std::memory_order_relaxed);
}

const char* videoDecodePolicyName(VideoDecodePolicy policy)
{
    switch (policy) {
    case VideoDecodePolicy::Hardware: return "hw";
    case VideoDecodePolicy::Software: return "sw";
    case VideoDecodePolicy::Auto:
    default: return "auto";
    }
}

} // namespace syncplayer::player

FFmpegDecoder::FFmpegDecoder() = default;

FFmpegDecoder::~FFmpegDecoder()
{
    close();
}

int FFmpegDecoder::interruptCallback(void* opaque)
{
    FFmpegDecoder* self = static_cast<FFmpegDecoder*>(opaque);
    return self && self->m_stop.load() ? 1 : 0;
}

AVPixelFormat FFmpegDecoder::getFormatCallback(AVCodecContext* context,
                                               const AVPixelFormat* formats)
{
    auto* self = static_cast<FFmpegDecoder*>(context->opaque);
    if (self != nullptr && self->m_hwPixelFormat >= 0) {
        for (const AVPixelFormat* format = formats; *format != AV_PIX_FMT_NONE; ++format) {
            if (int(*format) == self->m_hwPixelFormat) {
                return *format;
            }
        }
    }
    // 硬件格式不可用：退回常见软件格式，避免解码器无法启动。
    for (const AVPixelFormat* format = formats; *format != AV_PIX_FMT_NONE; ++format) {
        if (*format == AV_PIX_FMT_YUV420P || *format == AV_PIX_FMT_NV12 ||
            *format == AV_PIX_FMT_YUVJ420P) {
            return *format;
        }
    }
    return formats[0];
}

bool FFmpegDecoder::open(const MediaSource& source, QString* error)
{
    close();
    // close() 会在 stop() 中置停止标志，重新打开前必须复位，否则中断回调会立即中断探测
    m_stop.store(false);

    m_deviceInput = (source.type == MediaSourceType::Device);
    m_source = source;
    m_videoStream = -1;
    m_audioStream = -1;
    m_duration = -1.0;
    m_nextAudioPts = 0.0;
    m_nextVideoPts = 0.0;

    static std::once_flag deviceOnce;
    std::call_once(deviceOnce, []() { avdevice_register_all(); });

    const AVInputFormat* inputFormat = nullptr;
    if (m_deviceInput) {
#if defined(Q_OS_WIN)
        const char* deviceFormat = "dshow";
#else
        const char* deviceFormat = "v4l2";
#endif
        inputFormat = av_find_input_format(deviceFormat);
        if (!inputFormat) {
            if (error)
                *error = QStringLiteral("FFmpeg 未启用 %1 输入设备支持")
                             .arg(QString::fromLatin1(deviceFormat));
            return false;
        }
    }

    QString inputUrl;
    if (m_deviceInput) {
#if defined(Q_OS_WIN)
        // 允许直接传入 "video=<name>" 形式的完整输入串
        inputUrl = source.path.contains(QLatin1Char('='))
                       ? source.path
                       : QStringLiteral("video=%1").arg(source.path);
#else
        // v4l2 直接使用设备节点路径（如 /dev/video0）
        inputUrl = source.path;
#endif
    } else {
        inputUrl = source.path;
    }

    AVDictionary* options = nullptr;
    if (!m_deviceInput && MediaSource::isUrl(inputUrl)) {
        // RTSP 默认走 TCP 更稳定；网络 I/O 与连接超时限制为 5 秒，
        // 避免地址不可达时打开操作长时间无响应
        av_dict_set(&options, "rtsp_transport", "tcp", 0);
        av_dict_set(&options, "stimeout", "5000000", 0);
        av_dict_set(&options, "rw_timeout", "5000000", 0);
    }

    // 先分配上下文并挂中断回调，使网络流在连接阶段也能被 stop() 打断
    if (!m_format)
        m_format = avformat_alloc_context();
    if (!m_format) {
        av_dict_free(&options);
        if (error)
            *error = QStringLiteral("无法创建媒体上下文");
        return false;
    }
    m_format->interrupt_callback.callback = &FFmpegDecoder::interruptCallback;
    m_format->interrupt_callback.opaque = this;

    int ret = avformat_open_input(&m_format, inputUrl.toUtf8().constData(), inputFormat, &options);
    av_dict_free(&options);
    if (ret < 0) {
        if (error)
            *error = QStringLiteral("打开输入失败: %1").arg(ffError(ret));
        return false;
    }

    m_format->interrupt_callback.callback = &FFmpegDecoder::interruptCallback;
    m_format->interrupt_callback.opaque = this;

    ret = avformat_find_stream_info(m_format, nullptr);
    if (ret < 0) {
        if (error)
            *error = QStringLiteral("读取流信息失败: %1").arg(ffError(ret));
        releaseResources();
        return false;
    }

    const AVCodec* videoCodec = nullptr;
    const AVCodec* audioCodec = nullptr;
    m_videoStream = av_find_best_stream(m_format, AVMEDIA_TYPE_VIDEO, -1, -1, &videoCodec, 0);
    m_audioStream = av_find_best_stream(m_format, AVMEDIA_TYPE_AUDIO, -1, -1, &audioCodec, 0);

    // 无视频流但存在音频流时按纯音频媒体解码（音频文件的循环播放依赖解码完成事件）
    if (m_videoStream < 0 || !videoCodec) {
        if (m_audioStream < 0 || !audioCodec) {
            if (error)
                *error = QStringLiteral("未找到可解码的音视频流");
            releaseResources();
            return false;
        }
        m_videoStream = -1;
        m_videoSize = QSize();
        m_frameInterval = 0.033;
    } else {
        const AVStream* videoStream = m_format->streams[m_videoStream];
        m_videoTimeBase = videoStream->time_base;
        m_videoSize = QSize(videoStream->codecpar->width, videoStream->codecpar->height);
        if (videoStream->avg_frame_rate.num > 0 && videoStream->avg_frame_rate.den > 0) {
            m_frameInterval = av_q2d(videoStream->avg_frame_rate);
            m_frameInterval = m_frameInterval > 0.0 ? 1.0 / m_frameInterval : 0.033;
        } else {
            m_frameInterval = 0.033;
        }

        // Linux 下 videoCodec 会被替换为 rkmpp 版本；软解回退时必须能回到通用解码器。
        const AVCodec* softwareVideoCodec = videoCodec;
#if defined(Q_OS_LINUX)
        softwareVideoCodec = avcodec_find_decoder(videoCodec->id);
        if (softwareVideoCodec == nullptr)
            softwareVideoCodec = videoCodec;
        videoCodec = preferRockchipDecoder(videoCodec);
#endif

        m_videoCodec = avcodec_alloc_context3(videoCodec);
        if (!m_videoCodec
            || avcodec_parameters_to_context(m_videoCodec, videoStream->codecpar) < 0) {
            if (error)
                *error = QStringLiteral("视频解码器初始化失败");
            releaseResources();
            return false;
        }
        m_videoCodec->pkt_timebase = m_videoTimeBase;
        // 所有分辨率都优先尝试硬件解码：实测高码率 1080p 软解速度可能低于实时帧率
        // （25fps 素材只能解出约 22fps），会导致呈现队列长期空、画面冻结或追帧失败。
        // --video-decode=sw 时强制软解（分播 A/B：验证 D3D11VA 偶发不供帧的影响）。
        const syncplayer::player::VideoDecodePolicy decodePolicy =
            syncplayer::player::videoDecodePolicy();
        const bool wantHardware =
            !m_deviceInput && decodePolicy != syncplayer::player::VideoDecodePolicy::Software;
        if (!m_deviceInput && decodePolicy == syncplayer::player::VideoDecodePolicy::Software) {
            spInfo(QStringLiteral("Media"),
                   QStringLiteral("%1: video-decode=sw 强制软件解码").arg(source.displayName),
                   m_playerId);
        }
        if (wantHardware) {
            const AVCodecHWConfig* hardwareConfig = nullptr;
            for (int index = 0;; ++index) {
                const AVCodecHWConfig* candidate = avcodec_get_hw_config(videoCodec, index);
                if (candidate == nullptr) {
                    break;
                }
                if (candidate->device_type == kHwDeviceType &&
                    (candidate->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX) != 0) {
                    hardwareConfig = candidate;
                    break;
                }
            }
#if defined(Q_OS_LINUX)
            // rkmpp 的 DRM_PRIME 候选允许解码器内部自建设备（METHOD_INTERNAL），同样可启用硬解。
            if (hardwareConfig == nullptr) {
                for (int index = 0;; ++index) {
                    const AVCodecHWConfig* candidate = avcodec_get_hw_config(videoCodec, index);
                    if (candidate == nullptr) {
                        break;
                    }
                    if (candidate->pix_fmt == AV_PIX_FMT_DRM_PRIME) {
                        hardwareConfig = candidate;
                        break;
                    }
                }
            }
#endif
            if (hardwareConfig != nullptr) {
                // rkmpp 的 DRM_PRIME 候选即使声明 HW_DEVICE_CTX，也不接受通用 DRM 设备：
                // 传入后会报 "Invalid setup for format drm_prime: does not match the type
                // of the provided device context" 并退回拷贝路径。这类候选一律交给
                // 解码器内部自建 DRM/MPP 设备。
                const bool isDrmPrime = hardwareConfig->pix_fmt == AV_PIX_FMT_DRM_PRIME;
                const bool needsDevice =
                    !isDrmPrime &&
                    (hardwareConfig->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX) != 0;
                AVBufferRef* device = nullptr;
#if defined(Q_OS_LINUX)
                // 先按默认渲染节点创建，失败再显式尝试 renderD128。
                if (needsDevice &&
                    av_hwdevice_ctx_create(&device, kHwDeviceType, nullptr, nullptr, 0) < 0
                    && av_hwdevice_ctx_create(&device, kHwDeviceType, "/dev/dri/renderD128",
                                              nullptr, 0) < 0) {
                    device = nullptr;
                    spInfo(QStringLiteral("Media"),
                           QStringLiteral("%1: 无法打开 DRM 渲染节点，改用解码器内部设备")
                               .arg(source.displayName),
                           m_playerId);
                }
                m_hwDevice = device;
                m_hwPixelFormat = int(hardwareConfig->pix_fmt);
                if (device != nullptr)
                    m_videoCodec->hw_device_ctx = av_buffer_ref(device);
                m_videoCodec->opaque = this;
                m_videoCodec->get_format = &FFmpegDecoder::getFormatCallback;
#else
                if (needsDevice &&
                    av_hwdevice_ctx_create(&device, kHwDeviceType, nullptr, nullptr, 0) >= 0) {
                    m_hwDevice = device;
                    m_hwPixelFormat = int(hardwareConfig->pix_fmt);
                    m_videoCodec->hw_device_ctx = av_buffer_ref(device);
                    m_videoCodec->opaque = this;
                    m_videoCodec->get_format = &FFmpegDecoder::getFormatCallback;
                }
#endif
            }
        }
        if (m_hwPixelFormat < 0) {
            // 软解回退：启用多线程帧解码。FFmpeg 默认单线程，4K/高码率素材会低于实时帧率。
            m_videoCodec->thread_count = std::max(1, std::min(8, av_cpu_count()));
            m_videoCodec->thread_type = FF_THREAD_FRAME;
        }
        if (avcodec_open2(m_videoCodec, videoCodec, nullptr) < 0) {
            // 硬件解码不可用时回退软件解码，保证素材仍可播放。
            if (m_hwPixelFormat >= 0) {
                spWarn(QStringLiteral("Media"),
                       QStringLiteral("%1: 硬件解码初始化失败，回退软件解码")
                           .arg(source.displayName),
                       m_playerId);
                if (m_hwDevice != nullptr)
                    av_buffer_unref(reinterpret_cast<AVBufferRef**>(&m_hwDevice));
                m_hwDevice = nullptr;
                m_hwPixelFormat = -1;
                avcodec_free_context(&m_videoCodec);
                m_videoCodec = avcodec_alloc_context3(softwareVideoCodec);
                if (!m_videoCodec
                    || avcodec_parameters_to_context(m_videoCodec, videoStream->codecpar) < 0) {
                    if (error)
                        *error = QStringLiteral("视频解码器初始化失败");
                    releaseResources();
                    return false;
                }
                m_videoCodec->pkt_timebase = m_videoTimeBase;
                m_videoCodec->thread_count = std::max(1, std::min(8, av_cpu_count()));
                m_videoCodec->thread_type = FF_THREAD_FRAME;
                if (avcodec_open2(m_videoCodec, softwareVideoCodec, nullptr) < 0) {
                    if (error)
                        *error = QStringLiteral("视频解码器初始化失败");
                    releaseResources();
                    return false;
                }
                spInfo(QStringLiteral("Media"),
                       QStringLiteral("%1: 软件解码线程数 %2")
                           .arg(source.displayName)
                           .arg(m_videoCodec->thread_count),
                       m_playerId);
            } else {
                if (error)
                    *error = QStringLiteral("视频解码器初始化失败");
                releaseResources();
                return false;
            }
        } else if (m_hwPixelFormat >= 0) {
            spInfo(QStringLiteral("Media"),
                   QStringLiteral("%1: 已启用 %2 硬件解码（%3x%4%5）")
                       .arg(source.displayName)
                       .arg(QString::fromLatin1(kHwDeviceName))
                       .arg(videoStream->codecpar->width)
                       .arg(videoStream->codecpar->height)
                       .arg(m_hwDevice == nullptr ? QStringLiteral("，内部设备") : QString()),
                   m_playerId);
        }
    }

    if (m_audioStream >= 0 && audioCodec) {
        const AVStream* audioStream = m_format->streams[m_audioStream];
        m_audioTimeBase = audioStream->time_base;
        m_audioCodec = avcodec_alloc_context3(audioCodec);
        if (!m_audioCodec
            || avcodec_parameters_to_context(m_audioCodec, audioStream->codecpar) < 0
            || avcodec_open2(m_audioCodec, audioCodec, nullptr) < 0) {
            spWarn(QStringLiteral("Media"),
                   QStringLiteral("%1: 音频解码器初始化失败，按无音频播放")
                       .arg(source.displayName),
                   m_playerId);
            avcodec_free_context(&m_audioCodec);
            m_audioStream = -1;
        } else {
            m_audioCodec->pkt_timebase = m_audioTimeBase;
        }
    }

    if (m_format->duration != AV_NOPTS_VALUE && m_format->duration > 0)
        m_duration = double(m_format->duration) / AV_TIME_BASE;

    // 快照视频关键帧表：av_seek_frame 总是落在目标之前的关键帧，
    // 起播/加入需要知道“目标之后最近的关键帧”才能避免回到上一个关键帧重解码。
    m_keyframesUs.clear();
    if (m_videoStream >= 0) {
        AVStream* keyStream = m_format->streams[m_videoStream];
        const int entries = avformat_index_get_entries_count(keyStream);
        for (int index = 0; index < entries; ++index) {
            const AVIndexEntry* entry = avformat_index_get_entry(keyStream, index);
            if (entry == nullptr || (entry->flags & AVINDEX_KEYFRAME) == 0) {
                continue;
            }
            m_keyframesUs.push_back(
                av_rescale_q(entry->timestamp, keyStream->time_base, AV_TIME_BASE_Q));
        }
    }

    if (!m_deviceInput && m_startPosition.load() > 0.0) {
        const int64_t timestamp = int64_t(m_startPosition.load() * AV_TIME_BASE);
        ret = av_seek_frame(m_format, -1, timestamp, AVSEEK_FLAG_BACKWARD);
        if (ret < 0) {
            spWarn(QStringLiteral("Media"),
                   QStringLiteral("定位失败(%1)，从起始位置播放")
                       .arg(ffError(ret)),
                   m_playerId);
        }
    }

    spInfo(QStringLiteral("Media"),
           QStringLiteral("已打开: %1 (%2, %3, 音频:%4)")
               .arg(source.displayName)
               .arg(m_deviceInput ? QStringLiteral("采集设备")
                                  : MediaSource::isUrl(source.path) ? QStringLiteral("网络流")
                                                                    : QStringLiteral("文件"))
               .arg(m_videoStream >= 0
                        ? QStringLiteral("%1x%2").arg(m_videoSize.width()).arg(m_videoSize.height())
                        : QStringLiteral("纯音频"))
               .arg(m_audioStream >= 0 ? QStringLiteral("是") : QStringLiteral("否")),
           m_playerId);
    return true;
}

void FFmpegDecoder::close()
{
    stop();
    releaseResources();
}

void FFmpegDecoder::releaseResources()
{
    if (m_sws) {
        sws_freeContext(m_sws);
        m_sws = nullptr;
    }
    m_swsWidth = 0;
    m_swsHeight = 0;
    m_swsFormat = -1;

    if (m_swr) {
        swr_free(&m_swr);
        m_swr = nullptr;
    }

    if (m_videoCodec)
        avcodec_free_context(&m_videoCodec);
    if (m_audioCodec)
        avcodec_free_context(&m_audioCodec);

    if (m_format)
        avformat_close_input(&m_format);

    if (m_swFrame)
        av_frame_free(&m_swFrame);
    if (m_hwDevice != nullptr) {
        av_buffer_unref(reinterpret_cast<AVBufferRef**>(&m_hwDevice));
    }
    m_hwPixelFormat = -1;

    m_videoStream = -1;
    m_audioStream = -1;
    m_duration = -1.0;
    m_videoSize = QSize();
    m_keyframesUs.clear();
    resetFrameIndex();
    m_source = MediaSource();
}

void FFmpegDecoder::resetFrameIndex()
{
    std::lock_guard<std::mutex> lock(m_frameIndexMutex);
    std::vector<FrameEntry>().swap(m_frameIndex);
    m_frameIndexBuilt = false;
    m_frameIndexUnsupported = false;
    m_frameIndexKeyframes = 0;
    m_frameIndexBuildMs = 0;
    m_currentFramePtsUs.store(-1);
}

bool FFmpegDecoder::ensureFrameIndexLocked() const
{
    if (m_frameIndexBuilt)
        return !m_frameIndex.empty();
    if (m_frameIndexUnsupported)
        return false;
    // 采集设备与网络流没有稳定可预读的文件偏移，明确不建索引。
    if (m_deviceInput || m_videoStream < 0 || !m_source.isValid()
        || MediaSource::isUrl(m_source.path)) {
        m_frameIndexUnsupported = true;
        return false;
    }

    const auto begin = std::chrono::steady_clock::now();
    AVFormatContext* context = nullptr;
    if (avformat_open_input(&context, m_source.path.toUtf8().constData(), nullptr, nullptr) < 0) {
        m_frameIndexUnsupported = true;
        return false;
    }

    std::vector<FrameEntry> entries;
    bool complete = false;
    int videoStream = -1;
    if (avformat_find_stream_info(context, nullptr) >= 0) {
        videoStream = av_find_best_stream(context, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    }

    if (videoStream >= 0) {
        const AVStream* stream = context->streams[videoStream];
        // 少数容器不给 pts/dts：按帧间隔递推，保证帧号数量与实际出帧一致。
        const double intervalUs = (m_frameInterval > 0.0 ? m_frameInterval : 0.033) * 1e6;
        std::int64_t lastPtsUs = -1;
        AVPacket* packet = av_packet_alloc();
        while (packet != nullptr && !m_stop.load()) {
            const int readRet = av_read_frame(context, packet);
            if (readRet < 0) {
                complete = (readRet == AVERROR_EOF);
                break;
            }
            if (packet->stream_index == videoStream) {
                const std::int64_t timestamp =
                    packet->pts != AV_NOPTS_VALUE ? packet->pts : packet->dts;
                FrameEntry entry;
                if (timestamp != AV_NOPTS_VALUE) {
                    entry.ptsUs =
                        av_rescale_q(timestamp, stream->time_base, AV_TIME_BASE_Q);
                } else {
                    entry.ptsUs = lastPtsUs < 0
                                      ? 0
                                      : lastPtsUs + std::int64_t(intervalUs);
                }
                entry.keyframe = (packet->flags & AV_PKT_FLAG_KEY) != 0;
                entries.push_back(entry);
                lastPtsUs = entry.ptsUs;
            }
            av_packet_unref(packet);
        }
        if (packet != nullptr)
            av_packet_free(&packet);
    }
    avformat_close_input(&context);

    m_frameIndexBuildMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - begin)
                              .count();
    // 只接受完整走完一遍的索引：被停止打断时丢弃半成品且不缓存，下次需要时重建。
    if (!complete) {
        if (!m_stop.load())
            m_frameIndexUnsupported = true;
        return false;
    }
    if (entries.empty()) {
        m_frameIndexUnsupported = true;
        return false;
    }

    // 解码输出按显示顺序，带 B 帧时包顺序是编码顺序：按 PTS 升序重排后下标才是帧号。
    std::stable_sort(entries.begin(), entries.end(),
                     [](const FrameEntry& a, const FrameEntry& b) {
                         return a.ptsUs < b.ptsUs;
                     });
    m_frameIndexKeyframes = 0;
    for (const FrameEntry& entry : entries) {
        if (entry.keyframe)
            ++m_frameIndexKeyframes;
    }
    m_frameIndex = std::move(entries);
    m_frameIndexBuilt = true;

    const qint64 bytes = qint64(m_frameIndex.capacity() * sizeof(FrameEntry));
    spInfo(QStringLiteral("Media"),
           QStringLiteral("帧索引已建立: %1 帧（关键帧 %2），内存 %3 KB，每帧 %4 B，耗时 %5 ms")
               .arg(qint64(m_frameIndex.size()))
               .arg(m_frameIndexKeyframes)
               .arg(bytes / 1024)
               .arg(qint64(sizeof(FrameEntry)))
               .arg(m_frameIndexBuildMs),
           m_playerId);
    return true;
}

std::int64_t FFmpegDecoder::frameCount() const
{
    std::lock_guard<std::mutex> lock(m_frameIndexMutex);
    if (!ensureFrameIndexLocked())
        return -1;
    return std::int64_t(m_frameIndex.size());
}

std::int64_t FFmpegDecoder::currentFrameIndex() const
{
    const std::int64_t ptsUs = m_currentFramePtsUs.load();
    if (ptsUs < 0)
        return -1;

    std::lock_guard<std::mutex> lock(m_frameIndexMutex);
    if (!ensureFrameIndexLocked())
        return -1;
    const auto it = std::lower_bound(m_frameIndex.begin(), m_frameIndex.end(), ptsUs,
                                     [](const FrameEntry& entry, std::int64_t value) {
                                         return entry.ptsUs < value;
                                     });
    if (it == m_frameIndex.end())
        return std::int64_t(m_frameIndex.size()) - 1;
    std::int64_t index = it - m_frameIndex.begin();
    // 取最近帧：解码时间戳与包 PTS 可能有 1µs 级换算差。
    if (index > 0) {
        const std::int64_t previous = m_frameIndex[size_t(index - 1)].ptsUs;
        if (ptsUs - previous <= it->ptsUs - ptsUs)
            --index;
    }
    return index;
}

bool FFmpegDecoder::framePtsUsAt(std::int64_t frameIndex, std::int64_t* ptsUs) const
{
    std::lock_guard<std::mutex> lock(m_frameIndexMutex);
    if (!ensureFrameIndexLocked() || m_frameIndex.empty())
        return false;
    if (frameIndex < 0)
        frameIndex = 0;
    else if (frameIndex >= std::int64_t(m_frameIndex.size()))
        frameIndex = std::int64_t(m_frameIndex.size()) - 1;
    if (ptsUs != nullptr)
        *ptsUs = m_frameIndex[size_t(frameIndex)].ptsUs;
    return true;
}

bool FFmpegDecoder::framePtsSeconds(std::int64_t frameIndex, double* seconds) const
{
    std::int64_t ptsUs = 0;
    if (!framePtsUsAt(frameIndex, &ptsUs))
        return false;
    if (seconds != nullptr)
        *seconds = double(ptsUs) / 1000000.0;
    return true;
}

std::int64_t FFmpegDecoder::frameIndexAtPts(double seconds) const
{
    if (seconds < 0.0)
        return -1;
    const std::int64_t ptsUs = std::llround(seconds * 1e6);

    std::lock_guard<std::mutex> lock(m_frameIndexMutex);
    if (!ensureFrameIndexLocked() || m_frameIndex.empty())
        return -1;
    const auto it = std::lower_bound(m_frameIndex.begin(), m_frameIndex.end(), ptsUs,
                                     [](const FrameEntry& entry, std::int64_t value) {
                                         return entry.ptsUs < value;
                                     });
    if (it == m_frameIndex.end())
        return std::int64_t(m_frameIndex.size()) - 1;
    std::int64_t index = it - m_frameIndex.begin();
    // 取最近帧：呈现 PTS 与包 PTS 可能有微秒级换算差。
    if (index > 0) {
        const std::int64_t previous = m_frameIndex[size_t(index - 1)].ptsUs;
        if (ptsUs - previous <= it->ptsUs - ptsUs)
            --index;
    }
    return index;
}

bool FFmpegDecoder::supportsFrameStepping() const
{
    // 采集设备/网络流没有稳定可预读的文件偏移，无法建立全帧索引。
    return m_format != nullptr && m_videoStream >= 0 && !m_deviceInput
        && m_source.isValid() && !MediaSource::isUrl(m_source.path);
}

bool FFmpegDecoder::stepToFrame(std::int64_t frameIndex)
{
    if (!supportsFrameStepping())
        return false;
    std::int64_t ptsUs = 0;
    if (!framePtsUsAt(frameIndex, &ptsUs))
        return false;

    const double target = double(ptsUs) / 1000000.0;
    // 进入单步模式并直接下发“按帧精确定位”请求：目标帧之前的关键帧回退由
    // av_seek_frame 完成，目标帧之前的画面由 m_dropUntil 丢弃，首个回调帧即目标帧。
    m_stepMode.store(true);
    m_seekTarget.store(target);
    m_seekExact.store(true);
    m_seekSettling.store(false);
    m_seekPending.store(true);
    m_stepFrameEmitted.store(false);
    {
        std::lock_guard<std::mutex> lock(m_stepMutex);
        m_stepPump.fetch_add(1);
    }
    m_stepCv.notify_all();
    return true;
}

bool FFmpegDecoder::stepFrameForward()
{
    if (!supportsFrameStepping())
        return false;
    // 已处于单步模式：直接解下一帧（前进不需要 seek，成本最低）。
    if (m_stepMode.load()) {
        m_stepFrameEmitted.store(false);
        {
            std::lock_guard<std::mutex> lock(m_stepMutex);
            m_stepPump.fetch_add(1);
        }
        m_stepCv.notify_all();
        return true;
    }
    const std::int64_t current = currentFrameIndex();
    const std::int64_t total = frameCount();
    if (current < 0 || total <= 0 || current + 1 >= total)
        return false;
    return stepToFrame(current + 1);
}

bool FFmpegDecoder::stepFrameBackward()
{
    const std::int64_t current = currentFrameIndex();
    if (current <= 0)
        return false;
    return stepToFrame(current - 1);
}

void FFmpegDecoder::setFrameStepping(bool enabled)
{
    if (enabled) {
        m_stepMode.store(true);
    } else {
        m_stepMode.store(false);
        m_stepPump.store(0);
        m_stepFrameEmitted.store(false);
    }
    m_stepCv.notify_all();
}

bool FFmpegDecoder::seek(const syncplayer::player::SeekRequest& request)
{
    using syncplayer::player::SeekMode;
    if (!m_format || m_deviceInput)
        return false;

    switch (request.mode) {
    case SeekMode::FrameIndex: {
        std::int64_t ptsUs = 0;
        if (!framePtsUsAt(request.frameIndex, &ptsUs))
            return false;
        const double targetSeconds = double(ptsUs) / 1000000.0;
        // 按帧号定位 = 关键帧回退 + 精确丢帧：目标帧之前的关键帧由容器负责定位，
        // 目标帧之前的画面在解码层按 PTS 丢弃，首个回调帧即目标帧。
        requestSeek(targetSeconds, true);
        spInfo(QStringLiteral("Media"),
               QStringLiteral("帧索引定位: 帧 %1 → %2 秒").arg(request.frameIndex).arg(targetSeconds, 0, 'f', 3),
               m_playerId);
        return true;
    }
    case SeekMode::PtsExact:
        requestSeek(request.ptsSeconds, true);
        return true;
    case SeekMode::Keyframe:
        requestSeek(request.ptsSeconds, false);
        return true;
    }
    return false;
}

FFmpegDecoder::FrameIndexStats FFmpegDecoder::frameIndexStats() const
{
    std::lock_guard<std::mutex> lock(m_frameIndexMutex);
    FrameIndexStats stats;
    stats.supported = !m_frameIndexUnsupported;
    stats.built = m_frameIndexBuilt;
    stats.frames = qint64(m_frameIndex.size());
    stats.keyframes = m_frameIndexKeyframes;
    stats.bytes = qint64(m_frameIndex.capacity() * sizeof(FrameEntry));
    stats.buildMs = m_frameIndexBuildMs;
    return stats;
}

std::int64_t FFmpegDecoder::nextKeyframeUs(std::int64_t targetUs) const
{
    if (m_keyframesUs.empty()) {
        return -1;
    }
    const auto it = std::lower_bound(m_keyframesUs.begin(), m_keyframesUs.end(), targetUs);
    if (it == m_keyframesUs.end()) {
        return -1;
    }
    return *it;
}

void FFmpegDecoder::setAudioTarget(int sampleRate, int channels)
{
    m_targetRate = qMax(8000, sampleRate);
    m_targetChannels = qMax(1, channels);
}

void FFmpegDecoder::setStartPosition(double seconds)
{
    m_startPosition.store(qMax(0.0, seconds));
}

void FFmpegDecoder::requestSeek(double seconds, bool exact)
{
    if (!m_format || m_deviceInput)
        return;
    m_seekTarget.store(qMax(0.0, seconds));
    m_seekExact.store(exact);
    // 追帧期间只更新目标：解码线程追平后会检查目标是否变化并自动补一次定位，
    // 频繁 flush 会让 10 秒关键帧间隔的素材一直停在追帧状态
    if (!m_seekSettling.load())
        m_seekPending.store(true);
}

void FFmpegDecoder::setCallbacks(VideoCallback video, AudioCallback audio,
                                 FinishCallback finished, ErrorCallback error)
{
    m_videoCallback = std::move(video);
    m_audioCallback = std::move(audio);
    m_finishCallback = std::move(finished);
    m_errorCallback = std::move(error);
}

bool FFmpegDecoder::start()
{
    if (!m_format || m_running.load())
        return false;

    // 上一次解码线程已结束时必须先回收，否则 std::thread 赋值会触发 terminate
    if (m_thread.joinable())
        m_thread.join();

    if (!ensureSwr()) {
        if (m_errorCallback)
            m_errorCallback(QStringLiteral("音频重采样器初始化失败"));
        return false;
    }

    m_stop.store(false);
    m_stepMode.store(false);
    m_stepPump.store(0);
    m_stepFrameEmitted.store(false);
    m_wallStart = std::chrono::steady_clock::now();
    const double startPos = m_startPosition.load();
    m_nextAudioPts = startPos;
    m_nextVideoPts = startPos;
    // 冷重开（冻结自愈/整文件重开）时，open() 阶段的 av_seek_frame 可能被
    // find_stream_info 之后的初始化状态覆盖，导致实际从 0 解码，而主时钟仍在原位置：
    // 追帧永远追不上并周期性再次自愈。这里在解码线程首次读取前，用与热定位
    // 完全相同的路径再定位一次，保证起播点一定生效。
    if (!m_deviceInput && startPos > 0.02) {
        m_seekTarget.store(startPos);
        m_seekExact.store(false);
        m_seekSettling.store(false);
        m_activeSeekTarget.store(-1.0);
        m_dropUntil.store(-1.0);
        m_seekPending.store(true);
    } else {
        m_seekPending.store(false);
        m_seekSettling.store(false);
    }
    m_running.store(true);
    m_thread = std::thread(&FFmpegDecoder::run, this);
    return true;
}

void FFmpegDecoder::stop()
{
    m_stop.store(true);
    m_seekPending.store(false);
    m_seekSettling.store(false);
    // 单步等待中的解码线程必须被唤醒，否则 close()/停止会卡在 join。
    m_stepMode.store(false);
    m_stepPump.store(0);
    m_stepCv.notify_all();
    if (m_thread.joinable() && m_thread.get_id() != std::this_thread::get_id()) {
        const auto begin = std::chrono::steady_clock::now();
        m_thread.join();
        const qint64 ms = qint64(std::chrono::duration<double, std::milli>(
                                     std::chrono::steady_clock::now() - begin)
                                     .count());
        // 正常远小于 50ms；异常时留证，便于定位“退出卡住”这类现场问题
        if (ms >= 200)
            spWarn(QStringLiteral("Media"),
                   QStringLiteral("解码线程 join 耗时 %1 ms（疑似阻塞）").arg(ms), m_playerId);
    }
    m_running.store(false);
}

void FFmpegDecoder::run()
{
    try {
        decodeLoop();
    } catch (const std::exception& ex) {
        if (!m_stop.load() && m_errorCallback)
            m_errorCallback(QStringLiteral("解码线程异常: %1").arg(QString::fromUtf8(ex.what())));
    } catch (...) {
        if (!m_stop.load() && m_errorCallback)
            m_errorCallback(QStringLiteral("解码线程发生未知异常"));
    }
    m_running.store(false);
}

void FFmpegDecoder::decodeLoop()
{
    AVPacket* packet = av_packet_alloc();
    if (!packet) {
        if (m_errorCallback)
            m_errorCallback(QStringLiteral("无法分配 AVPacket"));
        return;
    }

    while (!m_stop.load()) {
        // ---- 单步模式（P2）：每次只解出一帧，其余时间阻塞等待下一次请求 ----
        if (m_stepMode.load()) {
            {
                std::unique_lock<std::mutex> lock(m_stepMutex);
                m_stepCv.wait(lock, [this] {
                    return m_stop.load() || !m_stepMode.load() || m_stepPump.load() > 0;
                });
                if (m_stop.load())
                    break;
                if (m_stepMode.load() && m_stepPump.load() > 0)
                    m_stepPump.fetch_sub(1);
            }
            if (!m_stepMode.load())
                continue;

            // 定位（后退/首次对齐）：与普通热定位一致，只是不回到循环顶部。
            if (m_seekPending.exchange(false)) {
                const double target = m_seekTarget.load();
                m_activeSeekTarget.store(target);
                m_seekSettling.store(true);
                m_dropUntil.store(m_seekExact.load() ? target : -1.0);
                const int64_t timestamp = int64_t(target * AV_TIME_BASE);
                const int seekRet =
                    av_seek_frame(m_format, -1, timestamp, AVSEEK_FLAG_BACKWARD);
                if (seekRet < 0) {
                    spWarn(QStringLiteral("Media"),
                           QStringLiteral("单步定位失败(%1)").arg(ffError(seekRet)),
                           m_playerId);
                } else if (m_videoCodec || m_audioCodec) {
                    if (m_videoCodec)
                        avcodec_flush_buffers(m_videoCodec);
                    if (m_audioCodec)
                        avcodec_flush_buffers(m_audioCodec);
                    m_nextVideoPts = target;
                    m_nextAudioPts = target;
                }
                av_packet_unref(packet);
            }

            // 解出恰好一帧后回到顶部阻塞。单步期间音频包直接丢弃，不喂音频。
            m_stepFrameEmitted.store(false);
            while (!m_stop.load() && m_stepMode.load()) {
                const int ret = av_read_frame(m_format, packet);
                if (ret == AVERROR_EOF || ret == AVERROR_EXIT) {
                    flushCodecs();
                    m_seekSettling.store(false);
                    m_seekPending.store(false);
                    break;
                }
                if (ret < 0) {
                    if (!m_stop.load() && m_errorCallback)
                        m_errorCallback(QStringLiteral("读取数据失败: %1").arg(ffError(ret)));
                    break;
                }
                if (packet->stream_index == m_videoStream) {
                    int rc = avcodec_send_packet(m_videoCodec, packet);
                    if (rc == AVERROR(EAGAIN)) {
                        receiveVideoFrames();
                        rc = avcodec_send_packet(m_videoCodec, packet);
                    }
                    if (rc >= 0)
                        receiveVideoFrames();
                }
                av_packet_unref(packet);
                if (m_stepFrameEmitted.exchange(false))
                    break;
            }
            continue;
        }

        // 热定位：不重建容器，就地跳到目标点并清空解码器缓冲
        if (m_seekPending.exchange(false)) {
            const double target = m_seekTarget.load();
            m_activeSeekTarget.store(target);
            m_seekSettling.store(true);
            // 精确模式：定位后由解码层逐帧丢弃目标点之前的画面。
            m_dropUntil.store(m_seekExact.load() ? target : -1.0);
            const int64_t timestamp = int64_t(target * AV_TIME_BASE);
            const int seekRet =
                av_seek_frame(m_format, -1, timestamp, AVSEEK_FLAG_BACKWARD);
            if (seekRet < 0) {
                spWarn(QStringLiteral("Media"),
                       QStringLiteral("定位失败(%1)，继续原位置解码").arg(ffError(seekRet)),
                       m_playerId);
            } else if (m_videoCodec || m_audioCodec) {
                if (m_videoCodec)
                    avcodec_flush_buffers(m_videoCodec);
                if (m_audioCodec)
                    avcodec_flush_buffers(m_audioCodec);
                m_nextVideoPts = target;
                m_nextAudioPts = target;
            }
            av_packet_unref(packet);
            continue;
        }

        const int ret = av_read_frame(m_format, packet);
        if (ret == AVERROR_EOF || ret == AVERROR_EXIT) {
            flushCodecs();
            av_packet_free(&packet);
            // 定位到末尾附近时可能先到 EOF：结束追帧，避免后续定位被永久忽略
            m_seekSettling.store(false);
            m_seekPending.store(false);
            if (!m_stop.load() && m_finishCallback)
                m_finishCallback();
            return;
        }
        if (ret < 0) {
            av_packet_free(&packet);
            if (!m_stop.load() && m_errorCallback)
                m_errorCallback(QStringLiteral("读取数据失败: %1").arg(ffError(ret)));
            return;
        }

        if (packet->stream_index == m_videoStream) {
            int rc = avcodec_send_packet(m_videoCodec, packet);
            if (rc == AVERROR(EAGAIN)) {
                receiveVideoFrames();
                rc = avcodec_send_packet(m_videoCodec, packet);
            }
            if (rc >= 0)
                receiveVideoFrames();
        } else if (packet->stream_index == m_audioStream) {
            int rc = avcodec_send_packet(m_audioCodec, packet);
            if (rc == AVERROR(EAGAIN)) {
                receiveAudioFrames();
                rc = avcodec_send_packet(m_audioCodec, packet);
            }
            if (rc >= 0)
                receiveAudioFrames();
        }

        av_packet_unref(packet);
    }

    av_packet_free(&packet);
}

void FFmpegDecoder::receiveVideoFrames()
{
    AVFrame* frame = av_frame_alloc();
    if (!frame)
        return;

    while (!m_stop.load() && avcodec_receive_frame(m_videoCodec, frame) == 0) {
        emitVideoFrame(frame);
        av_frame_unref(frame);
        // 单步模式：本轮已回调出目标帧后立即停，剩余帧留待下一次请求。
        if (m_stepMode.load() && m_stepFrameEmitted.load())
            break;
    }
    av_frame_free(&frame);
}

void FFmpegDecoder::receiveAudioFrames()
{
    if (!m_audioCodec || !m_swr)
        return;

    AVFrame* frame = av_frame_alloc();
    if (!frame)
        return;

    while (!m_stop.load() && avcodec_receive_frame(m_audioCodec, frame) == 0) {
        emitAudioFrame(frame);
        av_frame_unref(frame);
    }
    av_frame_free(&frame);
}

void FFmpegDecoder::flushCodecs()
{
    if (m_videoCodec) {
        avcodec_send_packet(m_videoCodec, nullptr);
        receiveVideoFrames();
    }
    if (m_audioCodec && m_swr) {
        avcodec_send_packet(m_audioCodec, nullptr);
        receiveAudioFrames();
    }
}

bool FFmpegDecoder::ensureSws(int width, int height, int pixelFormat)
{
    // 输出尺寸：默认与源一致；显示区更小时等比缩到显示框内（只缩小不放大）。
    // 缩放放在解码线程的 sws_scale 里做，避免把 4K 原图交给 UI 线程每帧再缩一次。
    int outputWidth = width;
    int outputHeight = height;
    const int boxWidth = m_outputBoxWidth.load();
    const int boxHeight = m_outputBoxHeight.load();
    if (boxWidth > 0 && boxHeight > 0 && (width > boxWidth || height > boxHeight)) {
        const double scale = std::min(double(boxWidth) / double(width),
                                      double(boxHeight) / double(height));
        // 宽高取偶数：部分缩放/贴图实现对奇数尺寸会走慢路径
        outputWidth = std::max(2, int(width * scale) & ~1);
        outputHeight = std::max(2, int(height * scale) & ~1);
    }

    if (m_sws && width == m_swsWidth && height == m_swsHeight &&
        pixelFormat == m_swsFormat && outputWidth == m_swsOutWidth &&
        outputHeight == m_swsOutHeight)
        return true;

    if (m_sws)
        sws_freeContext(m_sws);

    // SWS_BILINEAR + CPU 自动选择 SIMD 实现；输出直接写进每帧新建的 QImage。
    // 与 QImage::Format_RGBX8888 对齐（4 字节/像素），渲染端可直接绘制/上传纹理
    m_sws = sws_getContext(width, height, static_cast<AVPixelFormat>(pixelFormat),
                           outputWidth, outputHeight, AV_PIX_FMT_RGB0,
                           SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (!m_sws) {
        spError(QStringLiteral("Media"), QStringLiteral("SwsContext 创建失败"), m_playerId);
        return false;
    }

    m_swsWidth = width;
    m_swsHeight = height;
    m_swsFormat = pixelFormat;
    m_swsOutWidth = outputWidth;
    m_swsOutHeight = outputHeight;
    if (outputWidth != width || outputHeight != height) {
        spDebug(QStringLiteral("Media"),
                QStringLiteral("%1 输出缩放到 %2x%3（源 %4x%5）")
                    .arg(m_playerId)
                    .arg(outputWidth)
                    .arg(outputHeight)
                    .arg(width)
                    .arg(height),
                m_playerId);
    }
    return true;
}

void FFmpegDecoder::setOutputBox(const QSize& size)
{
    m_outputBoxWidth.store(size.width() > 0 ? size.width() : 0);
    m_outputBoxHeight.store(size.height() > 0 ? size.height() : 0);
}

FFmpegDecoder::ConvertStats FFmpegDecoder::takeConvertStats()
{
    ConvertStats stats;
    stats.frames = m_convertFrames.exchange(0);
    stats.totalUs = m_convertTotalUs.exchange(0);
    stats.maxUs = m_convertMaxUs.exchange(0);
    stats.transferTotalUs = m_transferTotalUs.exchange(0);
    stats.transferMaxUs = m_transferMaxUs.exchange(0);
    stats.gpu = m_lastGpuMode.load();
    stats.output = QSize(m_lastOutputWidth.load(), m_lastOutputHeight.load());
    stats.source = QSize(m_lastSourceWidth.load(), m_lastSourceHeight.load());
    return stats;
}

QImage FFmpegDecoder::sourceFrameToImage(const std::shared_ptr<void>& sourceFrame)
{
    if (sourceFrame == nullptr)
        return QImage();
    const AVFrame* frame = static_cast<const AVFrame*>(sourceFrame.get());
    // 零拷贝直送时源帧是 DRM_PRIME：快照需要先回读到系统内存（不常发生）。
    AVFrame* transferred = nullptr;
    if (frame->format == AV_PIX_FMT_DRM_PRIME) {
        transferred = av_frame_alloc();
        if (transferred == nullptr)
            return QImage();
        if (av_hwframe_transfer_data(transferred, frame, 0) < 0) {
            av_frame_free(&transferred);
            return QImage();
        }
        frame = transferred;
    }
    if (frame->width <= 0 || frame->height <= 0) {
        av_frame_free(&transferred);
        return QImage();
    }

    const auto start = std::chrono::steady_clock::now();
    const int width = frame->width;
    const int height = frame->height;
    // 快照不常发生，这里临时建 SwsContext，避免再维护一个只给快照用的上下文
    SwsContext* sws = sws_getContext(width, height,
                                     static_cast<AVPixelFormat>(frame->format),
                                     width, height, AV_PIX_FMT_RGB0,
                                     SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (sws == nullptr) {
        spWarn(QStringLiteral("Media"), QStringLiteral("快照转换器创建失败"));
        av_frame_free(&transferred);
        return QImage();
    }

    QImage image(width, height, QImage::Format_RGBX8888);
    if (image.isNull()) {
        sws_freeContext(sws);
        av_frame_free(&transferred);
        return QImage();
    }
    uint8_t* destination[4] = {reinterpret_cast<uint8_t*>(image.bits()), nullptr, nullptr,
                               nullptr};
    const int destinationLines[4] = {image.bytesPerLine(), 0, 0, 0};
    sws_scale(sws, frame->data, frame->linesize, 0, height, destination, destinationLines);
    sws_freeContext(sws);
    av_frame_free(&transferred);

    const qint64 costMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - start)
                              .count();
    spDebug(QStringLiteral("Media"),
            QStringLiteral("快照按源尺寸出图 %1x%2（耗时 %3 ms）")
                .arg(width)
                .arg(height)
                .arg(costMs));
    return image;
}

bool FFmpegDecoder::ensureSwr()
{
    if (!m_audioCodec)
        return true;
    if (m_swr)
        return true;

    AVChannelLayout inputLayout = m_audioCodec->ch_layout;
    if (inputLayout.nb_channels <= 0)
        av_channel_layout_default(&inputLayout, 2);

    AVChannelLayout outputLayout;
    av_channel_layout_default(&outputLayout, m_targetChannels);

    const int ret = swr_alloc_set_opts2(&m_swr,
                                        &outputLayout, AV_SAMPLE_FMT_S16, m_targetRate,
                                        &inputLayout, m_audioCodec->sample_fmt,
                                        m_audioCodec->sample_rate,
                                        0, nullptr);
    if (ret < 0 || !m_swr || swr_init(m_swr) < 0) {
        spError(QStringLiteral("Media"),
                QStringLiteral("重采样初始化失败: %1").arg(ffError(ret)),
                m_playerId);
        if (m_swr)
            swr_free(&m_swr);
        return false;
    }
    return true;
}

void FFmpegDecoder::emitVideoFrame(const AVFrame* frame)
{
    // 定位请求已发出、解码线程尚未执行：此刻产出的帧仍属于定位前的位置。
    // 直接丢弃，避免旧位置帧进入呈现队列（快退时其 PTS 比新时钟靠后，会卡住队首）。
    if (m_seekPending.load())
        return;

    const auto frameStart = std::chrono::steady_clock::now();
    qint64 transferUs = 0;
    // Linux 零拷贝：DRM_PRIME(NV12) 在 GPU 直绘开启时不再回读，直接把 AVFrame
    // 引用随帧交给渲染器导入 EGLImage；非 NV12 布局继续走原转换路径。
    bool directDmabuf = false;
#if defined(Q_OS_LINUX)
    directDmabuf = m_gpuOutputEnabled.load() && drmPrimeIsNv12(frame);
#endif
    // 硬件帧先转系统内存：这一步（GPU→CPU 回读）单独计时，便于定位 4K 成本构成。
    if (!directDmabuf && m_hwPixelFormat >= 0 && int(frame->format) == m_hwPixelFormat) {
        if (m_swFrame == nullptr) {
            m_swFrame = av_frame_alloc();
            if (m_swFrame == nullptr) {
                return;
            }
        }
        av_frame_unref(m_swFrame);
        if (av_hwframe_transfer_data(m_swFrame, frame, 0) < 0) {
            return;
        }
        frame = m_swFrame;
        transferUs = std::chrono::duration_cast<std::chrono::microseconds>(
                         std::chrono::steady_clock::now() - frameStart)
                         .count();
    }
    if (frame->width <= 0 || frame->height <= 0)
        return;

    // 快照用：随帧保留源数据（只加引用，不拷贝像素）。
    AVFrame* sourceClone = av_frame_clone(frame);
    std::shared_ptr<void> sourceFrame;
    if (sourceClone != nullptr) {
        sourceFrame = std::shared_ptr<void>(sourceClone, [](void* pointer) {
            AVFrame* cloned = static_cast<AVFrame*>(pointer);
            av_frame_free(&cloned);
        });
    }

    // GPU 直绘：NV12 交给界面线程上传纹理，着色器里做 YUV→RGB，解码线程不再跑 sws。
    // 非 NV12（例如 10bit P010）仍走 CPU 转换，保证兼容。
    const bool gpuMode =
        directDmabuf || (m_gpuOutputEnabled.load() && frame->format == AV_PIX_FMT_NV12);

    const auto convertStart = std::chrono::steady_clock::now();
    QImage image;
    if (!gpuMode) {
        if (!ensureSws(frame->width, frame->height, frame->format))
            return;

        // 每帧独立分配输出缓冲：不再复用同一块缓冲再做 copy()，
        // 4K 单帧 33MB 的整帧拷贝与内存抖动可以省掉（原图在 .copy() 里再复制一遍）。
        image = QImage(m_swsOutWidth, m_swsOutHeight, QImage::Format_RGBX8888);
        if (image.isNull())
            return;
        uint8_t* destination[4] = {reinterpret_cast<uint8_t*>(image.bits()), nullptr, nullptr,
                                   nullptr};
        const int destinationLines[4] = {image.bytesPerLine(), 0, 0, 0};
        sws_scale(m_sws, frame->data, frame->linesize, 0, frame->height,
                  destination, destinationLines);
    }

    // 转换耗时统计（缩放 + 分配 / GPU 模式下为 0）：上层每 2 秒汇总打印
    const qint64 convertUs = gpuMode
        ? 0
        : std::chrono::duration_cast<std::chrono::microseconds>(
              std::chrono::steady_clock::now() - convertStart)
              .count();
    m_convertFrames.fetch_add(1);
    m_convertTotalUs.fetch_add(convertUs);
    qint64 previousMax = m_convertMaxUs.load();
    while (convertUs > previousMax &&
           !m_convertMaxUs.compare_exchange_weak(previousMax, convertUs)) {
    }
    m_transferTotalUs.fetch_add(transferUs);
    previousMax = m_transferMaxUs.load();
    while (transferUs > previousMax &&
           !m_transferMaxUs.compare_exchange_weak(previousMax, transferUs)) {
    }
    m_lastGpuMode.store(gpuMode);
    m_lastSourceWidth.store(frame->width);
    m_lastSourceHeight.store(frame->height);
    m_lastOutputWidth.store(gpuMode ? frame->width : m_swsOutWidth);
    m_lastOutputHeight.store(gpuMode ? frame->height : m_swsOutHeight);

    const double pts = framePts(frame, m_videoTimeBase, m_deviceInput,
                                m_nextVideoPts, wallSeconds());

    VideoFrame output;
    // 交付所有权而非复制像素：QImage 隐式共享，队列/呈现端各自持有一份引用即可。
    output.image = std::move(image);
    output.pts = pts;
    output.duration = m_frameInterval;
    output.sourceFrame = sourceFrame;
    if (gpuMode) {
        output.yuvFrame = sourceFrame;
        output.yuvSize = QSize(frame->width, frame->height);
        output.yuvFullRange = frame->color_range == AVCOL_RANGE_JPEG;
        switch (frame->colorspace) {
        case AVCOL_SPC_BT470BG:
        case AVCOL_SPC_SMPTE170M:
            output.yuvMatrix = 0;
            break;
        case AVCOL_SPC_BT2020_NCL:
        case AVCOL_SPC_BT2020_CL:
            output.yuvMatrix = 2;
            break;
        case AVCOL_SPC_BT709:
            output.yuvMatrix = 1;
            break;
        default:
            // 未标注时按惯例：高清及以上 BT.709，标清 BT.601
            output.yuvMatrix = frame->height >= 720 ? 1 : 0;
            break;
        }
    }
    if (sourceFrame != nullptr) {
        // NV12 约 1.5 字节/像素，10bit 约 2 字节/像素；这里按上限估算队列预算
        output.sourceBytes = qint64(frame->width) * frame->height * 2;
    }
    m_nextVideoPts = pts + m_frameInterval;

    // 精确 seek 的第二阶段：丢弃目标点之前的帧，首个回调帧即目标帧。
    const double dropUntil = m_dropUntil.load();
    if (dropUntil >= 0.0) {
        if (pts < dropUntil - 0.001) {
            return;
        }
        m_dropUntil.store(-1.0);
    }

    // 记录实际输出的帧（被精确 seek 丢弃的帧不更新），供 currentFrameIndex 反查帧号。
    m_currentFramePtsUs.store(std::llround(pts * 1e6));

    // 追到目标点后结束追帧；期间收到的新目标由这里交回解码线程再定位一次
    if (m_seekSettling.load() && pts >= m_activeSeekTarget.load() - 0.03) {
        m_seekSettling.store(false);
        const double latest = m_seekTarget.load();
        const double active = m_activeSeekTarget.load();
        if (latest > active + 0.03 || latest < active - 0.03)
            m_seekPending.store(true);
    }

    if (m_stepMode.load())
        m_stepFrameEmitted.store(true);
    if (m_videoCallback)
        m_videoCallback(output);
}

void FFmpegDecoder::emitAudioFrame(const AVFrame* frame)
{
    if (!m_swr)
        return;

    // 与视频一致：定位请求尚未执行前的音频仍属于旧位置，喂入会与定位后的画面错位。
    if (m_seekPending.load())
        return;

    const int maxOut = swr_get_out_samples(m_swr, frame->nb_samples);
    if (maxOut <= 0)
        return;

    std::vector<uint8_t> buffer(size_t(maxOut) * size_t(m_targetChannels) * 2u);
    uint8_t* destination[1] = {buffer.data()};
    const int converted = swr_convert(m_swr, destination, maxOut,
                                      const_cast<const uint8_t**>(frame->extended_data),
                                      frame->nb_samples);
    if (converted <= 0)
        return;

    buffer.resize(size_t(converted) * size_t(m_targetChannels) * 2u);
    const double duration = double(converted) / double(m_targetRate);
    const double pts = framePts(frame, m_audioTimeBase, m_deviceInput,
                                m_nextAudioPts, wallSeconds());
    m_nextAudioPts = pts + duration;

    // 纯音频素材没有视频帧，追帧结束只能在这里判定
    if (m_seekSettling.load() && pts >= m_activeSeekTarget.load() - 0.03) {
        m_seekSettling.store(false);
        const double latest = m_seekTarget.load();
        const double active = m_activeSeekTarget.load();
        if (latest > active + 0.03 || latest < active - 0.03)
            m_seekPending.store(true);
    }

    if (m_audioCallback)
        m_audioCallback(buffer, pts, duration);
}

double FFmpegDecoder::wallSeconds() const
{
    using namespace std::chrono;
    return std::chrono::duration<double>(steady_clock::now() - m_wallStart).count();
}
