#include "player/PlaybackFrameSource.h"

#include "control/PlayerCommandCodec.h"
#include "control/PlayerFrameModel.h"

#include <QBuffer>
#include <QJsonDocument>
#include <QJsonObject>
#include <QColor>
#include <QDir>
#include <QFileInfo>
#include <QImage>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <utility>

#include <QCryptographicHash>

#ifdef Q_OS_WIN
#  include <windows.h>
#endif

#ifdef SPGS_HAVE_FFMPEG
extern "C" {
#  include <libavcodec/avcodec.h>
#  include <libavformat/avformat.h>
#  include <libavutil/imgutils.h>
#  include <libswscale/swscale.h>
}
#endif

#include "control/PlayerFrameModel.h"
#include "syncplayer/transport/MonoClock.h"

namespace spgs::player {

#ifdef SPGS_HAVE_FFMPEG

class VideoFrameDecoder final {
public:
    VideoFrameDecoder(const std::string& path, bool loop)
        : loop_(loop)
    {
        if (avformat_open_input(&format_, path.c_str(), nullptr, nullptr) < 0) {
            return;
        }
        if (avformat_find_stream_info(format_, nullptr) < 0) {
            return;
        }
        const AVCodec* codec = nullptr;
        videoStream_ = av_find_best_stream(
            format_, AVMEDIA_TYPE_VIDEO, -1, -1, &codec, 0);
        if (videoStream_ < 0 || codec == nullptr) {
            return;
        }
        context_ = avcodec_alloc_context3(codec);
        if (!context_ ||
            avcodec_parameters_to_context(
                context_, format_->streams[videoStream_]->codecpar) < 0 ||
            avcodec_open2(context_, codec, nullptr) < 0) {
            return;
        }
        frame_ = av_frame_alloc();
        packet_ = av_packet_alloc();
        if (!frame_ || !packet_) {
            return;
        }
        const AVRational micro = {1, 1000000};
        if (format_->streams[videoStream_]->duration != AV_NOPTS_VALUE) {
            durationUs_ = av_rescale_q(
                format_->streams[videoStream_]->duration,
                format_->streams[videoStream_]->time_base, micro);
        } else if (format_->duration != AV_NOPTS_VALUE) {
            durationUs_ = av_rescale_q(format_->duration, AV_TIME_BASE_Q, micro);
        }
        opened_ = true;
    }

    ~VideoFrameDecoder()
    {
        if (sws_) sws_freeContext(sws_);
        if (packet_) av_packet_free(&packet_);
        if (frame_) av_frame_free(&frame_);
        if (context_) avcodec_free_context(&context_);
        if (format_) avformat_close_input(&format_);
    }

    bool opened() const { return opened_; }
    std::int64_t currentUs() const { return currentUs_; }
    std::int64_t durationUs() const { return durationUs_; }
    bool loop() const { return loop_; }

    bool seekToUs(std::int64_t us)
    {
        if (!opened_ || !format_->streams[videoStream_]) {
            return false;
        }
        const AVRational micro = {1, 1000000};
        const std::int64_t ts = av_rescale_q(
            std::max<std::int64_t>(0, us), micro,
            format_->streams[videoStream_]->time_base);
        int rc = av_seek_frame(format_, videoStream_, ts, AVSEEK_FLAG_BACKWARD);
        if (rc < 0) {
            rc = av_seek_frame(format_, videoStream_, 0, AVSEEK_FLAG_BACKWARD);
        }
        avcodec_flush_buffers(context_);
        currentUs_ = us;
        return rc >= 0;
    }

