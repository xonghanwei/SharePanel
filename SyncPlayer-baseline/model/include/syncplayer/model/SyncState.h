#pragma once

#include "syncplayer/model/StateEnums.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

// 纯数据记录类型（DTO）：只承载字段与 JSON 编解码，不持有业务对象、不产生副作用。
// 状态组装、映射与业务决策统一由上层（服务端映射器 / 客户端运行时）负责；
// 本文件不参与命令下发、网络连接或状态回写。
namespace syncplayer::model {

struct PlayerAction {
    static constexpr const char* kPart = "playerAction";

    ActionType type = ActionType::None;
    std::uint64_t value = 0;
    std::uint64_t operationId = 0;
    std::uint64_t hostSeq = 0;
    std::uint64_t commandId = 0;
    std::uint64_t atMs = 0;
    ActionResult result = ActionResult::None;

    std::string toJson() const;
    std::string toJsonBody() const;
    bool fromJson(std::string_view text, std::string* error = nullptr);
};

struct AudioState {
    static constexpr const char* kPart = "audio";

    std::uint8_t volume = 100;
    bool muted = false;
    bool known = false;
    bool supported = false;

    std::string toJson() const;
    std::string toJsonBody() const;
    bool fromJson(std::string_view text, std::string* error = nullptr);
};

struct ReadinessState {
    static constexpr const char* kPart = "readiness";

    bool firstFrameReady = false;
    bool audioAvailable = false;
    bool clockQualityOk = false;

    std::string toJson() const;
    std::string toJsonBody() const;
    bool fromJson(std::string_view text, std::string* error = nullptr);
};

struct LightingTargetConfig {
    std::string host;
    std::uint16_t port = 6454;
};

// 单端完整配置（主播/分播各自一份）：随 JoinRequest 上报，仅供展示与排障。
struct ClientConfig {
    static constexpr const char* kPart = "config";

    std::string serverHost;
    std::uint16_t serverPort = 0;
    std::uint16_t serverBackupPort = 0;
    std::uint16_t filePort = 9900;
    std::string materialSourceDirectory;
    std::string materialCacheDirectory;
    bool enableLighting = false;
    std::string lightingSourceDirectory;
    std::string lightingCacheDirectory;
    std::vector<LightingTargetConfig> lightingTargets;
    std::uint16_t lightingDefaultPort = 6454;
    std::string dmxPortName;
    std::int32_t dmxBaudRate = 0;
    std::int32_t dmxUniverse = -1;
    bool blackoutOnStop = true;
    bool timecodeEnabled = false;
    std::string timecodeIp;
    std::uint16_t timecodePort = 0;
    std::vector<std::string> timecodeOutputs;
    std::int32_t timecodeMidiDevice = -1;
    bool manualSwitchEnabled = true;
    bool replicaControlEnabled = false;
    bool seekEnabled = false;
    bool rateEnabled = false;
    std::uint32_t snapshotIntervalMs = 100;
    bool snapshotKeyframeTrigger = true;
    std::uint32_t pumpIntervalMs = 10;
    std::uint32_t timecodeIntervalMs = 100;
    std::uint32_t clockSyncIntervalMs = 5000;
    std::string videoDecode = "auto";

    std::string toJson() const;
    std::string toJsonBody() const;
    bool fromJson(std::string_view text, std::string* error = nullptr);
};

struct PlayerState {
    static constexpr const char* kPart = "player";

    std::string sessionId = "00000000-0000-0000-0000-000000000000";
    std::uint8_t slot = 255;
    Role role = Role::Replica;
    std::string endpointGuid = "00000000-0000-0000-0000-000000000000";
    std::string name;
    std::string mac;
    bool online = false;
    std::uint64_t generation = 0;
    std::uint8_t protocolMinor = 0;
    AudioState audio;
    bool ready = false;
    bool stopped = false;
    ReadinessState readiness;
    ClientState clientState = ClientState::Idle;
    std::string lastError;
    PlayerAction lastAction;
    ClientConfig config;

