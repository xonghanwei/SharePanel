#pragma once

#include <QJsonObject>
#include <QVector>

#include <cstdint>
#include <string>

namespace spgs::config {

inline constexpr std::uint32_t kDefaultMaxRooms = 8;
inline constexpr std::uint32_t kDefaultMaxReplicasPerRoom = 2;

struct RoomConfig {
    QJsonObject values;   // Top-level defaults merged with the room entry.
    std::uint32_t roomId = 1;
    std::uint32_t groupId = 0;
    std::string name;
};

struct ParseResult {
    QVector<RoomConfig> rooms;
    std::uint32_t maxRooms = kDefaultMaxRooms;
    std::uint32_t maxReplicasPerRoom = kDefaultMaxReplicasPerRoom;
    std::string error;

    bool ok() const { return error.empty(); }
};

// Normalize legacy key aliases used by older configs (e.g. centerAccount -> account).
void applyAliases(QJsonObject* config);

// Expand the optional "rooms" array into per-room merged configurations.
// Without "rooms", a single room (roomId=1) is returned from the top-level object.
// Rejects duplicate groupId / roomId / clientPort / controlPort and invalid ids.
ParseResult expandRooms(const QJsonObject& appConfig);

} // namespace spgs::config
