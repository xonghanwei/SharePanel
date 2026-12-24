#include "syncplayer/model/SyncState.h"

#include <iostream>
#include <string>

namespace {

bool check(bool condition, const char* message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        return false;
    }
    return true;
}

syncplayer::model::SyncState makeState() {
    using namespace syncplayer::model;
    SyncState state;
    state.revision = 88;
    state.generatedAtMs = 1764681600123ULL;
    state.source = Source::Server;

    state.server.listening = true;
    state.server.bindAddress = "0.0.0.0";
    state.server.controlPort = 9500;
    state.server.backupPort = 9501;
    state.server.filePort = 9600;
    state.server.adminPort = 9700;
    state.server.maxRooms = 4;
    state.server.maxHostsPerRoom = 1;
    state.server.maxReplicasPerRoom = 8;
    state.server.materialDir = "D:/SyncPlayer/materials";
    state.server.connectionCount = 3;
    state.server.sessionJoins = 12;
    state.server.sessionJoinRejected = 1;
    state.server.serverEpoch = 17;

    state.materials.revision = 5;
    MaterialEntry material;
    material.materialId = "demo-4k.mp4";
    material.materialName = "demo-4k.mp4";
    material.sha256 = "9f86d081884c7d659a2feaa0c55ad015";
    material.sizeBytes = 734003200;
    material.durationUs = 60000000;
    material.inUse = true;
    material.online = true;
    state.materials.materials.push_back(material);

    state.lighting.revision = 12;
    LightingEntry light;
    light.entryId = "lt-001";
    light.name = "开场灯光";
    light.lightingId = "demo-lights.artrec";
    light.fileName = "demo-lights.artrec";
    light.lightingHash = "3a7bd3e2360a3d29eea436fcfb7e44c7";
    light.sizeBytes = 1048576;
    light.frameRateX100 = 3000;
    light.universes = {1, 2};
    light.totalFrames = 1800;
    light.durationUs = 60000000;
    light.mediaMaterialId = "demo-4k.mp4";
    light.mediaMaterialHash = material.sha256;
    light.mediaFrameRateX100 = 3000;
    light.mediaKind = MediaKind::Video;
    light.timecodeOffsetUs = 0;
    light.stopPointUs = 60000000;
    light.valid = true;
    light.createdAtMs = 1764600000000LL;
    light.updatedAtMs = 1764600000000LL;
    state.lighting.entries.push_back(light);

    MediaLightingBinding binding;
    binding.itemId = "cue-001";
    binding.materialId = material.materialId;
    binding.materialHash = material.sha256;
    binding.lightingId = light.lightingId;
    binding.lightingHash = light.lightingHash;
    binding.timecodeOffsetUs = 0;
    binding.mediaKind = MediaKind::Video;
    binding.mediaFrameRateX100 = 3000;
    state.lighting.bindings.push_back(binding);

    RoomState room;
    room.revision = 42;
    room.generatedAtMs = 1764681600123ULL;
    room.source = Source::Server;
    room.room.roomId = 2;
    room.room.epoch = 3;
    room.room.serverEpoch = 17;
    room.room.roomGuid = "3f2a9c1e-7b4d-4e2a-9f10-6b8d5c2a1e77";
    room.room.nodeId = "node-a";
    room.room.host = "192.168.1.10";
    room.room.port = 9500;

    room.media.hasMaterial = true;
    room.media.materialId = material.materialId;
    room.media.materialName = material.materialName;
    room.media.materialHash = material.sha256;
    room.media.sizeBytes = material.sizeBytes;
    room.media.durationUs = material.durationUs;
    room.media.playlistIndex = 0;
    room.media.playlistRevision = 5;
    PlaylistEntry listEntry;
    listEntry.materialId = material.materialId;
    listEntry.materialHash = material.sha256;
    room.media.playlistEntries.push_back(listEntry);

    room.timeline.phase = Phase::Playing;
    room.timeline.playing = true;
    room.timeline.playbackId = 7;
    room.timeline.controlRev = 12;
    room.timeline.positionUs = 12345678;
    room.timeline.durationUs = 60000000;
    room.timeline.speedPermille = 1000;
    room.timeline.serverMonoUs = 987654321000ULL;
    room.timeline.hostMonoUs = 987654322000ULL;
    room.timeline.nextKeyframeUs = 13000000;
    room.timeline.lastFramePtsUs = 12330000;
    room.timeline.lastFramePresentServerUs = 987654320000ULL;
    room.timeline.sampleSeq = 128;
    room.timeline.presentedFrames = 300;
    room.timeline.droppedFrames = 2;

    room.control.mode = ControlMode::SyncLock;
    room.control.autoPlay = false;
    room.control.loopMode = LoopMode::List;
    room.control.pending = false;
    room.control.lastAction.type = ActionType::Seek;
    room.control.lastAction.value = 12345678;
    room.control.lastAction.operationId = 31;
    room.control.lastAction.hostSeq = 9;
    room.control.lastAction.commandId = 0;
    room.control.lastAction.atMs = 1764681599000ULL;
    room.control.lastAction.result = ActionResult::Committed;

    room.lightingRef.activeItemId = binding.itemId;
    room.lightingRef.activeLightingId = binding.lightingId;
    room.lightingRef.activeLightingHash = binding.lightingHash;
    room.lightingRef.timecodeOffsetUs = 0;
    room.lightingRef.resolved = true;

    PlayerState player;
    player.sessionId = "3f2a9c1e-7b4d-4e2a-9f10-6b8d5c2a1e77";
    player.slot = 1;
    player.role = Role::Host;
    player.endpointGuid = "a1b2c3d4-e5f6-4a7b-8c9d-0e1f2a3b4c5d";
    player.name = "A1";
    player.mac = "aa:bb:cc:dd:ee:ff";
    player.online = true;
    player.generation = 4;
    player.protocolMinor = 9;
    player.audio.volume = 80;
    player.audio.muted = false;
    player.audio.known = true;
    player.audio.supported = true;
    player.ready = true;
    player.stopped = false;
    player.readiness.firstFrameReady = true;
    player.readiness.audioAvailable = true;
    player.readiness.clockQualityOk = true;
    player.clientState = ClientState::Ready;
    player.lastAction.type = ActionType::None;
    player.lastAction.result = ActionResult::None;
    player.config.serverHost = "192.168.1.10";
    player.config.serverPort = 9500;
    player.config.serverBackupPort = 9501;
    player.config.filePort = 9600;
    player.config.materialSourceDirectory = "D:/SyncPlayer/materials";
    player.config.materialCacheDirectory = "D:/SyncPlayer/cache";
    player.config.enableLighting = true;
    player.config.lightingSourceDirectory = "D:/SyncPlayer/lighting";
    player.config.lightingCacheDirectory = "D:/SyncPlayer/lighting/.cache";
    player.config.lightingTargets.push_back({"192.168.1.21", 6454});
    player.config.lightingTargets.push_back({"192.168.1.22", 6455});
    player.config.lightingDefaultPort = 6454;
    player.config.dmxPortName = "COM3";
    player.config.dmxBaudRate = 115200;
    player.config.dmxUniverse = -1;
    player.config.blackoutOnStop = true;
    player.config.timecodeEnabled = true;
    player.config.timecodeIp = "239.1.1.1";
    player.config.timecodePort = 4000;
    player.config.timecodeOutputs = {"udp", "midi"};
    player.config.timecodeMidiDevice = -1;
    player.config.manualSwitchEnabled = true;
    player.config.replicaControlEnabled = false;
    player.config.seekEnabled = true;
    player.config.rateEnabled = true;
    player.config.snapshotIntervalMs = 100;
    player.config.snapshotKeyframeTrigger = true;
    player.config.pumpIntervalMs = 10;
    player.config.timecodeIntervalMs = 100;
    player.config.clockSyncIntervalMs = 5000;
    player.config.videoDecode = "hw";
    room.players.push_back(player);

    room.transfer.state = TransferKind::Ready;
    room.transfer.bytesDone = material.sizeBytes;
    room.transfer.bytesTotal = material.sizeBytes;
    room.transfer.bytesPerSec = 0;
    room.transfer.text = "素材已就绪";

    state.rooms.push_back(room);
    return state;
}

} // namespace