    std::string toJson() const;
    std::string toJsonBody() const;
    bool fromJson(std::string_view text, std::string* error = nullptr);
};

struct TransferState {
    static constexpr const char* kPart = "transfer";

    TransferKind state = TransferKind::Idle;
    std::uint64_t bytesDone = 0;
    std::uint64_t bytesTotal = 0;
    std::uint64_t bytesPerSec = 0;
    std::string text;

    std::string toJson() const;
    std::string toJsonBody() const;
    bool fromJson(std::string_view text, std::string* error = nullptr);
};

struct RoomIdentity {
    static constexpr const char* kPart = "roomIdentity";

    std::uint64_t roomId = 0;
    std::uint64_t epoch = 0;
    std::uint64_t serverEpoch = 0;
    std::string roomGuid = "00000000-0000-0000-0000-000000000000";
    std::string nodeId;
    std::string host;
    std::uint16_t port = 0;

    std::string toJson() const;
    std::string toJsonBody() const;
    bool fromJson(std::string_view text, std::string* error = nullptr);
};

struct PlaylistEntry {
    static constexpr const char* kPart = "playlistEntry";

    std::string materialId;
    std::string materialHash;

    std::string toJson() const;
    std::string toJsonBody() const;
    bool fromJson(std::string_view text, std::string* error = nullptr);
};

struct MediaState {
    static constexpr const char* kPart = "media";

    bool hasMaterial = false;
    std::string materialId;
    std::string materialName;
    std::string materialHash;
    std::uint64_t sizeBytes = 0;
    std::uint64_t durationUs = 0;
    std::uint32_t playlistIndex = 0;
    std::uint32_t playlistRevision = 0;
    std::vector<PlaylistEntry> playlistEntries;

    std::string toJson() const;
    std::string toJsonBody() const;
    bool fromJson(std::string_view text, std::string* error = nullptr);
};

struct TimelineState {
    static constexpr const char* kPart = "timeline";

    Phase phase = Phase::Idle;
    bool playing = false;
    std::uint64_t playbackId = 0;
    std::uint32_t controlRev = 0;
    std::uint64_t positionUs = 0;
    std::uint64_t durationUs = 0;
    std::uint16_t speedPermille = 1000;
    std::uint64_t serverMonoUs = 0;
    std::uint64_t hostMonoUs = 0;
    std::uint64_t nextKeyframeUs = 0;
    std::uint64_t lastFramePtsUs = 0;
    std::uint64_t lastFramePresentServerUs = 0;
    std::uint32_t sampleSeq = 0;
    std::uint64_t presentedFrames = 0;
    std::uint64_t droppedFrames = 0;

    std::string toJson() const;
    std::string toJsonBody() const;
    bool fromJson(std::string_view text, std::string* error = nullptr);
};

struct ControlState {
    static constexpr const char* kPart = "control";

    ControlMode mode = ControlMode::SyncLock;
    bool autoPlay = false;
    LoopMode loopMode = LoopMode::List;
    bool pending = false;
    PlayerAction lastAction;

    std::string toJson() const;
    std::string toJsonBody() const;
    bool fromJson(std::string_view text, std::string* error = nullptr);
};

struct LightingRef {
    static constexpr const char* kPart = "lightingRef";

    std::string activeItemId;
    std::string activeLightingId;
    std::string activeLightingHash;
    std::uint64_t timecodeOffsetUs = 0;
    bool resolved = false;
    std::string detail;

    std::string toJson() const;
    std::string toJsonBody() const;
    bool fromJson(std::string_view text, std::string* error = nullptr);
};

struct RoomState {
    static constexpr const char* kPart = "room";

    std::uint16_t schemaVersion = 1;
    std::uint64_t revision = 0;
    std::uint64_t generatedAtMs = 0;
    Source source = Source::Server;
    RoomIdentity room;
    MediaState media;
    TimelineState timeline;
    ControlState control;
    LightingRef lightingRef;
    std::vector<PlayerState> players;
    TransferState transfer;

