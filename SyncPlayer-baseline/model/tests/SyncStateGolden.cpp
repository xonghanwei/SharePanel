#include "syncplayer/model/SyncState.h"

#include <QDir>
#include <QString>

#include <cstddef>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace {

using namespace syncplayer::model;

constexpr const char* kMaterialHash1 =
    "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
constexpr const char* kMaterialHash2 =
    "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
constexpr const char* kLightingHash =
    "cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc";

PlayerAction makeAction()
{
    PlayerAction action;
    action.type = ActionType::Seek;
    action.value = 1234567;
    action.operationId = 7;
    action.hostSeq = 11;
    action.commandId = 13;
    action.atMs = 1700000001000;
    action.result = ActionResult::Committed;
    return action;
}

AudioState makeAudio()
{
    AudioState audio;
    audio.volume = 73;
    audio.muted = true;
    audio.known = true;
    audio.supported = true;
    return audio;
}

ReadinessState makeReadiness()
{
    ReadinessState readiness;
    readiness.firstFrameReady = true;
    readiness.audioAvailable = true;
    readiness.clockQualityOk = false;
    return readiness;
}

PlayerState makeHostPlayer()
{
    PlayerState player;
    player.sessionId = "11111111-1111-1111-1111-111111111111";
    player.slot = 0;
    player.role = Role::Host;
    player.endpointGuid = "22222222-2222-2222-2222-222222222222";
    player.name = "Host-PC";
    player.mac = "aa:bb:cc:dd:ee:01";
    player.online = true;
    player.generation = 5;
    player.protocolMinor = 2;
    player.audio = makeAudio();
    player.ready = true;
    player.stopped = false;
    player.readiness = makeReadiness();
    player.clientState = ClientState::Ready;
    player.lastError = "";
    player.lastAction = makeAction();
    return player;
}

PlayerState makeReplicaPlayer()
{
    PlayerState player;
    player.sessionId = "33333333-3333-3333-3333-333333333333";
    player.slot = 3;
    player.role = Role::Replica;
    player.endpointGuid = "44444444-4444-4444-4444-444444444444";
    player.name = "Tablet-Android";
    player.mac = "aa:bb:cc:dd:ee:02";
    player.online = false;
    player.generation = 9;
    player.protocolMinor = 1;
    player.audio.volume = 40;
    player.audio.muted = false;
    player.audio.known = false;
    player.audio.supported = false;
    player.ready = false;
    player.stopped = true;
    player.readiness.firstFrameReady = false;
    player.readiness.audioAvailable = false;
    player.readiness.clockQualityOk = false;
    player.clientState = ClientState::Closing;
    player.lastError = "peer timeout";
    player.lastAction.type = ActionType::PlaylistLoop;
    player.lastAction.result = ActionResult::Rejected;
    return player;
}

TransferState makeTransfer()
{
    TransferState transfer;
    transfer.state = TransferKind::Syncing;
    transfer.bytesDone = 4096;
    transfer.bytesTotal = 8192;
    transfer.bytesPerSec = 1024;
    transfer.text = "同步素材 50%";
    return transfer;
}

RoomIdentity makeRoomIdentity()
{
    RoomIdentity room;
    room.roomId = 1;
    room.epoch = 3;
    room.serverEpoch = 9;
    room.roomGuid = "55555555-5555-5555-5555-555555555555";
    room.nodeId = "node-a";
    room.host = "192.168.1.10";
    room.port = 46000;
    return room;
}

MediaState makeMedia()
{
    MediaState media;
    media.hasMaterial = true;
    media.materialId = "demo-1080p";
    media.materialName = "演示素材 1080p";
    media.materialHash = kMaterialHash1;
    media.sizeBytes = 1048576;
    media.durationUs = 12000000;
    media.playlistIndex = 1;
    media.playlistRevision = 4;
    PlaylistEntry first;
    first.materialId = "demo-1080p";
    first.materialHash = kMaterialHash1;
    PlaylistEntry second;
    second.materialId = "demo-4k";
    second.materialHash = kMaterialHash2;
    media.playlistEntries = {first, second};
    return media;
}

TimelineState makeTimeline()
{
    TimelineState timeline;
    timeline.phase = Phase::Playing;
    timeline.playing = true;
    timeline.playbackId = 21;
    timeline.controlRev = 6;
    timeline.positionUs = 3456789;
    timeline.durationUs = 12000000;
    timeline.speedPermille = 1000;
    timeline.serverMonoUs = 5000000;
    timeline.hostMonoUs = 5001000;
    timeline.nextKeyframeUs = 3600000;
    timeline.lastFramePtsUs = 3444444;
    timeline.lastFramePresentServerUs = 5002000;
    timeline.sampleSeq = 88;
    timeline.presentedFrames = 900;
    timeline.droppedFrames = 12;
    return timeline;
}

