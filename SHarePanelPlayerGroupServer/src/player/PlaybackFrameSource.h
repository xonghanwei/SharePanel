#pragma once

#include <QByteArray>
#include <QImage>
#include <QString>

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>

#include "player/PlayerEndpoint.h"

namespace spgs::player {

enum class PreviewMode {
    Screen,
    StatusCard,
    Video,
    None
};

struct PlaybackFrameSourceOptions {
    PreviewMode mode = PreviewMode::StatusCard;
    int fps = 2;
    int maxWidth = 640;
    int maxHeight = 360;
    int jpegQuality = 75;
    bool primaryOnly = true;
    std::string videoFile;
    std::string mediaRoot;
    bool videoLoop = true;
};

class VideoFrameDecoder;

// Captures real frames from the player host (Windows GDI screen capture or
// FFmpeg video decoding), or renders an honest status card when no real frame
// source is available, then reports JPEG frames to the room manager via
// BusinessPayload(Json) offer/chunk.
class PlaybackFrameSource final {
public:
    explicit PlaybackFrameSource(PlaybackFrameSourceOptions options);
    ~PlaybackFrameSource();

    QImage capture(const PlayerPlaybackState& state) const;
    QByteArray toJpeg(const QImage& image) const;

    // Returns true when a complete offer + chunk sequence was sent.
    bool reportFrame(PlayerEndpoint& endpoint,
                     const PlayerPlaybackState& state,
                     std::string* error = nullptr);

    PreviewMode mode() const noexcept { return options_.mode; }

private:
    QImage captureScreen() const;
    QImage captureVideo(const PlayerPlaybackState& state) const;

    PlaybackFrameSourceOptions options_;
    std::uint64_t frameSeq_ = 0;
    mutable std::mutex decoderMutex_;
    mutable std::unique_ptr<VideoFrameDecoder> decoder_;
    mutable std::string decoderPath_;
    mutable QImage lastFrame_;
    mutable std::int64_t lastFrameUs_ = 0;
    mutable std::uint64_t lastSyncPlaybackId_ = 0;
};

} // namespace spgs::player