int main() {
    using namespace syncplayer::model;

    const SyncState original = makeState();
    const std::string text = original.toJson();

    SyncState parsed;
    std::string error;
    if (!check(parsed.fromJson(text, &error), "SyncState fromJson")) {
        std::cerr << error << '\n';
        return 1;
    }
    if (!check(parsed.toJson() == text, "SyncState round-trip")) {
        return 1;
    }
    if (!check(parsed.rooms.size() == 1 && parsed.rooms[0].players.size() == 1,
               "SyncState room/player count")) {
        return 1;
    }
    if (!check(parsed.lighting.bindings.size() == 1, "lighting binding count")) {
        return 1;
    }
    if (!check(parsed.rooms[0].timeline.phase == Phase::Playing, "timeline phase")) {
        return 1;
    }

    const ClientConfig& parsedConfig = parsed.rooms[0].players[0].config;
    if (!check(parsedConfig.serverHost == "192.168.1.10" &&
                   parsedConfig.serverPort == 9500 &&
                   parsedConfig.filePort == 9600,
               "player config server fields")) {
        return 1;
    }
    if (!check(parsedConfig.lightingTargets.size() == 2 &&
                   parsedConfig.lightingTargets[1].host == "192.168.1.22" &&
                   parsedConfig.lightingTargets[1].port == 6455,
               "player config lighting targets")) {
        return 1;
    }
    if (!check(parsedConfig.dmxUniverse == -1 && parsedConfig.timecodeMidiDevice == -1,
               "player config signed sentinels")) {
        return 1;
    }
    if (!check(parsedConfig.timecodeOutputs.size() == 2 &&
                   parsedConfig.timecodeOutputs[1] == "midi",
               "player config timecode outputs")) {
        return 1;
    }
    if (!check(parsedConfig.videoDecode == "hw" && parsedConfig.dmxBaudRate == 115200,
               "player config scalar fields")) {
        return 1;
    }

    const std::string timelineText = original.rooms[0].timeline.toJson();
    TimelineState timeline;
    if (!check(timeline.fromJson(timelineText, &error), "TimelineState fromJson")) {
        return 1;
    }
    if (!check(timeline.toJson() == timelineText, "TimelineState round-trip")) {
        return 1;
    }

    const std::string bindingText = original.lighting.bindings[0].toJson();
    MediaLightingBinding binding;
    if (!check(binding.fromJson(bindingText, &error), "MediaLightingBinding fromJson")) {
        return 1;
    }
    if (!check(binding.toJson() == bindingText, "MediaLightingBinding round-trip")) {
        return 1;
    }

    TimelineState tolerant;
    if (!check(tolerant.fromJson(
                   R"({"part":"timeline","schemaVersion":1,"phase":"future","unknown":1})",
                   &error),
               "unknown enum/field accepted")) {
        return 1;
    }
    if (!check(tolerant.phase == Phase::Idle, "unknown enum falls back")) {
        return 1;
    }

    TimelineState rejected;
    if (!check(!rejected.fromJson(R"({"part":"media","schemaVersion":1})", &error),
               "part mismatch rejected")) {
        return 1;
    }

    std::cout << "sp_model_smoke ok\n";
    return 0;
}