    std::string toJson() const;
    std::string toJsonBody() const;
    bool fromJson(std::string_view text, std::string* error = nullptr);
};

struct ServerInfo {
    static constexpr const char* kPart = "serverInfo";

    bool listening = false;
    std::string bindAddress;
    std::uint16_t controlPort = 0;
    std::uint16_t backupPort = 0;
    std::uint16_t filePort = 0;
    std::uint16_t adminPort = 0;
    std::uint16_t maxRooms = 0;
    std::uint16_t maxHostsPerRoom = 0;
    std::uint16_t maxReplicasPerRoom = 0;
    std::string materialDir;
    std::uint64_t connectionCount = 0;
    std::uint64_t sessionJoins = 0;
    std::uint64_t sessionJoinRejected = 0;
    std::uint64_t serverEpoch = 0;

    std::string toJson() const;
    std::string toJsonBody() const;
    bool fromJson(std::string_view text, std::string* error = nullptr);
};

struct MaterialEntry {
    static constexpr const char* kPart = "materialEntry";

    std::string materialId;
    std::string materialName;
    std::string sha256;
    std::uint64_t sizeBytes = 0;
    std::uint64_t durationUs = 0;
    bool inUse = false;
    bool online = true;

    std::string toJson() const;
    std::string toJsonBody() const;
    bool fromJson(std::string_view text, std::string* error = nullptr);
};

struct MaterialLibraryState {
    static constexpr const char* kPart = "materialLibrary";

    std::uint64_t revision = 0;
    std::vector<MaterialEntry> materials;

    std::string toJson() const;
    std::string toJsonBody() const;
    bool fromJson(std::string_view text, std::string* error = nullptr);
};

struct LightingEntry {
    static constexpr const char* kPart = "lightingEntry";

    std::string entryId;
    std::string name;
    std::string lightingId;
    std::string fileName;
    std::string lightingHash;
    std::uint64_t sizeBytes = 0;
    std::uint16_t frameRateX100 = 0;
    std::vector<std::uint16_t> universes;
    std::uint32_t totalFrames = 0;
    std::uint64_t durationUs = 0;
    std::string mediaMaterialId;
    std::string mediaMaterialHash;
    std::uint16_t mediaFrameRateX100 = 0;
    MediaKind mediaKind = MediaKind::Video;
    std::int64_t timecodeOffsetUs = 0;
    std::int64_t stopPointUs = 0;
    bool valid = false;
    std::string detail;
    std::int64_t createdAtMs = 0;
    std::int64_t updatedAtMs = 0;

    std::string toJson() const;
    std::string toJsonBody() const;
    bool fromJson(std::string_view text, std::string* error = nullptr);
};

struct MediaLightingBinding {
    static constexpr const char* kPart = "mediaLightingBinding";

    std::string itemId;
    std::string materialId;
    std::string materialHash;
    std::string lightingId;
    std::string lightingHash;
    std::uint64_t timecodeOffsetUs = 0;
    MediaKind mediaKind = MediaKind::Video;
    std::uint16_t mediaFrameRateX100 = 0;

    std::string toJson() const;
    std::string toJsonBody() const;
    bool fromJson(std::string_view text, std::string* error = nullptr);
};

struct LightingLibraryState {
    static constexpr const char* kPart = "lightingLibrary";

    std::uint64_t revision = 0;
    std::vector<LightingEntry> entries;
    std::vector<MediaLightingBinding> bindings;

    std::string toJson() const;
    std::string toJsonBody() const;
    bool fromJson(std::string_view text, std::string* error = nullptr);
};

struct SyncState {
    static constexpr const char* kPart = "syncState";

    std::uint16_t schemaVersion = 1;
    std::uint64_t revision = 0;
    std::uint64_t generatedAtMs = 0;
    Source source = Source::Server;
    ServerInfo server;
    MaterialLibraryState materials;
    LightingLibraryState lighting;
    std::vector<RoomState> rooms;

    std::string toJson() const;
    std::string toJsonBody() const;
    bool fromJson(std::string_view text, std::string* error = nullptr);
};

} // namespace syncplayer::model
