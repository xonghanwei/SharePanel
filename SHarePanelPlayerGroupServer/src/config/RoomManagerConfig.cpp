#include "config/RoomManagerConfig.h"

#include <QJsonArray>
#include <QJsonValue>
#include <QString>

#include <algorithm>
#include <set>

namespace spgs::config {

namespace {

void copyIfAbsent(QJsonObject* dst, const char* from, const char* to)
{
    const QString fromKey = QString::fromLatin1(from);
    const QString toKey = QString::fromLatin1(to);
    if (!dst->contains(toKey) && dst->contains(fromKey)) {
        dst->insert(toKey, dst->value(fromKey));
    }
}

bool uintField(const QJsonObject& object, const char* key,
               std::uint32_t* out, bool allowZero = false)
{
    const QJsonValue value = object.value(QString::fromLatin1(key));
    if (value.isUndefined() || value.isNull()) {
        return false;
    }
    bool ok = false;
    const auto parsed = value.toVariant().toULongLong(&ok);
    if (!ok || (!allowZero && parsed == 0) || parsed > UINT32_MAX) {
        return false;
    }
    *out = static_cast<std::uint32_t>(parsed);
    return true;
}

bool readLimits(const QJsonObject& object, ParseResult* result)
{
    if (object.contains(QStringLiteral("maxRooms")) &&
        !uintField(object, "maxRooms", &result->maxRooms)) {
        result->error = "config.maxRooms must be a positive integer";
        return false;
    }
    if (object.contains(QStringLiteral("maxReplicasPerRoom")) &&
        !uintField(object, "maxReplicasPerRoom",
                   &result->maxReplicasPerRoom, /*allowZero=*/true)) {
        result->error = "config.maxReplicasPerRoom must be a non-negative integer";
        return false;
    }
    return true;
}

QString deriveScopedPath(const QString& path, std::uint32_t groupId)
{
    if (path.isEmpty()) {
        return path;
    }
    const int slash = std::max(path.lastIndexOf('/'), path.lastIndexOf('\\'));
    const QString dir = slash >= 0 ? path.left(slash + 1) : QString();
    const QString file = slash >= 0 ? path.mid(slash + 1) : path;
    const int dot = file.lastIndexOf('.');
    const QString stem = dot > 0 ? file.left(dot) : file;
    const QString ext = dot > 0 ? file.mid(dot) : QString();
    return dir + QStringLiteral("%1-group-%2%3").arg(stem).arg(groupId).arg(ext);
}

} // namespace

void applyAliases(QJsonObject* config)
{
    if (!config) {
        return;
    }
    copyIfAbsent(config, "centerAccount", "account");
    copyIfAbsent(config, "centerGuid", "guid");
    copyIfAbsent(config, "centerPassword", "password");
}

ParseResult expandRooms(const QJsonObject& appConfig)
{
    ParseResult result;
    QJsonObject base = appConfig;
    applyAliases(&base);
    if (!readLimits(base, &result)) {
        return result;
    }
    base.insert(QStringLiteral("maxRooms"), static_cast<qint64>(result.maxRooms));
    base.insert(QStringLiteral("maxReplicasPerRoom"),
                static_cast<qint64>(result.maxReplicasPerRoom));

    const QJsonValue roomsValue = base.value(QStringLiteral("rooms"));
    if (roomsValue.isUndefined() || roomsValue.isNull()) {
        RoomConfig single;
        single.values = base;
        single.roomId = 1;
        if (!uintField(base, "groupId", &single.groupId)) {
            result.error = "rooms[0].groupId (or top-level groupId) is required and "
                           "must be a positive integer";
            return result;
        }
        single.values.insert(QStringLiteral("roomId"), static_cast<int>(single.roomId));
        result.rooms.push_back(single);
        return result;
    }
    if (!roomsValue.isArray() || roomsValue.toArray().isEmpty()) {
        result.error = "config.rooms must be a non-empty array of objects";
        return result;
    }

    const QJsonArray roomsArray = roomsValue.toArray();
    if (static_cast<std::uint32_t>(roomsArray.size()) > result.maxRooms) {
        result.error = "config.rooms has " + std::to_string(roomsArray.size()) +
                       " entries, exceeding maxRooms=" +
                       std::to_string(result.maxRooms);
        return result;
    }
    base.remove(QStringLiteral("rooms"));

    std::uint32_t baseClientPort = 0;
    std::uint32_t baseControlPort = 0;
    const bool hasBaseClientPort = uintField(base, "clientPort", &baseClientPort);
    const bool hasBaseControlPort = uintField(base, "controlPort", &baseControlPort);
    const QString baseStateDb = base.value(QStringLiteral("stateDb")).toString();

    std::set<std::uint32_t> seenGroupIds;
    std::set<std::uint32_t> seenRoomIds;
    std::set<std::uint32_t> seenClientPorts;
    std::set<std::uint32_t> seenControlPorts;

    for (int index = 0; index < roomsArray.size(); ++index) {
        const QJsonValue entry = roomsArray.at(index);
        if (!entry.isObject()) {
            result.error = "rooms[" + std::to_string(index) + "] must be an object";
            return result;
        }
        RoomConfig room;
        room.values = base;
        QJsonObject overlay = entry.toObject();
        applyAliases(&overlay);
        for (auto it = overlay.constBegin(); it != overlay.constEnd(); ++it) {
            room.values.insert(it.key(), it.value());
        }

        if (!uintField(room.values, "groupId", &room.groupId)) {
            result.error = "rooms[" + std::to_string(index) +
                           "].groupId is required and must be a positive integer";
            return result;
        }
        if (!uintField(room.values, "roomId", &room.roomId)) {
            room.roomId = static_cast<std::uint32_t>(index + 1);
            room.values.insert(QStringLiteral("roomId"),
                               static_cast<int>(room.roomId));
        }
        room.name = room.values.value(QStringLiteral("name")).toString().toStdString();

        // In multi-room mode, derive distinct ports and state paths when a room
        // does not explicitly override them. Explicit values are always honored.
        if (!overlay.contains(QStringLiteral("clientPort"))) {
            const std::uint32_t port = (hasBaseClientPort ? baseClientPort : 19100u) +
                                       static_cast<std::uint32_t>(index);
            room.values.insert(QStringLiteral("clientPort"), static_cast<int>(port));
        }
        if (!overlay.contains(QStringLiteral("controlPort"))) {
            const std::uint32_t port = (hasBaseControlPort ? baseControlPort : 9201u) +
                                       static_cast<std::uint32_t>(index);
            room.values.insert(QStringLiteral("controlPort"), static_cast<int>(port));
        }
        if (!overlay.contains(QStringLiteral("stateDb")) && !baseStateDb.isEmpty()) {
            room.values.insert(QStringLiteral("stateDb"),
                               deriveScopedPath(baseStateDb, room.groupId));
        }

        std::uint32_t clientPort = 0;
        std::uint32_t controlPort = 0;
        if (!uintField(room.values, "clientPort", &clientPort) ||
            !uintField(room.values, "controlPort", &controlPort)) {
            result.error = "rooms[" + std::to_string(index) +
                           "] has an invalid clientPort or controlPort";
            return result;
        }
        if (!seenGroupIds.insert(room.groupId).second) {
            result.error = "duplicate groupId " + std::to_string(room.groupId) +
                           " in config.rooms";
            return result;
        }
        if (!seenRoomIds.insert(room.roomId).second) {
            result.error = "duplicate roomId " + std::to_string(room.roomId) +
                           " in config.rooms";
            return result;
        }
        if (!seenClientPorts.insert(clientPort).second) {
            result.error = "duplicate clientPort " + std::to_string(clientPort) +
                           " in config.rooms";
            return result;
        }
        if (!seenControlPorts.insert(controlPort).second) {
            result.error = "duplicate controlPort " + std::to_string(controlPort) +
                           " in config.rooms";
            return result;
        }
        result.rooms.push_back(room);
    }
    return result;
}

} // namespace spgs::config