    QImage nextFrame(int maxWidth, int maxHeight)
    {
        if (!opened_) {
            return {};
        }
        for (int guard = 0; guard < 512; ++guard) {
            int rc = av_read_frame(format_, packet_);
            if (rc == AVERROR_EOF) {
                if (!loop_ || !format_->streams[videoStream_]) {
                    return {};
                }
                seekToUs(0);
                continue;
            }
            if (rc < 0) {
                return {};
            }
            if (packet_->stream_index != videoStream_) {
                av_packet_unref(packet_);
                continue;
            }
            rc = avcodec_send_packet(context_, packet_);
            av_packet_unref(packet_);
            if (rc < 0) {
                continue;
            }
            rc = avcodec_receive_frame(context_, frame_);
            if (rc == AVERROR(EAGAIN) || rc == AVERROR_EOF) {
                continue;
            }
            if (rc < 0) {
                return {};
            }
            const std::int64_t pts = frame_->best_effort_timestamp;
            if (pts != AV_NOPTS_VALUE &&
                format_->streams[videoStream_]) {
                const AVRational micro = {1, 1000000};
                currentUs_ = av_rescale_q(
                    pts, format_->streams[videoStream_]->time_base, micro);
            } else {
                currentUs_ += 33333;
            }
            const double scale = std::min(
                static_cast<double>(maxWidth) / std::max(1, frame_->width),
                static_cast<double>(maxHeight) / std::max(1, frame_->height));
            const int width = std::max(2, static_cast<int>(
                frame_->width * scale) / 2 * 2);
            const int height = std::max(2, static_cast<int>(
                frame_->height * scale) / 2 * 2);
            const AVPixelFormat srcFormat =
                static_cast<AVPixelFormat>(frame_->format);
            if (!sws_ || srcWidth_ != frame_->width ||
                srcHeight_ != frame_->height || srcFormat_ != srcFormat ||
                dstWidth_ != width || dstHeight_ != height) {
                if (sws_) sws_freeContext(sws_);
                sws_ = sws_getContext(frame_->width, frame_->height, srcFormat,
                                      width, height, AV_PIX_FMT_RGB24,
                                      SWS_BILINEAR, nullptr, nullptr, nullptr);
                srcWidth_ = frame_->width;
                srcHeight_ = frame_->height;
                srcFormat_ = srcFormat;
                dstWidth_ = width;
                dstHeight_ = height;
            }
            if (!sws_) {
                return {};
            }
            QImage image(width, height, QImage::Format_RGB888);
            std::uint8_t* dstData[4] = {
                reinterpret_cast<std::uint8_t*>(image.bits()),
                nullptr, nullptr, nullptr};
            int dstLinesize[4] = {static_cast<int>(image.bytesPerLine()), 0, 0, 0};
            sws_scale(sws_, frame_->data, frame_->linesize, 0,
                      frame_->height, dstData, dstLinesize);
            return image;
        }
        return {};
    }

private:
    bool loop_ = true;
    bool opened_ = false;
    AVFormatContext* format_ = nullptr;
    AVCodecContext* context_ = nullptr;
    AVFrame* frame_ = nullptr;
    AVPacket* packet_ = nullptr;
    SwsContext* sws_ = nullptr;
    int videoStream_ = -1;
    int srcWidth_ = 0;
    int srcHeight_ = 0;
    AVPixelFormat srcFormat_ = AV_PIX_FMT_NONE;
    int dstWidth_ = 0;
    int dstHeight_ = 0;
    std::int64_t currentUs_ = 0;
    std::int64_t durationUs_ = 0;
};

#endif

namespace {

QString hexDigest(const QByteArray& bytes)
{
    return QString::fromLatin1(
        QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
}

QString resolveMaterialFile(const std::string& mediaRoot,
                            const QString& materialId,
                            const QString& category)
{
    if (mediaRoot.empty() || materialId.isEmpty()) {
        return {};
    }
    QString rel = materialId.trimmed();
    if (rel.startsWith('/') || rel.startsWith('\\') || rel.contains(QStringLiteral(".."))) {
        return {};
    }
    const QDir root(QString::fromStdString(mediaRoot));
    QStringList candidates;
    if (!category.isEmpty()) {
        candidates << root.filePath(QStringLiteral("incoming/") + category + QLatin1Char('/') + rel)
                   << root.filePath(category + QLatin1Char('/') + rel);
    }
    candidates << root.filePath(QStringLiteral("incoming/") + rel)
               << root.filePath(rel);
    for (const QString& candidate : candidates) {
        const QFileInfo info(candidate);
        if (info.exists() && info.isFile()) {
            return info.absoluteFilePath();
        }
    }
    return {};
}

} // namespace

PlaybackFrameSource::PlaybackFrameSource(PlaybackFrameSourceOptions options)
    : options_(std::move(options))
{
}

QImage PlaybackFrameSource::captureScreen() const
{
#ifdef Q_OS_WIN
    const int width = GetSystemMetrics(SM_CXSCREEN);
    const int height = GetSystemMetrics(SM_CYSCREEN);
    if (width <= 0 || height <= 0) {
        return {};
    }
    HDC screenDc = GetDC(nullptr);
    if (!screenDc) {
        return {};
    }
    HDC memoryDc = CreateCompatibleDC(screenDc);
    HBITMAP bitmap = CreateCompatibleBitmap(screenDc, width, height);
    if (!memoryDc || !bitmap) {
        if (memoryDc) DeleteDC(memoryDc);
        if (bitmap) DeleteObject(bitmap);
        ReleaseDC(nullptr, screenDc);
        return {};
    }
    HGDIOBJ previous = SelectObject(memoryDc, bitmap);
    const BOOL copied = BitBlt(memoryDc, 0, 0, width, height,
                               screenDc, 0, 0, SRCCOPY | CAPTUREBLT);
    QImage image;
    if (copied) {
        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        info.bmiHeader.biWidth = width;
        info.bmiHeader.biHeight = -height; // top-down
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        info.bmiHeader.biCompression = BI_RGB;
        image = QImage(width, height, QImage::Format_RGB32);
        GetDIBits(memoryDc, bitmap, 0, static_cast<UINT>(height),
                  image.bits(), &info, DIB_RGB_COLORS);
    }
    SelectObject(memoryDc, previous);
    DeleteObject(bitmap);
    DeleteDC(memoryDc);
    ReleaseDC(nullptr, screenDc);
    if (image.isNull()) {
        return {};
    }
    return image.scaled(options_.maxWidth, options_.maxHeight,
                        Qt::KeepAspectRatio, Qt::FastTransformation);
#else
    return {};
#endif
}

PlaybackFrameSource::~PlaybackFrameSource() = default;

QImage PlaybackFrameSource::captureVideo(const PlayerPlaybackState& state) const
{
#ifdef SPGS_HAVE_FFMPEG
    const QString materialId =
        state.params.value(QStringLiteral("materialId")).toString().trimmed();
    const QString category =
        state.params.value(QStringLiteral("category")).toString().trimmed();
    std::string path = options_.videoFile;
    if (!materialId.isEmpty()) {
        const QString resolved =
            resolveMaterialFile(options_.mediaRoot, materialId, category);
        if (resolved.isEmpty()) {
            return {};
        }
        path = resolved.toStdString();
    }
    if (path.empty()) {
        return {};
    }
    std::lock_guard<std::mutex> lock(decoderMutex_);
    if (!decoder_ || decoderPath_ != path) {
        decoder_ = std::make_unique<VideoFrameDecoder>(
            path, options_.videoLoop);
        decoderPath_ = path;
        lastFrame_ = QImage();
        lastFrameUs_ = 0;
        lastSyncPlaybackId_ = 0;
        if (!decoder_->opened()) {
            std::fprintf(stderr,
                         "[player] video preview open failed: %s\n",
                         path.c_str());
            decoder_.reset();
            return {};
        }
    }
    const std::int64_t nowUs =
        static_cast<std::int64_t>(syncplayer::transport::steadyNowMonoUs());
    const std::int64_t startUs = state.localStartAtMonoUs > 0
        ? state.localStartAtMonoUs
        : state.startAtHostMonoUs;
    std::int64_t targetUs = 0;
    if (startUs > 0 && nowUs >= startUs) {
        targetUs = nowUs - startUs;
    }
    if (decoder_->durationUs() > 0 && options_.videoLoop) {
        targetUs %= decoder_->durationUs();
    }
    if (lastSyncPlaybackId_ != state.playbackId ||
        std::llabs(decoder_->currentUs() - targetUs) > 400000) {
        if (decoder_->seekToUs(targetUs)) {
            lastFrame_ = QImage();
            lastFrameUs_ = 0;
        }
    }
    lastSyncPlaybackId_ = state.playbackId;
    if (state.playing) {
        for (int i = 0; i < 8; ++i) {
            const std::int64_t before = decoder_->currentUs();
            QImage next = decoder_->nextFrame(
                options_.maxWidth, options_.maxHeight);
            if (next.isNull()) {
                if (options_.videoLoop && decoder_->seekToUs(0)) {
                    continue;
                }
                break;
            }
            lastFrame_ = next;
            lastFrameUs_ = decoder_->currentUs();
            if (lastFrameUs_ >= targetUs || lastFrameUs_ < before) {
                break;
            }
        }
    } else if (lastFrame_.isNull()) {
        if (decoder_->seekToUs(targetUs)) {
            lastFrame_ = decoder_->nextFrame(
                options_.maxWidth, options_.maxHeight);
            lastFrameUs_ = decoder_->currentUs();
        }
    }
    return lastFrame_;
#else
    return {};
#endif
}

QImage PlaybackFrameSource::capture(const PlayerPlaybackState& state) const
{
    if (options_.mode == PreviewMode::None) {
        return {};
    }
    if (options_.mode == PreviewMode::Video) {
        QImage video = captureVideo(state);
        if (!video.isNull()) {
            return video;
        }
    }
    if (options_.mode == PreviewMode::Screen) {
        QImage screen = captureScreen();
        if (!screen.isNull()) {
            return screen;
        }
    }
    // 没有真实视频/屏幕帧时不生成状态说明卡片，电视墙保留“无信号”。
    return {};
}

QByteArray PlaybackFrameSource::toJpeg(const QImage& image) const
{
    if (image.isNull()) {
        return {};
    }
    QBuffer buffer;
    buffer.open(QIODevice::WriteOnly);
    image.save(&buffer, "JPEG", options_.jpegQuality);
    return buffer.data();
}

bool PlaybackFrameSource::reportFrame(PlayerEndpoint& endpoint,
                                      const PlayerPlaybackState& state,
                                      std::string* error)
{
    if (options_.mode == PreviewMode::None ||
        (options_.primaryOnly && !endpoint.primary())) {
        return false;
    }
    if (!endpoint.ready()) {
        if (error) *error = "player session is not ready";
        return false;
    }
    const QImage image = capture(state);
    const QByteArray jpeg = toJpeg(image);
    if (jpeg.isEmpty()) {
        // 通知房间服务器清除该播放器的残留帧，避免显示旧画面或状态卡片。
        QJsonObject clear;
        clear.insert(QStringLiteral("schemaVersion"),
                     spgs::control::kFrameSchemaVersion);
        clear.insert(QStringLiteral("kind"),
                     QString::fromLatin1(spgs::control::kKindFrameClear));
        clear.insert(QStringLiteral("guid"),
                     QString::fromStdString(endpoint.guid()));
        clear.insert(QStringLiteral("groupId"), static_cast<qint64>(endpoint.groupId()));
        std::string clearError;
        endpoint.sendPayload(
            spgs::control::PlayerCommandCodec::wrapJson(
                QJsonDocument(clear).toJson(QJsonDocument::Compact)),
            &clearError);
        return false;
    }
    const std::uint64_t timestampUs = syncplayer::transport::steadyNowMonoUs();
    spgs::control::PlayerFrameOffer offer;
    offer.guid = endpoint.guid();
    offer.groupId = endpoint.groupId();
    offer.roomId = 1;
    offer.frameId = QStringLiteral("%1-%2")
        .arg(QString::fromStdString(offer.guid))
        .arg(++frameSeq_).toStdString();
    offer.width = image.width();
    offer.height = image.height();
    offer.size = static_cast<std::uint64_t>(jpeg.size());
    offer.totalChunks = static_cast<std::uint32_t>(
        (jpeg.size() + spgs::control::kMaxFrameChunkBytes - 1) /
        spgs::control::kMaxFrameChunkBytes);
    offer.sha256 = hexDigest(jpeg).toStdString();
    offer.mime = "image/jpeg";
    offer.timestampUs = static_cast<std::int64_t>(timestampUs);
    offer.primary = endpoint.primary();

    std::string sendError;
    const sc::Bytes offerWire = spgs::control::PlayerCommandCodec::wrapJson(
        spgs::control::encodeFrameOffer(offer));
    if (!endpoint.sendPayload(offerWire, &sendError)) {
        if (error) *error = "frame offer send failed: " + sendError;
        return false;
    }
    for (std::uint32_t index = 0; index < offer.totalChunks; ++index) {
        const int offset = static_cast<int>(
            index * spgs::control::kMaxFrameChunkBytes);
        const int length = std::min<int>(
            static_cast<int>(spgs::control::kMaxFrameChunkBytes),
            jpeg.size() - offset);
        spgs::control::PlayerFrameChunk chunk;
        chunk.frameId = offer.frameId;
        chunk.guid = offer.guid;
        chunk.index = index;
        chunk.total = offer.totalChunks;
        chunk.data = jpeg.mid(offset, length);
        const sc::Bytes chunkWire = spgs::control::PlayerCommandCodec::wrapJson(
            spgs::control::encodeFrameChunk(chunk));
        if (!endpoint.sendPayload(chunkWire, &sendError)) {
            if (error) *error = "frame chunk send failed: " + sendError;
            return false;
        }
    }
    return true;
}

} // namespace spgs::player