ControlState makeControl()
{
    ControlState control;
    control.mode = ControlMode::Follow;
    control.autoPlay = true;
    control.loopMode = LoopMode::Single;
    control.pending = false;
    control.lastAction = makeAction();
    return control;
}

LightingRef makeLightingRef()
{
    LightingRef ref;
    ref.activeItemId = "item-1";
    ref.activeLightingId = "demo-lights.artrec";
    ref.activeLightingHash = kLightingHash;
    ref.timecodeOffsetUs = 250000;
    ref.resolved = true;
    ref.detail = "";
    return ref;
}

RoomState makeRoom()
{
    RoomState room;
    room.schemaVersion = 1;
    room.revision = 12;
    room.generatedAtMs = 1700000002000;
    room.source = Source::Server;
    room.room = makeRoomIdentity();
    room.media = makeMedia();
    room.timeline = makeTimeline();
    room.control = makeControl();
    room.lightingRef = makeLightingRef();
    room.players = {makeHostPlayer(), makeReplicaPlayer()};
    room.transfer = makeTransfer();
    return room;
}

ServerInfo makeServer()
{
    ServerInfo server;
    server.listening = true;
    server.bindAddress = "0.0.0.0";
    server.controlPort = 45000;
    server.backupPort = 45001;
    server.filePort = 45002;
    server.adminPort = 46000;
    server.maxRooms = 8;
    server.maxHostsPerRoom = 1;
    server.maxReplicasPerRoom = 16;
    server.materialDir = "D:/SyncPlayer/materials";
    server.connectionCount = 5;
    server.sessionJoins = 33;
    server.sessionJoinRejected = 2;
    server.serverEpoch = 9;
    return server;
}

MaterialEntry makeMaterialEntry(const char* id, const char* name, const char* sha,
                                bool inUse)
{
    MaterialEntry entry;
    entry.materialId = id;
    entry.materialName = name;
    entry.sha256 = sha;
    entry.sizeBytes = 1048576;
    entry.durationUs = 12000000;
    entry.inUse = inUse;
    entry.online = true;
    return entry;
}

MaterialLibraryState makeMaterials()
{
    MaterialLibraryState library;
    library.revision = 7;
    library.materials = {
        makeMaterialEntry("demo-1080p", "演示素材 1080p", kMaterialHash1, true),
        makeMaterialEntry("demo-4k", "演示素材 4K", kMaterialHash2, false)};
    return library;
}

LightingEntry makeLightingEntry()
{
    LightingEntry entry;
    entry.entryId = "demo-lights.artrec";
    entry.name = "演示灯光";
    entry.lightingId = "demo-lights.artrec";
    entry.fileName = "demo-lights.artrec";
    entry.lightingHash = kLightingHash;
    entry.sizeBytes = 2097152;
    entry.frameRateX100 = 3000;
    entry.universes = {0, 1, 2};
    entry.totalFrames = 360;
    entry.durationUs = 12000000;
    entry.mediaMaterialId = "demo-1080p";
    entry.mediaMaterialHash = kMaterialHash1;
    entry.mediaFrameRateX100 = 3000;
    entry.mediaKind = MediaKind::Video;
    entry.timecodeOffsetUs = 250000;
    entry.stopPointUs = 11000000;
    entry.valid = true;
    entry.detail = "";
    entry.createdAtMs = 1700000000000;
    entry.updatedAtMs = 1700000003000;
    return entry;
}

MediaLightingBinding makeBinding()
{
    MediaLightingBinding binding;
    binding.itemId = "item-1";
    binding.materialId = "demo-1080p";
    binding.materialHash = kMaterialHash1;
    binding.lightingId = "demo-lights.artrec";
    binding.lightingHash = kLightingHash;
    binding.timecodeOffsetUs = 250000;
    binding.mediaKind = MediaKind::Video;
    binding.mediaFrameRateX100 = 3000;
    return binding;
}

LightingLibraryState makeLighting()
{
    LightingLibraryState library;
    library.revision = 3;
    library.entries = {makeLightingEntry()};
    library.bindings = {makeBinding()};
    return library;
}

SyncState makeFixture()
{
    SyncState state;
    state.schemaVersion = 1;
    state.revision = 42;
    state.generatedAtMs = 1700000004000;
    state.source = Source::Server;
    state.server = makeServer();
    state.materials = makeMaterials();
    state.lighting = makeLighting();
    state.rooms = {makeRoom()};
    return state;
}

struct PartCase {
    const char* fileName;
    std::string json;
};

