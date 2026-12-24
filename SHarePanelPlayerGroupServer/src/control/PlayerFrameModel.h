#pragma once

#include <QByteArray>
#include <QJsonObject>
#include <QString>

#include <cstdint>
#include <string>

namespace spgs::control {

inline constexpr const char* kKindFrameOffer = "player.frame.offer";
inline constexpr const char* kKindFrameChunk = "player.frame.chunk";
inline constexpr const char* kKindFrameClear = "player.frame.clear";
inline constexpr std::uint32_t kMaxFrameChunkBytes = 32u * 1024u;
inline constexpr int kFrameSchemaVersion = 1;

struct PlayerFrameOffer {
    std::string guid;
    std::uint32_t groupId = 0;
    std::uint32_t roomId = 1;
    std::string frameId;
    std::int32_t width = 0;
    std::int32_t height = 0;
    std::uint64_t size = 0;
    std::uint32_t totalChunks = 0;
    std::string sha256;
    std::string mime = "image/jpeg";
    std::int64_t timestampUs = 0;
    bool primary = false;
};

struct PlayerFrameChunk {
    std::string frameId;
    std::string guid;
    std::uint32_t index = 0;
    std::uint32_t total = 0;
    QByteArray data; // raw JPEG chunk bytes
};

QByteArray encodeFrameOffer(const PlayerFrameOffer& offer);
bool decodeFrameOffer(const QByteArray& json, PlayerFrameOffer* out,
                      std::string* error = nullptr);

QByteArray encodeFrameChunk(const PlayerFrameChunk& chunk);
bool decodeFrameChunk(const QByteArray& json, PlayerFrameChunk* out,
                      std::string* error = nullptr);

} // namespace spgs::control
