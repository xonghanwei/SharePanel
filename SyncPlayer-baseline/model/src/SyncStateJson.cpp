#include "syncplayer/model/SyncState.h"

#include <QByteArray>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QJsonValue>
#include <QString>

#include <utility>

namespace syncplayer::model {
namespace {

QByteArray toBytes(std::string_view text) {
    return QByteArray(text.data(), static_cast<int>(text.size()));
}

std::string dump(const QJsonObject& object) {
    return QJsonDocument(object).toJson(QJsonDocument::Compact).toStdString();
}

QJsonObject envelope(const char* part, const QJsonObject& body) {
    QJsonObject object;
    object.insert(QStringLiteral("part"), QString::fromLatin1(part));
    object.insert(QStringLiteral("schemaVersion"), 1);
    for (auto it = body.begin(); it != body.end(); ++it) {
        object.insert(it.key(), it.value());
    }
    return object;
}

void setError(std::string* error, const std::string& message) {
    if (error != nullptr) {
        *error = message;
    }
}

void appendWarning(std::string* error, const char* field, const QString& text) {
    if (error == nullptr) {
        return;
    }
    if (!error->empty()) {
        *error += "; ";
    }
    *error += "unknown enum for ";
    *error += field;
    *error += ": ";
    *error += text.toStdString();
}

std::uint64_t getU64(const QJsonObject& object, const char* key, std::uint64_t fallback) {
    const QJsonValue value = object.value(QString::fromLatin1(key));
    if (value.isDouble()) {
        const double number = value.toDouble();
        return number < 0.0 ? fallback : static_cast<std::uint64_t>(number);
    }
    return fallback;
}

std::uint32_t getU32(const QJsonObject& object, const char* key, std::uint32_t fallback) {
    return static_cast<std::uint32_t>(getU64(object, key, fallback));
}

std::uint16_t getU16(const QJsonObject& object, const char* key, std::uint16_t fallback) {
    return static_cast<std::uint16_t>(getU64(object, key, fallback));
}

std::uint8_t getU8(const QJsonObject& object, const char* key, std::uint8_t fallback) {
    return static_cast<std::uint8_t>(getU64(object, key, fallback));
}

std::int64_t getI64(const QJsonObject& object, const char* key, std::int64_t fallback) {
    const QJsonValue value = object.value(QString::fromLatin1(key));
    if (value.isDouble()) {
        return static_cast<std::int64_t>(value.toDouble());
    }
    return fallback;
}

bool getBool(const QJsonObject& object, const char* key, bool fallback) {
    const QJsonValue value = object.value(QString::fromLatin1(key));
    return value.isBool() ? value.toBool() : fallback;
}

std::string getString(const QJsonObject& object, const char* key, const std::string& fallback) {
    const QJsonValue value = object.value(QString::fromLatin1(key));
    return value.isString() ? value.toString().toStdString() : fallback;
}

template <typename Enum>
Enum getEnum(const QJsonObject& object, const char* key, Enum fallback, std::string* error) {
    const QJsonValue value = object.value(QString::fromLatin1(key));
    if (!value.isString()) {
        return fallback;
    }
    Enum parsed = fallback;
    if (!parseEnum(value.toString().toStdString(), parsed)) {
        appendWarning(error, key, value.toString());
        return fallback;
    }
    return parsed;
}

// ---------- builders ----------

QJsonObject build(const PlayerAction& value) {
    QJsonObject object;
    object.insert(QStringLiteral("type"), QString::fromLatin1(toString(value.type)));
    object.insert(QStringLiteral("value"), static_cast<double>(value.value));
    object.insert(QStringLiteral("operationId"), static_cast<double>(value.operationId));
    object.insert(QStringLiteral("hostSeq"), static_cast<double>(value.hostSeq));
    object.insert(QStringLiteral("commandId"), static_cast<double>(value.commandId));
    object.insert(QStringLiteral("atMs"), static_cast<double>(value.atMs));
    object.insert(QStringLiteral("result"), QString::fromLatin1(toString(value.result)));
    return object;
}

QJsonObject build(const AudioState& value) {
    QJsonObject object;
    object.insert(QStringLiteral("volume"), static_cast<int>(value.volume));
    object.insert(QStringLiteral("muted"), value.muted);
    object.insert(QStringLiteral("known"), value.known);
    object.insert(QStringLiteral("supported"), value.supported);
    return object;
}

QJsonObject build(const ReadinessState& value) {
    QJsonObject object;
    object.insert(QStringLiteral("firstFrameReady"), value.firstFrameReady);
    object.insert(QStringLiteral("audioAvailable"), value.audioAvailable);
    object.insert(QStringLiteral("clockQualityOk"), value.clockQualityOk);
    return object;
}

QJsonObject build(const LightingTargetConfig& value) {
    QJsonObject object;
    object.insert(QStringLiteral("host"), QString::fromStdString(value.host));
    object.insert(QStringLiteral("port"), static_cast<int>(value.port));
    return object;
}

QJsonObject build(const ClientConfig& value) {
    QJsonObject object;
    object.insert(QStringLiteral("serverHost"), QString::fromStdString(value.serverHost));
    object.insert(QStringLiteral("serverPort"), static_cast<int>(value.serverPort));
    object.insert(QStringLiteral("serverBackupPort"), static_cast<int>(value.serverBackupPort));
    object.insert(QStringLiteral("filePort"), static_cast<int>(value.filePort));
    object.insert(QStringLiteral("materialSourceDirectory"),
                  QString::fromStdString(value.materialSourceDirectory));
    object.insert(QStringLiteral("materialCacheDirectory"),
                  QString::fromStdString(value.materialCacheDirectory));
    object.insert(QStringLiteral("enableLighting"), value.enableLighting);
    object.insert(QStringLiteral("lightingSourceDirectory"),
                  QString::fromStdString(value.lightingSourceDirectory));
    object.insert(QStringLiteral("lightingCacheDirectory"),
                  QString::fromStdString(value.lightingCacheDirectory));
    QJsonArray targets;
    for (const LightingTargetConfig& target : value.lightingTargets) {
        targets.append(build(target));
    }
    object.insert(QStringLiteral("lightingTargets"), targets);
    object.insert(QStringLiteral("lightingDefaultPort"),
                  static_cast<int>(value.lightingDefaultPort));
    object.insert(QStringLiteral("dmxPortName"), QString::fromStdString(value.dmxPortName));
    object.insert(QStringLiteral("dmxBaudRate"), static_cast<int>(value.dmxBaudRate));
    object.insert(QStringLiteral("dmxUniverse"), static_cast<int>(value.dmxUniverse));
    object.insert(QStringLiteral("blackoutOnStop"), value.blackoutOnStop);
    object.insert(QStringLiteral("timecodeEnabled"), value.timecodeEnabled);
    object.insert(QStringLiteral("timecodeIp"), QString::fromStdString(value.timecodeIp));
    object.insert(QStringLiteral("timecodePort"), static_cast<int>(value.timecodePort));
    QJsonArray outputs;
    for (const std::string& output : value.timecodeOutputs) {
        outputs.append(QString::fromStdString(output));
    }
    object.insert(QStringLiteral("timecodeOutputs"), outputs);
    object.insert(QStringLiteral("timecodeMidiDevice"),
                  static_cast<int>(value.timecodeMidiDevice));
    object.insert(QStringLiteral("manualSwitchEnabled"), value.manualSwitchEnabled);
    object.insert(QStringLiteral("replicaControlEnabled"), value.replicaControlEnabled);
    object.insert(QStringLiteral("seekEnabled"), value.seekEnabled);
    object.insert(QStringLiteral("rateEnabled"), value.rateEnabled);
    object.insert(QStringLiteral("snapshotIntervalMs"),
                  static_cast<double>(value.snapshotIntervalMs));
    object.insert(QStringLiteral("snapshotKeyframeTrigger"), value.snapshotKeyframeTrigger);
    object.insert(QStringLiteral("pumpIntervalMs"), static_cast<double>(value.pumpIntervalMs));
    object.insert(QStringLiteral("timecodeIntervalMs"),
                  static_cast<double>(value.timecodeIntervalMs));
    object.insert(QStringLiteral("clockSyncIntervalMs"),
                  static_cast<double>(value.clockSyncIntervalMs));
    object.insert(QStringLiteral("videoDecode"), QString::fromStdString(value.videoDecode));
    return object;
}

QJsonObject build(const PlayerState& value) {
    QJsonObject object;
    object.insert(QStringLiteral("sessionId"), QString::fromStdString(value.sessionId));
    object.insert(QStringLiteral("slot"), static_cast<int>(value.slot));
    object.insert(QStringLiteral("role"), QString::fromLatin1(toString(value.role)));
    object.insert(QStringLiteral("endpointGuid"), QString::fromStdString(value.endpointGuid));
    object.insert(QStringLiteral("name"), QString::fromStdString(value.name));
    object.insert(QStringLiteral("mac"), QString::fromStdString(value.mac));
    object.insert(QStringLiteral("online"), value.online);
    object.insert(QStringLiteral("generation"), static_cast<double>(value.generation));
    object.insert(QStringLiteral("protocolMinor"), static_cast<int>(value.protocolMinor));
    object.insert(QStringLiteral("audio"), build(value.audio));
    object.insert(QStringLiteral("ready"), value.ready);
    object.insert(QStringLiteral("stopped"), value.stopped);
    object.insert(QStringLiteral("readiness"), build(value.readiness));
    object.insert(QStringLiteral("clientState"), QString::fromLatin1(toString(value.clientState)));
    object.insert(QStringLiteral("lastError"), QString::fromStdString(value.lastError));
    object.insert(QStringLiteral("lastAction"), build(value.lastAction));
    object.insert(QStringLiteral("config"), build(value.config));
    return object;
}

QJsonObject build(const TransferState& value) {
    QJsonObject object;
    object.insert(QStringLiteral("state"), QString::fromLatin1(toString(value.state)));
    object.insert(QStringLiteral("bytesDone"), static_cast<double>(value.bytesDone));
    object.insert(QStringLiteral("bytesTotal"), static_cast<double>(value.bytesTotal));
    object.insert(QStringLiteral("bytesPerSec"), static_cast<double>(value.bytesPerSec));
    object.insert(QStringLiteral("text"), QString::fromStdString(value.text));
    return object;
}

QJsonObject build(const RoomIdentity& value) {
    QJsonObject object;
    object.insert(QStringLiteral("roomId"), static_cast<double>(value.roomId));
    object.insert(QStringLiteral("epoch"), static_cast<double>(value.epoch));
    object.insert(QStringLiteral("serverEpoch"), static_cast<double>(value.serverEpoch));
    object.insert(QStringLiteral("roomGuid"), QString::fromStdString(value.roomGuid));
    object.insert(QStringLiteral("nodeId"), QString::fromStdString(value.nodeId));
    object.insert(QStringLiteral("host"), QString::fromStdString(value.host));
    object.insert(QStringLiteral("port"), static_cast<int>(value.port));
    return object;
}

QJsonObject build(const PlaylistEntry& value) {
    QJsonObject object;
    object.insert(QStringLiteral("materialId"), QString::fromStdString(value.materialId));
    object.insert(QStringLiteral("materialHash"), QString::fromStdString(value.materialHash));
    return object;
}

QJsonObject build(const MediaState& value) {
    QJsonObject object;
    object.insert(QStringLiteral("hasMaterial"), value.hasMaterial);
    object.insert(QStringLiteral("materialId"), QString::fromStdString(value.materialId));
    object.insert(QStringLiteral("materialName"), QString::fromStdString(value.materialName));
    object.insert(QStringLiteral("materialHash"), QString::fromStdString(value.materialHash));
    object.insert(QStringLiteral("sizeBytes"), static_cast<double>(value.sizeBytes));
    object.insert(QStringLiteral("durationUs"), static_cast<double>(value.durationUs));
    object.insert(QStringLiteral("playlistIndex"), static_cast<double>(value.playlistIndex));
    object.insert(QStringLiteral("playlistRevision"), static_cast<double>(value.playlistRevision));
    QJsonArray entries;
    for (const PlaylistEntry& entry : value.playlistEntries) {
        entries.append(build(entry));
    }
    object.insert(QStringLiteral("playlistEntries"), entries);
    return object;
}

QJsonObject build(const TimelineState& value) {
    QJsonObject object;
    object.insert(QStringLiteral("phase"), QString::fromLatin1(toString(value.phase)));
    object.insert(QStringLiteral("playing"), value.playing);
    object.insert(QStringLiteral("playbackId"), static_cast<double>(value.playbackId));
    object.insert(QStringLiteral("controlRev"), static_cast<double>(value.controlRev));
    object.insert(QStringLiteral("positionUs"), static_cast<double>(value.positionUs));
    object.insert(QStringLiteral("durationUs"), static_cast<double>(value.durationUs));
    object.insert(QStringLiteral("speedPermille"), static_cast<int>(value.speedPermille));
    object.insert(QStringLiteral("serverMonoUs"), static_cast<double>(value.serverMonoUs));
    object.insert(QStringLiteral("hostMonoUs"), static_cast<double>(value.hostMonoUs));
    object.insert(QStringLiteral("nextKeyframeUs"), static_cast<double>(value.nextKeyframeUs));
    object.insert(QStringLiteral("lastFramePtsUs"), static_cast<double>(value.lastFramePtsUs));
    object.insert(QStringLiteral("lastFramePresentServerUs"),
                  static_cast<double>(value.lastFramePresentServerUs));
    object.insert(QStringLiteral("sampleSeq"), static_cast<double>(value.sampleSeq));
    object.insert(QStringLiteral("presentedFrames"), static_cast<double>(value.presentedFrames));
    object.insert(QStringLiteral("droppedFrames"), static_cast<double>(value.droppedFrames));
    return object;
}

QJsonObject build(const ControlState& value) {
    QJsonObject object;
    object.insert(QStringLiteral("mode"), QString::fromLatin1(toString(value.mode)));
    object.insert(QStringLiteral("autoPlay"), value.autoPlay);
    object.insert(QStringLiteral("loopMode"), QString::fromLatin1(toString(value.loopMode)));
    object.insert(QStringLiteral("pending"), value.pending);
    object.insert(QStringLiteral("lastAction"), build(value.lastAction));
    return object;
}

QJsonObject build(const LightingRef& value) {
    QJsonObject object;
    object.insert(QStringLiteral("activeItemId"), QString::fromStdString(value.activeItemId));
    object.insert(QStringLiteral("activeLightingId"), QString::fromStdString(value.activeLightingId));
    object.insert(QStringLiteral("activeLightingHash"), QString::fromStdString(value.activeLightingHash));
    object.insert(QStringLiteral("timecodeOffsetUs"), static_cast<double>(value.timecodeOffsetUs));
    object.insert(QStringLiteral("resolved"), value.resolved);
    object.insert(QStringLiteral("detail"), QString::fromStdString(value.detail));
    return object;
}

QJsonObject build(const RoomState& value) {
    QJsonObject object;
    object.insert(QStringLiteral("revision"), static_cast<double>(value.revision));
    object.insert(QStringLiteral("generatedAtMs"), static_cast<double>(value.generatedAtMs));
    object.insert(QStringLiteral("source"), QString::fromLatin1(toString(value.source)));
    object.insert(QStringLiteral("room"), build(value.room));
    object.insert(QStringLiteral("media"), build(value.media));
    object.insert(QStringLiteral("timeline"), build(value.timeline));
    object.insert(QStringLiteral("control"), build(value.control));
    object.insert(QStringLiteral("lightingRef"), build(value.lightingRef));
    QJsonArray players;
    for (const PlayerState& player : value.players) {
        players.append(build(player));
    }
    object.insert(QStringLiteral("players"), players);
    object.insert(QStringLiteral("transfer"), build(value.transfer));
    return object;
}

QJsonObject build(const ServerInfo& value) {
    QJsonObject object;
    object.insert(QStringLiteral("listening"), value.listening);
    object.insert(QStringLiteral("bindAddress"), QString::fromStdString(value.bindAddress));
    object.insert(QStringLiteral("controlPort"), static_cast<int>(value.controlPort));
    object.insert(QStringLiteral("backupPort"), static_cast<int>(value.backupPort));
    object.insert(QStringLiteral("filePort"), static_cast<int>(value.filePort));
    object.insert(QStringLiteral("adminPort"), static_cast<int>(value.adminPort));
    object.insert(QStringLiteral("maxRooms"), static_cast<int>(value.maxRooms));
    object.insert(QStringLiteral("maxHostsPerRoom"), static_cast<int>(value.maxHostsPerRoom));
    object.insert(QStringLiteral("maxReplicasPerRoom"), static_cast<int>(value.maxReplicasPerRoom));
    object.insert(QStringLiteral("materialDir"), QString::fromStdString(value.materialDir));
    object.insert(QStringLiteral("connectionCount"), static_cast<double>(value.connectionCount));
    object.insert(QStringLiteral("sessionJoins"), static_cast<double>(value.sessionJoins));
    object.insert(QStringLiteral("sessionJoinRejected"),
                  static_cast<double>(value.sessionJoinRejected));
    object.insert(QStringLiteral("serverEpoch"), static_cast<double>(value.serverEpoch));
    return object;
}

QJsonObject build(const MaterialEntry& value) {
    QJsonObject object;
    object.insert(QStringLiteral("materialId"), QString::fromStdString(value.materialId));
    object.insert(QStringLiteral("materialName"), QString::fromStdString(value.materialName));
    object.insert(QStringLiteral("sha256"), QString::fromStdString(value.sha256));
    object.insert(QStringLiteral("sizeBytes"), static_cast<double>(value.sizeBytes));
    object.insert(QStringLiteral("durationUs"), static_cast<double>(value.durationUs));
    object.insert(QStringLiteral("inUse"), value.inUse);
    object.insert(QStringLiteral("online"), value.online);
    return object;
}

QJsonObject build(const MaterialLibraryState& value) {
    QJsonObject object;
    object.insert(QStringLiteral("revision"), static_cast<double>(value.revision));
    QJsonArray materials;
    for (const MaterialEntry& entry : value.materials) {
        materials.append(build(entry));
    }
    object.insert(QStringLiteral("materials"), materials);
    return object;
}

QJsonObject build(const LightingEntry& value) {
    QJsonObject object;
    object.insert(QStringLiteral("entryId"), QString::fromStdString(value.entryId));
    object.insert(QStringLiteral("name"), QString::fromStdString(value.name));
    object.insert(QStringLiteral("lightingId"), QString::fromStdString(value.lightingId));
    object.insert(QStringLiteral("fileName"), QString::fromStdString(value.fileName));
    object.insert(QStringLiteral("lightingHash"), QString::fromStdString(value.lightingHash));
    object.insert(QStringLiteral("sizeBytes"), static_cast<double>(value.sizeBytes));
    object.insert(QStringLiteral("frameRateX100"), static_cast<int>(value.frameRateX100));
    QJsonArray universes;
    for (std::uint16_t universe : value.universes) {
        universes.append(static_cast<int>(universe));
    }
    object.insert(QStringLiteral("universes"), universes);
    object.insert(QStringLiteral("totalFrames"), static_cast<double>(value.totalFrames));
    object.insert(QStringLiteral("durationUs"), static_cast<double>(value.durationUs));
    object.insert(QStringLiteral("mediaMaterialId"), QString::fromStdString(value.mediaMaterialId));
    object.insert(QStringLiteral("mediaMaterialHash"),
                  QString::fromStdString(value.mediaMaterialHash));
    object.insert(QStringLiteral("mediaFrameRateX100"),
                  static_cast<int>(value.mediaFrameRateX100));
    object.insert(QStringLiteral("mediaKind"), QString::fromLatin1(toString(value.mediaKind)));
    object.insert(QStringLiteral("timecodeOffsetUs"), static_cast<double>(value.timecodeOffsetUs));
    object.insert(QStringLiteral("stopPointUs"), static_cast<double>(value.stopPointUs));
    object.insert(QStringLiteral("valid"), value.valid);
    object.insert(QStringLiteral("detail"), QString::fromStdString(value.detail));
    object.insert(QStringLiteral("createdAtMs"), static_cast<double>(value.createdAtMs));
    object.insert(QStringLiteral("updatedAtMs"), static_cast<double>(value.updatedAtMs));
    return object;
}

QJsonObject build(const MediaLightingBinding& value) {
    QJsonObject object;
    object.insert(QStringLiteral("itemId"), QString::fromStdString(value.itemId));
    object.insert(QStringLiteral("materialId"), QString::fromStdString(value.materialId));
    object.insert(QStringLiteral("materialHash"), QString::fromStdString(value.materialHash));
    object.insert(QStringLiteral("lightingId"), QString::fromStdString(value.lightingId));
    object.insert(QStringLiteral("lightingHash"), QString::fromStdString(value.lightingHash));
    object.insert(QStringLiteral("timecodeOffsetUs"), static_cast<double>(value.timecodeOffsetUs));
    object.insert(QStringLiteral("mediaKind"), QString::fromLatin1(toString(value.mediaKind)));
    object.insert(QStringLiteral("mediaFrameRateX100"),
                  static_cast<int>(value.mediaFrameRateX100));
    return object;
}

QJsonObject build(const LightingLibraryState& value) {
    QJsonObject object;
    object.insert(QStringLiteral("revision"), static_cast<double>(value.revision));
    QJsonArray entries;
    for (const LightingEntry& entry : value.entries) {
        entries.append(build(entry));
    }
    object.insert(QStringLiteral("entries"), entries);
    QJsonArray bindings;
    for (const MediaLightingBinding& binding : value.bindings) {
        bindings.append(build(binding));
    }
    object.insert(QStringLiteral("bindings"), bindings);
    return object;
}

QJsonObject build(const SyncState& value) {
    QJsonObject object;
    object.insert(QStringLiteral("revision"), static_cast<double>(value.revision));
    object.insert(QStringLiteral("generatedAtMs"), static_cast<double>(value.generatedAtMs));
    object.insert(QStringLiteral("source"), QString::fromLatin1(toString(value.source)));
    object.insert(QStringLiteral("server"), build(value.server));
    object.insert(QStringLiteral("materials"), build(value.materials));
    object.insert(QStringLiteral("lighting"), build(value.lighting));
    QJsonArray rooms;
    for (const RoomState& room : value.rooms) {
        rooms.append(build(room));
    }
    object.insert(QStringLiteral("rooms"), rooms);
    return object;
}

// ---------- parsers ----------

bool parse(const QJsonObject& object, PlayerAction& value, std::string* error) {
    PlayerAction parsed = value;
    parsed.type = getEnum(object, "type", parsed.type, error);
    parsed.value = getU64(object, "value", parsed.value);
    parsed.operationId = getU64(object, "operationId", parsed.operationId);
    parsed.hostSeq = getU64(object, "hostSeq", parsed.hostSeq);
    parsed.commandId = getU64(object, "commandId", parsed.commandId);
    parsed.atMs = getU64(object, "atMs", parsed.atMs);
    parsed.result = getEnum(object, "result", parsed.result, error);
    value = parsed;
    return true;
}

bool parse(const QJsonObject& object, AudioState& value, std::string* error) {
    AudioState parsed = value;
    const std::uint64_t volume = getU64(object, "volume", parsed.volume);
    if (volume > 100) {
        setError(error, "audio.volume out of range");
        return false;
    }
    parsed.volume = static_cast<std::uint8_t>(volume);
    parsed.muted = getBool(object, "muted", parsed.muted);
    parsed.known = getBool(object, "known", parsed.known);
    parsed.supported = getBool(object, "supported", parsed.supported);
    value = parsed;
    return true;
}

bool parse(const QJsonObject& object, ReadinessState& value, std::string* error) {
    (void)error;
    ReadinessState parsed = value;
    parsed.firstFrameReady = getBool(object, "firstFrameReady", parsed.firstFrameReady);
    parsed.audioAvailable = getBool(object, "audioAvailable", parsed.audioAvailable);
    parsed.clockQualityOk = getBool(object, "clockQualityOk", parsed.clockQualityOk);
    value = parsed;
    return true;
}

bool parse(const QJsonObject& object, ClientConfig& value, std::string* error) {
    (void)error;
    ClientConfig parsed = value;
    parsed.serverHost = getString(object, "serverHost", parsed.serverHost);
    parsed.serverPort = getU16(object, "serverPort", parsed.serverPort);
    parsed.serverBackupPort = getU16(object, "serverBackupPort", parsed.serverBackupPort);
    parsed.filePort = getU16(object, "filePort", parsed.filePort);
    parsed.materialSourceDirectory =
        getString(object, "materialSourceDirectory", parsed.materialSourceDirectory);
    parsed.materialCacheDirectory =
        getString(object, "materialCacheDirectory", parsed.materialCacheDirectory);
    parsed.enableLighting = getBool(object, "enableLighting", parsed.enableLighting);
    parsed.lightingSourceDirectory =
        getString(object, "lightingSourceDirectory", parsed.lightingSourceDirectory);
    parsed.lightingCacheDirectory =
        getString(object, "lightingCacheDirectory", parsed.lightingCacheDirectory);
    const QJsonValue targets = object.value(QStringLiteral("lightingTargets"));
    if (targets.isArray()) {
        std::vector<LightingTargetConfig> list;
        for (const QJsonValue& item : targets.toArray()) {
            if (!item.isObject()) {
                continue;
            }
            const QJsonObject entry = item.toObject();
            LightingTargetConfig target;
            target.host = getString(entry, "host", target.host);
            target.port = getU16(entry, "port", target.port);
            list.push_back(std::move(target));
        }
        parsed.lightingTargets = std::move(list);
    }
    parsed.lightingDefaultPort =
        getU16(object, "lightingDefaultPort", parsed.lightingDefaultPort);
    parsed.dmxPortName = getString(object, "dmxPortName", parsed.dmxPortName);
    parsed.dmxBaudRate =
        static_cast<std::int32_t>(getI64(object, "dmxBaudRate", parsed.dmxBaudRate));
    parsed.dmxUniverse =
        static_cast<std::int32_t>(getI64(object, "dmxUniverse", parsed.dmxUniverse));
    parsed.blackoutOnStop = getBool(object, "blackoutOnStop", parsed.blackoutOnStop);
    parsed.timecodeEnabled = getBool(object, "timecodeEnabled", parsed.timecodeEnabled);
    parsed.timecodeIp = getString(object, "timecodeIp", parsed.timecodeIp);
    parsed.timecodePort = getU16(object, "timecodePort", parsed.timecodePort);
    const QJsonValue outputs = object.value(QStringLiteral("timecodeOutputs"));
    if (outputs.isArray()) {
        std::vector<std::string> list;
        for (const QJsonValue& item : outputs.toArray()) {
            if (item.isString()) {
                list.push_back(item.toString().toStdString());
            }
        }
        parsed.timecodeOutputs = std::move(list);
    }
    parsed.timecodeMidiDevice = static_cast<std::int32_t>(
        getI64(object, "timecodeMidiDevice", parsed.timecodeMidiDevice));
    parsed.manualSwitchEnabled =
        getBool(object, "manualSwitchEnabled", parsed.manualSwitchEnabled);
    parsed.replicaControlEnabled =
        getBool(object, "replicaControlEnabled", parsed.replicaControlEnabled);
    parsed.seekEnabled = getBool(object, "seekEnabled", parsed.seekEnabled);
    parsed.rateEnabled = getBool(object, "rateEnabled", parsed.rateEnabled);
    parsed.snapshotIntervalMs =
        getU32(object, "snapshotIntervalMs", parsed.snapshotIntervalMs);
    parsed.snapshotKeyframeTrigger =
        getBool(object, "snapshotKeyframeTrigger", parsed.snapshotKeyframeTrigger);
    parsed.pumpIntervalMs = getU32(object, "pumpIntervalMs", parsed.pumpIntervalMs);
    parsed.timecodeIntervalMs =
        getU32(object, "timecodeIntervalMs", parsed.timecodeIntervalMs);
    parsed.clockSyncIntervalMs =
        getU32(object, "clockSyncIntervalMs", parsed.clockSyncIntervalMs);
    parsed.videoDecode = getString(object, "videoDecode", parsed.videoDecode);
    value = parsed;
    return true;
}

bool parse(const QJsonObject& object, PlayerState& value, std::string* error) {
    PlayerState parsed = value;
    parsed.sessionId = getString(object, "sessionId", parsed.sessionId);
    const std::uint64_t slot = getU64(object, "slot", parsed.slot);
    if (slot > 255) {
        setError(error, "player.slot out of range");
        return false;
    }
    parsed.slot = static_cast<std::uint8_t>(slot);
    parsed.role = getEnum(object, "role", parsed.role, error);
    parsed.endpointGuid = getString(object, "endpointGuid", parsed.endpointGuid);
    parsed.name = getString(object, "name", parsed.name);
    parsed.mac = getString(object, "mac", parsed.mac);
    parsed.online = getBool(object, "online", parsed.online);
    parsed.generation = getU64(object, "generation", parsed.generation);
    parsed.protocolMinor = getU8(object, "protocolMinor", parsed.protocolMinor);
    if (object.value(QStringLiteral("audio")).isObject()) {
        if (!parse(object.value(QStringLiteral("audio")).toObject(), parsed.audio, error)) {
            return false;
        }
    }
    parsed.ready = getBool(object, "ready", parsed.ready);
    parsed.stopped = getBool(object, "stopped", parsed.stopped);
    if (object.value(QStringLiteral("readiness")).isObject()) {
        if (!parse(object.value(QStringLiteral("readiness")).toObject(), parsed.readiness, error)) {
            return false;
        }
    }
    parsed.clientState = getEnum(object, "clientState", parsed.clientState, error);
    parsed.lastError = getString(object, "lastError", parsed.lastError);
    if (object.value(QStringLiteral("lastAction")).isObject()) {
        if (!parse(object.value(QStringLiteral("lastAction")).toObject(), parsed.lastAction,
                   error)) {
            return false;
        }
    }
    if (object.value(QStringLiteral("config")).isObject()) {
        if (!parse(object.value(QStringLiteral("config")).toObject(), parsed.config, error)) {
            return false;
        }
    }
    value = parsed;
    return true;
}

bool parse(const QJsonObject& object, TransferState& value, std::string* error) {
    TransferState parsed = value;
    parsed.state = getEnum(object, "state", parsed.state, error);
    parsed.bytesDone = getU64(object, "bytesDone", parsed.bytesDone);
    parsed.bytesTotal = getU64(object, "bytesTotal", parsed.bytesTotal);
    parsed.bytesPerSec = getU64(object, "bytesPerSec", parsed.bytesPerSec);
    parsed.text = getString(object, "text", parsed.text);
    value = parsed;
    return true;
}

bool parse(const QJsonObject& object, RoomIdentity& value, std::string* error) {
    (void)error;
    RoomIdentity parsed = value;
    parsed.roomId = getU64(object, "roomId", parsed.roomId);
    parsed.epoch = getU64(object, "epoch", parsed.epoch);
    parsed.serverEpoch = getU64(object, "serverEpoch", parsed.serverEpoch);
    parsed.roomGuid = getString(object, "roomGuid", parsed.roomGuid);
    parsed.nodeId = getString(object, "nodeId", parsed.nodeId);
    parsed.host = getString(object, "host", parsed.host);
    parsed.port = getU16(object, "port", parsed.port);
    value = parsed;
    return true;
}

bool parse(const QJsonObject& object, PlaylistEntry& value, std::string* error) {
    (void)error;
    PlaylistEntry parsed = value;
    parsed.materialId = getString(object, "materialId", parsed.materialId);
    parsed.materialHash = getString(object, "materialHash", parsed.materialHash);
    value = parsed;
    return true;
}

bool parse(const QJsonObject& object, MediaState& value, std::string* error) {
    MediaState parsed = value;
    parsed.hasMaterial = getBool(object, "hasMaterial", parsed.hasMaterial);
    parsed.materialId = getString(object, "materialId", parsed.materialId);
    parsed.materialName = getString(object, "materialName", parsed.materialName);
    parsed.materialHash = getString(object, "materialHash", parsed.materialHash);
    parsed.sizeBytes = getU64(object, "sizeBytes", parsed.sizeBytes);
    parsed.durationUs = getU64(object, "durationUs", parsed.durationUs);
    parsed.playlistIndex = getU32(object, "playlistIndex", parsed.playlistIndex);
    parsed.playlistRevision = getU32(object, "playlistRevision", parsed.playlistRevision);
    const QJsonValue entries = object.value(QStringLiteral("playlistEntries"));
    if (entries.isArray()) {
        std::vector<PlaylistEntry> list;
        for (const QJsonValue& item : entries.toArray()) {
            if (!item.isObject()) {
                setError(error, "media.playlistEntries item must be object");
                return false;
            }
            PlaylistEntry entry;
            if (!parse(item.toObject(), entry, error)) {
                return false;
            }
            list.push_back(std::move(entry));
        }
        parsed.playlistEntries = std::move(list);
    }
    value = parsed;
    return true;
}

bool parse(const QJsonObject& object, TimelineState& value, std::string* error) {
    TimelineState parsed = value;
    parsed.phase = getEnum(object, "phase", parsed.phase, error);
    parsed.playing = getBool(object, "playing", parsed.playing);
    parsed.playbackId = getU64(object, "playbackId", parsed.playbackId);
    parsed.controlRev = getU32(object, "controlRev", parsed.controlRev);
    parsed.positionUs = getU64(object, "positionUs", parsed.positionUs);
    parsed.durationUs = getU64(object, "durationUs", parsed.durationUs);
    parsed.speedPermille = getU16(object, "speedPermille", parsed.speedPermille);
    parsed.serverMonoUs = getU64(object, "serverMonoUs", parsed.serverMonoUs);
    parsed.hostMonoUs = getU64(object, "hostMonoUs", parsed.hostMonoUs);
    parsed.nextKeyframeUs = getU64(object, "nextKeyframeUs", parsed.nextKeyframeUs);
    parsed.lastFramePtsUs = getU64(object, "lastFramePtsUs", parsed.lastFramePtsUs);
    parsed.lastFramePresentServerUs =
        getU64(object, "lastFramePresentServerUs", parsed.lastFramePresentServerUs);
    parsed.sampleSeq = getU32(object, "sampleSeq", parsed.sampleSeq);
    parsed.presentedFrames = getU64(object, "presentedFrames", parsed.presentedFrames);
    parsed.droppedFrames = getU64(object, "droppedFrames", parsed.droppedFrames);
    value = parsed;
    return true;
}

bool parse(const QJsonObject& object, ControlState& value, std::string* error) {
    ControlState parsed = value;
    parsed.mode = getEnum(object, "mode", parsed.mode, error);
    parsed.autoPlay = getBool(object, "autoPlay", parsed.autoPlay);
    parsed.loopMode = getEnum(object, "loopMode", parsed.loopMode, error);
    parsed.pending = getBool(object, "pending", parsed.pending);
    if (object.value(QStringLiteral("lastAction")).isObject()) {
        if (!parse(object.value(QStringLiteral("lastAction")).toObject(), parsed.lastAction,
                   error)) {
            return false;
        }
    }
    value = parsed;
    return true;
}

bool parse(const QJsonObject& object, LightingRef& value, std::string* error) {
    (void)error;
    LightingRef parsed = value;
    parsed.activeItemId = getString(object, "activeItemId", parsed.activeItemId);
    parsed.activeLightingId = getString(object, "activeLightingId", parsed.activeLightingId);
    parsed.activeLightingHash = getString(object, "activeLightingHash", parsed.activeLightingHash);
    parsed.timecodeOffsetUs = getU64(object, "timecodeOffsetUs", parsed.timecodeOffsetUs);
    parsed.resolved = getBool(object, "resolved", parsed.resolved);
    parsed.detail = getString(object, "detail", parsed.detail);
    value = parsed;
    return true;
}

bool parse(const QJsonObject& object, RoomState& value, std::string* error) {
    RoomState parsed = value;
    parsed.revision = getU64(object, "revision", parsed.revision);
    parsed.generatedAtMs = getU64(object, "generatedAtMs", parsed.generatedAtMs);
    parsed.source = getEnum(object, "source", parsed.source, error);
    if (object.value(QStringLiteral("room")).isObject()) {
        if (!parse(object.value(QStringLiteral("room")).toObject(), parsed.room, error)) {
            return false;
        }
    }
    if (object.value(QStringLiteral("media")).isObject()) {
        if (!parse(object.value(QStringLiteral("media")).toObject(), parsed.media, error)) {
            return false;
        }
    }
    if (object.value(QStringLiteral("timeline")).isObject()) {
        if (!parse(object.value(QStringLiteral("timeline")).toObject(), parsed.timeline, error)) {
            return false;
        }
    }
    if (object.value(QStringLiteral("control")).isObject()) {
        if (!parse(object.value(QStringLiteral("control")).toObject(), parsed.control, error)) {
            return false;
        }
    }
    if (object.value(QStringLiteral("lightingRef")).isObject()) {
        if (!parse(object.value(QStringLiteral("lightingRef")).toObject(), parsed.lightingRef,
                   error)) {
            return false;
        }
    }
    const QJsonValue players = object.value(QStringLiteral("players"));
    if (players.isArray()) {
        std::vector<PlayerState> list;
        for (const QJsonValue& item : players.toArray()) {
            if (!item.isObject()) {
                setError(error, "room.players item must be object");
                return false;
            }
            PlayerState player;
            if (!parse(item.toObject(), player, error)) {
                return false;
            }
            list.push_back(std::move(player));
        }
        parsed.players = std::move(list);
    }
    if (object.value(QStringLiteral("transfer")).isObject()) {
        if (!parse(object.value(QStringLiteral("transfer")).toObject(), parsed.transfer, error)) {
            return false;
        }
    }
    value = parsed;
    return true;
}

bool parse(const QJsonObject& object, ServerInfo& value, std::string* error) {
    (void)error;
    ServerInfo parsed = value;
    parsed.listening = getBool(object, "listening", parsed.listening);
    parsed.bindAddress = getString(object, "bindAddress", parsed.bindAddress);
    parsed.controlPort = getU16(object, "controlPort", parsed.controlPort);
    parsed.backupPort = getU16(object, "backupPort", parsed.backupPort);
    parsed.filePort = getU16(object, "filePort", parsed.filePort);
    parsed.adminPort = getU16(object, "adminPort", parsed.adminPort);
    parsed.maxRooms = getU16(object, "maxRooms", parsed.maxRooms);
    parsed.maxHostsPerRoom = getU16(object, "maxHostsPerRoom", parsed.maxHostsPerRoom);
    parsed.maxReplicasPerRoom = getU16(object, "maxReplicasPerRoom", parsed.maxReplicasPerRoom);
    parsed.materialDir = getString(object, "materialDir", parsed.materialDir);
    parsed.connectionCount = getU64(object, "connectionCount", parsed.connectionCount);
    parsed.sessionJoins = getU64(object, "sessionJoins", parsed.sessionJoins);
    parsed.sessionJoinRejected =
        getU64(object, "sessionJoinRejected", parsed.sessionJoinRejected);
    parsed.serverEpoch = getU64(object, "serverEpoch", parsed.serverEpoch);
    value = parsed;
    return true;
}

bool parse(const QJsonObject& object, MaterialEntry& value, std::string* error) {
    (void)error;
    MaterialEntry parsed = value;
    parsed.materialId = getString(object, "materialId", parsed.materialId);
    parsed.materialName = getString(object, "materialName", parsed.materialName);
    parsed.sha256 = getString(object, "sha256", parsed.sha256);
    parsed.sizeBytes = getU64(object, "sizeBytes", parsed.sizeBytes);
    parsed.durationUs = getU64(object, "durationUs", parsed.durationUs);
    parsed.inUse = getBool(object, "inUse", parsed.inUse);
    parsed.online = getBool(object, "online", parsed.online);
    value = parsed;
    return true;
}

bool parse(const QJsonObject& object, MaterialLibraryState& value, std::string* error) {
    MaterialLibraryState parsed = value;
    parsed.revision = getU64(object, "revision", parsed.revision);
    const QJsonValue materials = object.value(QStringLiteral("materials"));
    if (materials.isArray()) {
        std::vector<MaterialEntry> list;
        for (const QJsonValue& item : materials.toArray()) {
            if (!item.isObject()) {
                setError(error, "materials.materials item must be object");
                return false;
            }
            MaterialEntry entry;
            if (!parse(item.toObject(), entry, error)) {
                return false;
            }
            list.push_back(std::move(entry));
        }
        parsed.materials = std::move(list);
    }
    value = parsed;
    return true;
}

bool parse(const QJsonObject& object, LightingEntry& value, std::string* error) {
    LightingEntry parsed = value;
    parsed.entryId = getString(object, "entryId", parsed.entryId);
    parsed.name = getString(object, "name", parsed.name);
    parsed.lightingId = getString(object, "lightingId", parsed.lightingId);
    parsed.fileName = getString(object, "fileName", parsed.fileName);
    parsed.lightingHash = getString(object, "lightingHash", parsed.lightingHash);
    parsed.sizeBytes = getU64(object, "sizeBytes", parsed.sizeBytes);
    parsed.frameRateX100 = getU16(object, "frameRateX100", parsed.frameRateX100);
    const QJsonValue universes = object.value(QStringLiteral("universes"));
    if (universes.isArray()) {
        std::vector<std::uint16_t> list;
        for (const QJsonValue& item : universes.toArray()) {
            if (!item.isDouble()) {
                setError(error, "lightingEntry.universes item must be number");
                return false;
            }
            const int universe = item.toInt();
            if (universe < 0 || universe > 65535) {
                setError(error, "lightingEntry.universes out of range");
                return false;
            }
            list.push_back(static_cast<std::uint16_t>(universe));
        }
        parsed.universes = std::move(list);
    }
    parsed.totalFrames = getU32(object, "totalFrames", parsed.totalFrames);
    parsed.durationUs = getU64(object, "durationUs", parsed.durationUs);
    parsed.mediaMaterialId = getString(object, "mediaMaterialId", parsed.mediaMaterialId);
    parsed.mediaMaterialHash = getString(object, "mediaMaterialHash", parsed.mediaMaterialHash);
    parsed.mediaFrameRateX100 = getU16(object, "mediaFrameRateX100", parsed.mediaFrameRateX100);
    parsed.mediaKind = getEnum(object, "mediaKind", parsed.mediaKind, error);
    parsed.timecodeOffsetUs = getI64(object, "timecodeOffsetUs", parsed.timecodeOffsetUs);
    parsed.stopPointUs = getI64(object, "stopPointUs", parsed.stopPointUs);
    parsed.valid = getBool(object, "valid", parsed.valid);
    parsed.detail = getString(object, "detail", parsed.detail);
    parsed.createdAtMs = getI64(object, "createdAtMs", parsed.createdAtMs);
    parsed.updatedAtMs = getI64(object, "updatedAtMs", parsed.updatedAtMs);
    value = parsed;
    return true;
}

bool parse(const QJsonObject& object, MediaLightingBinding& value, std::string* error) {
    MediaLightingBinding parsed = value;
    parsed.itemId = getString(object, "itemId", parsed.itemId);
    parsed.materialId = getString(object, "materialId", parsed.materialId);
    parsed.materialHash = getString(object, "materialHash", parsed.materialHash);
    parsed.lightingId = getString(object, "lightingId", parsed.lightingId);
    parsed.lightingHash = getString(object, "lightingHash", parsed.lightingHash);
    parsed.timecodeOffsetUs = getU64(object, "timecodeOffsetUs", parsed.timecodeOffsetUs);
    parsed.mediaKind = getEnum(object, "mediaKind", parsed.mediaKind, error);
    parsed.mediaFrameRateX100 = getU16(object, "mediaFrameRateX100", parsed.mediaFrameRateX100);
    value = parsed;
    return true;
}

bool parse(const QJsonObject& object, LightingLibraryState& value, std::string* error) {
    LightingLibraryState parsed = value;
    parsed.revision = getU64(object, "revision", parsed.revision);
    const QJsonValue entries = object.value(QStringLiteral("entries"));
    if (entries.isArray()) {
        std::vector<LightingEntry> list;
        for (const QJsonValue& item : entries.toArray()) {
            if (!item.isObject()) {
                setError(error, "lighting.entries item must be object");
                return false;
            }
            LightingEntry entry;
            if (!parse(item.toObject(), entry, error)) {
                return false;
            }
            list.push_back(std::move(entry));
        }
        parsed.entries = std::move(list);
    }
    const QJsonValue bindings = object.value(QStringLiteral("bindings"));
    if (bindings.isArray()) {
        std::vector<MediaLightingBinding> list;
        for (const QJsonValue& item : bindings.toArray()) {
            if (!item.isObject()) {
                setError(error, "lighting.bindings item must be object");
                return false;
            }
            MediaLightingBinding binding;
            if (!parse(item.toObject(), binding, error)) {
                return false;
            }
            list.push_back(std::move(binding));
        }
        parsed.bindings = std::move(list);
    }
    value = parsed;
    return true;
}

bool parse(const QJsonObject& object, SyncState& value, std::string* error) {
    SyncState parsed = value;
    parsed.revision = getU64(object, "revision", parsed.revision);
    parsed.generatedAtMs = getU64(object, "generatedAtMs", parsed.generatedAtMs);
    parsed.source = getEnum(object, "source", parsed.source, error);
    if (object.value(QStringLiteral("server")).isObject()) {
        if (!parse(object.value(QStringLiteral("server")).toObject(), parsed.server, error)) {
            return false;
        }
    }
    if (object.value(QStringLiteral("materials")).isObject()) {
        if (!parse(object.value(QStringLiteral("materials")).toObject(), parsed.materials, error)) {
            return false;
        }
    }
    if (object.value(QStringLiteral("lighting")).isObject()) {
        if (!parse(object.value(QStringLiteral("lighting")).toObject(), parsed.lighting, error)) {
            return false;
        }
    }
    const QJsonValue rooms = object.value(QStringLiteral("rooms"));
    if (rooms.isArray()) {
        std::vector<RoomState> list;
        for (const QJsonValue& item : rooms.toArray()) {
            if (!item.isObject()) {
                setError(error, "syncState.rooms item must be object");
                return false;
            }
            RoomState room;
            if (!parse(item.toObject(), room, error)) {
                return false;
            }
            list.push_back(std::move(room));
        }
        parsed.rooms = std::move(list);
    }
    value = parsed;
    return true;
}

template <typename Type>
bool fromJsonImpl(std::string_view text, const char* part, Type& value, std::string* error) {
    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(toBytes(text), &parseError);
    if (parseError.error != QJsonParseError::NoError) {
        setError(error, "json parse error: " + parseError.errorString().toStdString());
        return false;
    }
    if (!document.isObject()) {
        setError(error, "json root must be an object");
        return false;
    }
    const QJsonObject object = document.object();
    if (object.contains(QStringLiteral("part")) &&
        object.value(QStringLiteral("part")).toString() != QString::fromLatin1(part)) {
        setError(error, "json part mismatch");
        return false;
    }
    if (object.contains(QStringLiteral("schemaVersion")) &&
        object.value(QStringLiteral("schemaVersion")).toInt(1) != 1) {
        setError(error, "unsupported schemaVersion");
        return false;
    }
    Type parsed = value;
    if (!parse(object, parsed, error)) {
        return false;
    }
    value = parsed;
    return true;
}

} // namespace

#define SP_DEFINE_JSON(Type)                                                              \
    std::string Type::toJsonBody() const { return dump(build(*this)); }                   \
    std::string Type::toJson() const { return dump(envelope(kPart, build(*this))); }      \
    bool Type::fromJson(std::string_view text, std::string* error) {                      \
        return fromJsonImpl(text, kPart, *this, error);                                   \
    }

SP_DEFINE_JSON(PlayerAction)
SP_DEFINE_JSON(AudioState)
SP_DEFINE_JSON(ReadinessState)
SP_DEFINE_JSON(ClientConfig)
SP_DEFINE_JSON(PlayerState)
SP_DEFINE_JSON(TransferState)
SP_DEFINE_JSON(RoomIdentity)
SP_DEFINE_JSON(PlaylistEntry)
SP_DEFINE_JSON(MediaState)
SP_DEFINE_JSON(TimelineState)
SP_DEFINE_JSON(ControlState)
SP_DEFINE_JSON(LightingRef)
SP_DEFINE_JSON(RoomState)
SP_DEFINE_JSON(ServerInfo)
SP_DEFINE_JSON(MaterialEntry)
SP_DEFINE_JSON(MaterialLibraryState)
SP_DEFINE_JSON(LightingEntry)
SP_DEFINE_JSON(MediaLightingBinding)
SP_DEFINE_JSON(LightingLibraryState)
SP_DEFINE_JSON(SyncState)

#undef SP_DEFINE_JSON

} // namespace syncplayer::model
