#include "syncplayer/player/QtMultimediaPlayerRuntime.h"

#include <algorithm>
#include <chrono>
#include <string>

namespace syncplayer::player {
namespace {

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

} // namespace

model::SyncState QtMultimediaPlayerRuntime::snapshot() const
{
    const sdk::PlayerPortStatus status = playerStatus();
    const sdk::PlayerClient& client = controller_.client();
    const sdk::PlayerClientConfig& clientConfig = client.config();
    const protocol::PlaylistUpdate& playlist = controller_.playlistUpdate();
    const std::optional<protocol::Timecode>& timecode = client.lastTimecode();

    const std::uint64_t generatedAtMs = nowMs();

    model::SyncState state;
    state.schemaVersion = 1;
    state.revision = clientConfig.lastControlRev;
    state.generatedAtMs = generatedAtMs;
    state.source = model::Source::Client;

    // 素材库：本地清单即服务端素材库镜像。
    state.materials.revision = materials_.manifest().libraryRevision;
    const std::vector<fileserver::MaterialView> materials = materials_.materials();
    state.materials.materials.reserve(materials.size());
    for (const fileserver::MaterialView& view : materials) {
        model::MaterialEntry entry;
        entry.materialId = view.entry.materialId;
        entry.materialName = entry.materialId;
        entry.sha256 = view.entry.sha256;
        entry.sizeBytes = view.entry.sizeBytes;
        entry.inUse = view.current;
        entry.online = true;
        state.materials.materials.push_back(std::move(entry));
    }

    // 灯光库：服务端下发的只读缓存；未收到时保持空数组。
    if (lightingLibrarySet_) {
        state.lighting.entries.reserve(lightingLibrary_.entries.size());
        for (const protocol::LightingLibraryEntry& source : lightingLibrary_.entries) {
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
            state.lighting.entries.push_back(std::move(entry));
        }
    }

    model::RoomState room;
    room.schemaVersion = 1;
    room.revision = clientConfig.lastEpoch;
    room.generatedAtMs = generatedAtMs;
    room.source = model::Source::Client;
    room.room.roomId = clientConfig.roomId;
    room.room.epoch = clientConfig.lastEpoch;

    // 当前素材：以已加载完成的素材哈希为准，再从素材库补 id/大小。
    const std::string materialHash = controller_.preparedMaterialHash();
    std::string materialId = materialHash;
    std::uint64_t materialSize = 0;
    for (const fileserver::MaterialView& view : materials) {
        if (view.entry.sha256 == materialHash) {
            materialId = view.entry.materialId;
            materialSize = view.entry.sizeBytes;
            break;
        }
    }
    room.media.hasMaterial = !materialHash.empty();
    room.media.materialId = materialId;
    room.media.materialName = materialId;
    room.media.materialHash = materialHash;
    room.media.sizeBytes = materialSize;
    room.media.durationUs = status.durationUs;
    room.media.playlistIndex = controller_.playlistIndex();
    room.media.playlistRevision = playlist.playlistRevision;
    room.media.playlistEntries.reserve(playlist.entries.size());
    for (const protocol::PlaylistEntry& source : playlist.entries) {
        model::PlaylistEntry entry;
        entry.materialId = source.materialId;
        entry.materialHash = source.materialHash;
        room.media.playlistEntries.push_back(std::move(entry));
    }

    room.timeline.phase = static_cast<model::Phase>(controller_.phase());
    room.timeline.playing = controller_.playing();
    room.timeline.playbackId = controller_.playbackId();
    room.timeline.controlRev = clientConfig.lastControlRev;
    room.timeline.positionUs = status.positionUs;
    room.timeline.durationUs = status.durationUs;
    room.timeline.speedPermille = 1000;
    room.timeline.serverMonoUs = timecode.has_value() ? timecode->serverMonoUs : 0;
    room.timeline.hostMonoUs = controller_.hostSampleMonoUs();
    room.timeline.nextKeyframeUs =
        timecode.has_value() ? timecode->nextKeyframeUs : 0;
    room.timeline.lastFramePtsUs = status.lastFramePtsUs;
    room.timeline.lastFramePresentServerUs = status.lastFramePresentUs > 0
        ? controller_.localToServerUs(status.lastFramePresentUs)
        : 0;
    room.timeline.sampleSeq = timecode.has_value() ? timecode->sampleSeq : 0;
    room.timeline.presentedFrames = status.presentedFrames;
    room.timeline.droppedFrames = status.droppedFrames;

    room.control.mode = controller_.syncStrictness() == 0 ? model::ControlMode::Follow
                                                           : model::ControlMode::SyncLock;
    room.control.autoPlay = controller_.mirrorAutoPlay();
    room.control.loopMode = loopModeFrom(controller_.mirrorPlaylistLoop());
    room.control.pending = false;

    // 本端玩家：音量/静音/就绪以运行时本地状态为准。
    model::PlayerState player;
    player.sessionId = guidString(clientConfig.sessionId);
    player.slot = clientConfig.slot;
    player.role = static_cast<model::Role>(clientConfig.role);
    player.endpointGuid = guidString(client.endpointGuid());
    player.name = clientConfig.name;
    player.mac = clientConfig.mac;
    const sdk::ClientState clientState = client.state();
    player.online = clientState == sdk::ClientState::Connected ||
        clientState == sdk::ClientState::Ready;
    player.protocolMinor = client.peerVersionMinor();
    player.audio.volume =
        static_cast<std::uint8_t>(std::clamp(volume_, 0, 100));
    player.audio.muted = muted_;
    player.audio.known = true;
    player.audio.supported = true;
    player.ready = controller_.readySent();
    player.readiness.firstFrameReady = status.firstFrameReady;
    player.readiness.audioAvailable = status.audioAvailable;
    player.readiness.clockQualityOk = status.clockQualityOk;
    player.clientState = static_cast<model::ClientState>(clientState);
    player.lastError = lastError_.empty() ? controller_.lastError() : lastError_;
    if (!config_.client.configJson.empty()) {
        std::string configError;
        player.config.fromJson(config_.client.configJson, &configError);
    }
    room.players.push_back(std::move(player));

    // 传输状态：进房前文件检查/同步，进房后上传中或就绪。
    switch (startupPhase_) {
    case StartupPhase::FileCheck:
        room.transfer.state = model::TransferKind::Checking;
        break;
    case StartupPhase::FileSync:
        room.transfer.state = model::TransferKind::Syncing;
        break;
    case StartupPhase::InRoom:
        room.transfer.state = materials_.materialUploading()
            ? model::TransferKind::Uploading
            : model::TransferKind::Ready;
        break;
    }
    room.transfer.bytesDone = progressSampleBytes_;
    room.transfer.bytesPerSec = static_cast<std::uint64_t>(
        downloadBytesPerSec_ > 0.0 ? downloadBytesPerSec_ : 0.0);
    room.transfer.text = materials_.syncStatus();

    state.rooms.push_back(std::move(room));
    return state;
}

} // namespace syncplayer::player