std::vector<PartCase> collectParts(const SyncState& state)
{
    return {
        {"syncstate.full.json", state.toJson()},
        {"syncState.json", state.toJson()},
        {"serverInfo.json", state.server.toJson()},
        {"materialLibrary.json", state.materials.toJson()},
        {"materialEntry.json", state.materials.materials.front().toJson()},
        {"lightingLibrary.json", state.lighting.toJson()},
        {"lightingEntry.json", state.lighting.entries.front().toJson()},
        {"mediaLightingBinding.json", state.lighting.bindings.front().toJson()},
        {"room.json", state.rooms.front().toJson()},
        {"roomIdentity.json", state.rooms.front().room.toJson()},
        {"media.json", state.rooms.front().media.toJson()},
        {"playlistEntry.json", state.rooms.front().media.playlistEntries.front().toJson()},
        {"timeline.json", state.rooms.front().timeline.toJson()},
        {"control.json", state.rooms.front().control.toJson()},
        {"playerAction.json", state.rooms.front().control.lastAction.toJson()},
        {"lightingRef.json", state.rooms.front().lightingRef.toJson()},
        {"player.json", state.rooms.front().players.front().toJson()},
        {"audio.json", state.rooms.front().players.front().audio.toJson()},
        {"readiness.json", state.rooms.front().players.front().readiness.toJson()},
        {"transfer.json", state.rooms.front().transfer.toJson()},
    };
}

std::string joinPath(const std::string& dir, const std::string& name)
{
    return dir + "/" + name;
}

bool readFile(const std::string& path, std::string* text)
{
    std::ifstream stream(path, std::ios::binary);
    if (!stream) {
        return false;
    }
    std::ostringstream buffer;
    buffer << stream.rdbuf();
    *text = buffer.str();
    return true;
}

void writeFile(const std::string& path, const std::string& text)
{
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    stream.write(text.data(), static_cast<std::streamsize>(text.size()));
}

std::string firstDifference(const std::string& expected, const std::string& actual)
{
    const std::size_t limit = expected.size() < actual.size() ? expected.size()
                                                              : actual.size();
    for (std::size_t index = 0; index < limit; ++index) {
        if (expected[index] != actual[index]) {
            std::ostringstream message;
            message << "offset " << index << " expected '" << expected[index]
                    << "' actual '" << actual[index] << "'";
            return message.str();
        }
    }
    if (expected.size() != actual.size()) {
        std::ostringstream message;
        message << "length " << actual.size() << " expected " << expected.size();
        return message.str();
    }
    return {};
}

template <typename T>
bool roundTrip(const std::string& json, std::string* error)
{
    T value{};
    if (!value.fromJson(json, error)) {
        return false;
    }
    if (value.toJson() != json) {
        *error = "round-trip serialization differs";
        return false;
    }
    return true;
}

} // namespace

int main(int argc, char** argv)
{
    const bool writeMode = argc > 1 && std::string(argv[1]) == "--write";
    const std::string goldenDir(SP_MODEL_GOLDEN_DIR);
    const SyncState fixture = makeFixture();
    const std::vector<PartCase> parts = collectParts(fixture);

    if (writeMode) {
        QDir().mkpath(QString::fromStdString(goldenDir));
        for (const PartCase& part : parts) {
            writeFile(joinPath(goldenDir, part.fileName), part.json);
        }
        std::cout << "sp_model_golden wrote " << parts.size() << " files to " << goldenDir
                  << "\n";
        return 0;
    }

    bool ok = true;
    for (const PartCase& part : parts) {
        const std::string path = joinPath(goldenDir, part.fileName);
        std::string expected;
        if (!readFile(path, &expected)) {
            std::cerr << "sp_model_golden missing golden: " << path << "\n";
            ok = false;
            continue;
        }
        const std::string difference = firstDifference(expected, part.json);
        if (!difference.empty()) {
            std::cerr << "sp_model_golden mismatch: " << path << " (" << difference << ")\n";
            ok = false;
        }
    }

    if (ok) {
        const RoomState& room = fixture.rooms.front();
        std::string error;
        ok = roundTrip<SyncState>(fixture.toJson(), &error) &&
            roundTrip<ServerInfo>(fixture.server.toJson(), &error) &&
            roundTrip<MaterialLibraryState>(fixture.materials.toJson(), &error) &&
            roundTrip<LightingLibraryState>(fixture.lighting.toJson(), &error) &&
            roundTrip<RoomState>(room.toJson(), &error) &&
            roundTrip<PlayerState>(room.players.front().toJson(), &error) &&
            roundTrip<TransferState>(room.transfer.toJson(), &error);
        if (!ok) {
            std::cerr << "sp_model_golden round-trip failed: " << error << "\n";
        }
    }

    if (!ok) {
        std::cerr << "sp_model_golden failed; run with --write after reviewing changes\n";
        return 1;
    }
    std::cout << "sp_model_golden ok (" << parts.size() << " files)\n";
    return 0;
}
