#include "SyncStateMapper.h"

#include <algorithm>
#include <chrono>
#include <string>

namespace syncplayer::servercore {
namespace {

constexpr std::uint8_t kUnassignedSlot = 255;

std::uint64_t nowMs()
{
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
}

std::string guidString(const protocol::Guid& guid)
{
    const std::string hex = protocol::guidToHex(guid);
    if (hex.size() != 32) {
        return hex;
    }
    return hex.substr(0, 8) + "-" + hex.substr(8, 4) + "-" + hex.substr(12, 4) +
        "-" + hex.substr(16, 4) + "-" + hex.substr(20);
}

std::string baseName(const std::string& fileName)
{
    const std::string::size_type dot = fileName.find_last_of('.');
    return dot == std::string::npos ? fileName : fileName.substr(0, dot);
}

const protocol::RoomMemberInfo* findMember(const RoomView& room,
                                           const protocol::Guid& sessionId)
{
    for (const protocol::RoomMemberInfo& member : room.members) {
        if (member.sessionId == sessionId) {
            return &member;
        }
    }
    return nullptr;
}

model::LoopMode loopModeFrom(std::uint8_t value)
{
    switch (value) {
    case 0:
        return model::LoopMode::Sequential;
    case 2:
        return model::LoopMode::Single;
    default:
        return model::LoopMode::List;
    }
}

model::MediaKind mediaKindFrom(lighting::MediaKind kind)
{
    return kind == lighting::MediaKind::Audio ? model::MediaKind::Audio
                                              : model::MediaKind::Video;
}

// 灯光文件清单里按文件名（含/不含扩展名）查 SHA-256 与大小。
const fileserver::MaterialEntry* findLightingFile(
    const std::vector<fileserver::MaterialEntry>& files,
    const std::string& fileName)
{
    const std::string base = baseName(fileName);
    for (const fileserver::MaterialEntry& entry : files) {
        if (entry.materialId == fileName || entry.materialId == base) {
            return &entry;
        }
    }
    return nullptr;
}

// 关联表里按素材 id 找第一条绑定（条目级展示用；唯一性判定仍走 findForPrepare）。
const lighting::LightingBinding* findBindingByMaterial(
    const lighting::LightingBindingStore& bindings,
    const std::string& materialId)
{
    for (const lighting::LightingBinding& binding : bindings.entries()) {
        if (binding.materialId == materialId) {
            return &binding;
        }
    }
    return nullptr;
}

model::PlayerState mapPlayer(const SessionView& session, const RoomView& room)
{
    model::PlayerState player;
    player.sessionId = guidString(session.sessionId);
    player.role = static_cast<model::Role>(session.role);
    player.name = session.name.toStdString();
    player.mac = session.mac.toStdString();
    player.online = session.online;
    player.generation = session.generation;
    player.protocolMinor = static_cast<std::uint8_t>(session.protocolMinor);
    player.audio.volume =
        static_cast<std::uint8_t>(std::clamp(session.volume, 0, 100));
    player.audio.muted = session.muted;
    player.audio.known = session.volumeKnown;
    player.audio.supported = session.volumeSupported;
    player.clientState = session.online ? model::ClientState::Connected
                                        : model::ClientState::Idle;
    if (!session.configJson.empty()) {
        std::string configError;
        player.config.fromJson(session.configJson, &configError);
    }

    const protocol::RoomMemberInfo* member = findMember(room, session.sessionId);
    player.slot = member != nullptr ? member->slot : kUnassignedSlot;
    player.ready = member != nullptr && member->ready;
    player.stopped = member != nullptr && member->stopped;
    return player;
}

} // namespace

model::RoomState mapRoomState(const RoomView& room,
                              const std::vector<SessionView>& sessions,
                              std::uint64_t serverEpoch,
                              const lighting::LightingBindingStore* lightingBindings)
{
    model::RoomState state;
    state.schemaVersion = 1;
    state.revision = room.epoch;
    state.generatedAtMs = nowMs();
    state.source = model::Source::Server;

    state.room.roomId = room.roomId;
    state.room.epoch = room.epoch;
    state.room.serverEpoch = serverEpoch;

    state.media.hasMaterial = room.hasMaterial;
    state.media.materialId = room.materialId.toStdString();
    state.media.materialName = state.media.materialId;
    state.media.materialHash = room.materialHash.toStdString();
    state.media.sizeBytes = room.materialSizeBytes > 0
        ? static_cast<std::uint64_t>(room.materialSizeBytes)
        : 0;

    state.timeline.phase = static_cast<model::Phase>(room.phase);
    state.timeline.playing = room.playing;
    state.timeline.playbackId = room.playbackId;
    state.timeline.positionUs = room.positionUs;
    state.timeline.speedPermille = 1000;

    state.control.mode = model::ControlMode::SyncLock;
    state.control.loopMode = loopModeFrom(room.playlistLoop);

    if (room.hasMaterial && lightingBindings != nullptr) {
        const lighting::LightingBinding* binding = lightingBindings->findForPrepare(
            room.materialId.toStdString(), room.materialHash.toStdString());
        if (binding != nullptr) {
            state.lightingRef.activeItemId = binding->itemId;
            state.lightingRef.activeLightingId = binding->lightingId;
            state.lightingRef.activeLightingHash = binding->lightingHash;
            state.lightingRef.timecodeOffsetUs = binding->timecodeOffsetUs;
            state.lightingRef.resolved = true;
        } else {
            state.lightingRef.resolved = false;
            state.lightingRef.detail = "未解析到唯一灯光绑定";
        }
    }

    state.players.reserve(sessions.size());
    for (const SessionView& session : sessions) {
        if (session.roomId != room.roomId) {
            continue;
        }
        state.players.push_back(mapPlayer(session, room));
    }
    return state;
}

model::LightingLibraryState mapLightingLibrary(const SyncStateInputs& inputs)
{
    model::LightingLibraryState state;
    state.revision = inputs.lightingRevision;

    if (inputs.lightingEntries != nullptr) {
        state.entries.reserve(inputs.lightingEntries->size());
        for (const protocol::LightingLibraryEntry& source : *inputs.lightingEntries) {
            model::LightingEntry entry;
            entry.entryId = source.fileName;
            entry.name = source.name;
            entry.lightingId = source.fileName;
            entry.fileName = source.fileName;
            entry.frameRateX100 = source.frameRateX100;
            entry.universes = source.universes;
            entry.durationUs = source.durationUs;
            entry.mediaMaterialId = source.materialId;
            entry.stopPointUs = source.stopPointUs;
            entry.valid = !source.fileName.empty();

            if (inputs.lightingFiles != nullptr) {
                if (const fileserver::MaterialEntry* file =
                        findLightingFile(*inputs.lightingFiles, source.fileName)) {
                    entry.lightingHash = file->sha256;
                    entry.sizeBytes = file->sizeBytes;
                }
            }
            if (inputs.lightingBindings != nullptr) {
                const lighting::LightingBinding* binding =
                    findBindingByMaterial(*inputs.lightingBindings, source.materialId);
                if (binding != nullptr) {
                    if (entry.lightingHash.empty()) {
                        entry.lightingHash = binding->lightingHash;
                    }
                    entry.mediaMaterialHash = binding->materialHash;
                    entry.mediaFrameRateX100 = binding->mediaFrameRateX100;
                    entry.mediaKind = mediaKindFrom(binding->mediaKind);
                    entry.timecodeOffsetUs =
                        static_cast<std::int64_t>(binding->timecodeOffsetUs);
                }
            }
            state.entries.push_back(std::move(entry));
        }
    }

    if (inputs.lightingBindings != nullptr) {
        const std::vector<lighting::LightingBinding>& bindings =
            inputs.lightingBindings->entries();
        state.bindings.reserve(bindings.size());
        for (const lighting::LightingBinding& source : bindings) {
            model::MediaLightingBinding binding;
            binding.itemId = source.itemId;
            binding.materialId = source.materialId;
            binding.materialHash = source.materialHash;
            binding.lightingId = source.lightingId;
            binding.lightingHash = source.lightingHash;
            binding.timecodeOffsetUs = source.timecodeOffsetUs;
            binding.mediaKind = mediaKindFrom(source.mediaKind);
            binding.mediaFrameRateX100 = source.mediaFrameRateX100;
            state.bindings.push_back(std::move(binding));
        }
    }
    return state;
}

model::SyncState buildSyncState(const SyncStateInputs& inputs)
{
    model::SyncState state;
    state.schemaVersion = 1;
    state.revision = inputs.revision;
    state.generatedAtMs = inputs.generatedAtMs != 0 ? inputs.generatedAtMs : nowMs();
    state.source = model::Source::Server;

    if (inputs.view != nullptr) {
        const ServerViewData& view = *inputs.view;
        state.server.listening = view.listening;
        state.server.bindAddress = view.bindAddress.toStdString();
        state.server.controlPort = view.controlPort;
        state.server.backupPort = view.backupPort;
        state.server.filePort = view.filePort;
        state.server.adminPort = view.adminPort;
        state.server.maxRooms = view.maxRooms;
        state.server.maxHostsPerRoom = view.maxHostsPerRoom;
        state.server.maxReplicasPerRoom = view.maxReplicasPerRoom;
        state.server.materialDir = view.materialDir.toStdString();
        state.server.connectionCount = view.connectionCount;
        state.server.sessionJoins = view.sessionCounts.joins;
        state.server.sessionJoinRejected = view.sessionCounts.joinRejected;
        state.server.serverEpoch = inputs.serverEpoch;

        state.materials.revision = view.materialRevision;
        state.materials.materials.reserve(view.materials.size());
        for (const MaterialView& material : view.materials) {
            model::MaterialEntry entry;
            entry.materialId = material.materialId.toStdString();
            entry.materialName = entry.materialId;
            entry.sha256 = material.sha256.toStdString();
            entry.sizeBytes = material.sizeBytes;
            entry.inUse = material.inUse;
            entry.online = true;
            state.materials.materials.push_back(std::move(entry));
        }

        state.rooms.reserve(view.rooms.size());
        for (const RoomView& room : view.rooms) {
            state.rooms.push_back(mapRoomState(room, view.sessions, inputs.serverEpoch,
                                               inputs.lightingBindings));
        }
    }

    state.lighting = mapLightingLibrary(inputs);
    return state;
}

} // namespace syncplayer::servercore
