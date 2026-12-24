#include "waveformextractor.h"

#include <QDebug>
#include <algorithm>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/channel_layout.h>
#include <libswresample/swresample.h>
}

namespace {

constexpr double kBucketSec = 0.001;  // 与 AudioWaveform 保持一致：每桶 1ms（1000 桶/秒，Audacity 同款细粒度）

// 峰值桶数量上限（1 小时）。仅用于防御异常时间戳/坏文件：
// 正常素材 1 小时约 3.6M 桶（约 29MB），超出部分直接丢弃，不再扩容。
constexpr int kMaxBuckets = 3600000;

QString ffError(int code)
{
    char buffer[256] = {0};
    av_strerror(code, buffer, sizeof(buffer));
    return QString::fromUtf8(buffer);
}

} // namespace

WaveformExtractor::WaveformExtractor(QObject* parent)
    : QObject(parent)
{
}

void WaveformExtractor::cancel()
{
    m_cancelled.store(true);
}

void WaveformExtractor::extract(const QString& filePath, quint64 requestId)
{
    m_cancelled.store(false);

    AVFormatContext* fmt = nullptr;
    int ret = avformat_open_input(&fmt, filePath.toUtf8().constData(), nullptr, nullptr);
    if (ret < 0) {
        emit failed(requestId, QStringLiteral("打开文件失败: %1").arg(ffError(ret)));
        return;
    }

    ret = avformat_find_stream_info(fmt, nullptr);
    if (ret < 0) {
        avformat_close_input(&fmt);
        emit failed(requestId, QStringLiteral("读取流信息失败: %1").arg(ffError(ret)));
        return;
    }

    const AVCodec* audioCodec = nullptr;
    const int audioStream = av_find_best_stream(fmt, AVMEDIA_TYPE_AUDIO, -1, -1, &audioCodec, 0);

    double duration = 0.0;
    if (fmt->duration != AV_NOPTS_VALUE && fmt->duration > 0)
        duration = double(fmt->duration) / AV_TIME_BASE;

    if (audioStream < 0 || !audioCodec) {
        // 无音频流：仍上报时长，波形显示为空但时间轴正确
        avformat_close_input(&fmt);
        emit peaksReady(requestId, QVector<AudioWaveform::Peak>(), duration);
        return;
    }

    AVCodecContext* codecCtx = avcodec_alloc_context3(audioCodec);
    if (!codecCtx
        || avcodec_parameters_to_context(codecCtx, fmt->streams[audioStream]->codecpar) < 0
        || avcodec_open2(codecCtx, audioCodec, nullptr) < 0) {
        if (codecCtx)
            avcodec_free_context(&codecCtx);
        avformat_close_input(&fmt);
        emit failed(requestId, QStringLiteral("音频解码器初始化失败"));
        return;
    }

    // 重采样为 S16 单声道（保留原采样率），简化峰值计算并减少数据量
    SwrContext* swr = nullptr;
    AVChannelLayout inLayout = codecCtx->ch_layout;
    if (inLayout.nb_channels <= 0)
        av_channel_layout_default(&inLayout, 2);

    AVChannelLayout outLayout;
    av_channel_layout_default(&outLayout, 1);

    ret = swr_alloc_set_opts2(&swr,
                              &outLayout, AV_SAMPLE_FMT_S16, codecCtx->sample_rate,
                              &inLayout, codecCtx->sample_fmt, codecCtx->sample_rate,
                              0, nullptr);
    if (ret < 0 || !swr || swr_init(swr) < 0) {
        if (swr)
            swr_free(&swr);
        avcodec_free_context(&codecCtx);
        avformat_close_input(&fmt);
        emit failed(requestId, QStringLiteral("重采样初始化失败: %1").arg(ffError(ret)));
        return;
    }

    const AVRational timeBase = fmt->streams[audioStream]->time_base;
    const int sampleRate = codecCtx->sample_rate;

    // 预分配峰值桶；时长未知时按 1024 起步，解码中按需扩容
    const int initialBuckets = duration > 0.0
                                   ? std::min(kMaxBuckets, int(duration / kBucketSec) + 2)
                                   : 1024;
    QVector<AudioWaveform::Peak> peaks(initialBuckets);

    AVPacket* pkt = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();

    auto processFrame = [&](const AVFrame* fr) {
        const int maxOut = swr_get_out_samples(swr, fr->nb_samples);
        if (maxOut <= 0)
            return;

        std::vector<uint8_t> buffer(size_t(maxOut) * 2u);  // S16 mono = 2 字节/样本
        uint8_t* dst[1] = {buffer.data()};
        const int converted = swr_convert(swr, dst, maxOut,
                                          const_cast<const uint8_t**>(fr->extended_data),
                                          fr->nb_samples);
        if (converted <= 0)
            return;

        int64_t ts = fr->best_effort_timestamp;
        if (ts == AV_NOPTS_VALUE)
            ts = fr->pts;
        const double pts = (ts != AV_NOPTS_VALUE)
                               ? double(ts) * av_q2d(timeBase)
                               : 0.0;

        const int16_t* samples = reinterpret_cast<const int16_t*>(buffer.data());
        for (int i = 0; i < converted; ++i) {
            const double t = pts + double(i) / double(sampleRate);
            const int bucket = int(std::floor(t / kBucketSec));
            if (bucket < 0 || bucket >= kMaxBuckets)
                continue;
            if (bucket >= peaks.size())
                peaks.resize(std::min(kMaxBuckets, bucket + 1024));
            const float v = float(samples[i]) / 32768.0f;
            AudioWaveform::Peak& p = peaks[bucket];
            if (v < p.min) p.min = v;
            if (v > p.max) p.max = v;
        }
    };

    while (!m_cancelled.load()) {
        ret = av_read_frame(fmt, pkt);
        if (ret == AVERROR_EOF || ret == AVERROR_EXIT)
            break;
        if (ret < 0) {
            qWarning() << "[WaveformExtractor] 读取数据包失败:" << ffError(ret);
            break;
        }

        if (pkt->stream_index == audioStream) {
            int rc = avcodec_send_packet(codecCtx, pkt);
            if (rc == AVERROR(EAGAIN)) {
                while (avcodec_receive_frame(codecCtx, frame) == 0)
                    processFrame(frame);
                rc = avcodec_send_packet(codecCtx, pkt);
            }
            if (rc >= 0) {
                while (avcodec_receive_frame(codecCtx, frame) == 0)
                    processFrame(frame);
            }
        }
        av_packet_unref(pkt);
    }

    if (!m_cancelled.load()) {
        // 刷新解码器中残留的帧
        avcodec_send_packet(codecCtx, nullptr);
        while (avcodec_receive_frame(codecCtx, frame) == 0)
            processFrame(frame);
    }

    av_frame_free(&frame);
    av_packet_free(&pkt);
    swr_free(&swr);
    avcodec_free_context(&codecCtx);
    avformat_close_input(&fmt);

    if (m_cancelled.load())
        return;

    emit peaksReady(requestId, peaks, duration);
}
