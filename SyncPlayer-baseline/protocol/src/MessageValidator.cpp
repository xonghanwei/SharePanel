#include "syncplayer/protocol/MessageValidator.h"

#include <cctype>
#include <cstddef>
#include <string>
#include <type_traits>
#include <utility>

namespace syncplayer::protocol {
namespace {

WireStatus invalid(std::string detail)
{
    return WireStatus{WireError::InvalidField, std::move(detail)};
}

template <typename Enum>
bool withinRange(Enum value, unsigned maximum)
{
    using Underlying = std::underlying_type_t<Enum>;
    return static_cast<unsigned>(static_cast<Underlying>(value)) <= maximum;
}

bool isKnownRole(Role role)
{
    return role == Role::Host || role == Role::Replica;
}

WireStatus validateSessionForRole(Role role, const Guid& sessionId, bool allowNull)
{
    if (allowNull && isNullGuid(sessionId)) {
        return {};
    }
    if (!isKnownRole(role)) {
        return invalid("role is not Host or Replica");
    }
    // v5.9：会话身份直接是 GUID，非全 0 即有效。
    if (isNullGuid(sessionId)) {
        return invalid("sessionId must not be null");
    }
    return {};
}

WireStatus validateAuth(const AuthBlock& auth)
{
    if (auth.roomId == 0) {
        return invalid("roomId must not be 0");
    }
    if (auth.token == 0) {
        return invalid("token must not be 0");
    }
    return validateSessionForRole(auth.role, auth.sessionId, false);
}

WireStatus validateText(const std::string& value,
                        std::size_t maxBytes,
                        const char* field,
                        bool allowEmpty)
{
    if (value.empty()) {
        return allowEmpty ? WireStatus{} : invalid(std::string(field) + " must not be empty");
    }
    if (value.size() > maxBytes) {
        return invalid(std::string(field) + " exceeds field limit");
    }
    for (const char character : value) {
        const auto byte = static_cast<unsigned char>(character);
        if (byte < 0x20u || byte == 0x7Fu) {
            return invalid(std::string(field) + " contains control character");
        }
    }
    return {};
}

WireStatus validateHash(const std::string& value, bool required)
{
    if (value.empty()) {
        return required ? invalid("materialHash must not be empty") : WireStatus{};
    }
    if (value.size() != kMaxMaterialHashBytes) {
        return invalid("materialHash must be 64 hex characters");
    }
    for (const char character : value) {
        if (std::isxdigit(static_cast<unsigned char>(character)) == 0) {
            return invalid("materialHash must be hexadecimal");
        }
    }
    return {};
}

WireStatus validatePlayback(Epoch epoch, PlaybackId playbackId)
{
    if (epoch == 0) {
        return invalid("epoch must not be 0");
    }
    if (playbackId == 0) {
        return invalid("playbackId must not be 0");
    }
    return {};
}

WireStatus validateCommandValue(CommandType command, std::uint64_t value)
{
    switch (command) {
    case CommandType::Previous:
    case CommandType::Next:
    case CommandType::Pause:
    case CommandType::Stop:
        if (value != 0) {
            return invalid("command value must be 0");
        }
        return {};
    case CommandType::Play:
    case CommandType::Seek:
        // Play/Seek 的 value 表示目标位置（微秒）。
        return {};
    case CommandType::Mute:
        if (value > 1) {
            return invalid("mute value must be 0 or 1");
        }
        return {};
    case CommandType::Volume:
        if (value > kMaxVolume) {
            return invalid("volume value must be 0..100");
        }
        return {};
    case CommandType::PlaylistLoop:
        if (value > 2) {
            return invalid("playlist loop mode must be 0..2");
        }
        return {};
    }
    return invalid("unknown command type");
}

WireStatus validateOne(const JoinRequest& message)
{
    // roomId == kAutoRoomId 表示由服务端自动分配空闲房间。
    if (!isKnownRole(message.role)) {
        return invalid("role is not Host or Replica");
    }
    WireStatus status = validateText(message.mac, kMaxMacBytes, "mac", false);
    if (!status.ok()) {
        return status;
    }
    return validateText(message.name, kMaxNameBytes, "name", false);
}

WireStatus validateOne(const JoinReply& message)
{
    if (!withinRange(message.result, 12)) {
        return invalid("join result is out of range");
    }
    if (message.result != JoinResultCode::Ok) {
        return {};
    }
    if (message.roomId == 0) {
        return invalid("roomId must not be 0");
    }
    if (message.token == 0) {
        return invalid("token must not be 0");
    }
    if (message.epoch == 0) {
        return invalid("epoch must not be 0");
    }
    if (isNullGuid(message.sessionId)) {
        return invalid("sessionId must not be null");
    }
    if (message.slot == kUnassignedSlot) {
        return invalid("slot must be assigned");
    }
    return {};
}

WireStatus validateOne(const ResumeRequest& message)
{
    return validateAuth(message.auth);
}

WireStatus validateOne(const ResumeReply& message)
{
    if (!withinRange(message.result, 7)) {
        return invalid("resume result is out of range");
    }
    if (message.result != JoinResultCode::Ok) {
        return {};
    }
    if (message.roomId == 0) {
        return invalid("roomId must not be 0");
    }
    if (message.token == 0) {
        return invalid("token must not be 0");
    }
    if (message.epoch == 0) {
        return invalid("epoch must not be 0");
    }
    if (isNullGuid(message.sessionId)) {
        return invalid("sessionId must not be null");
    }
    if (message.slot == kUnassignedSlot) {
        return invalid("slot must be assigned");
    }
    if (!withinRange(message.phase, 6)) {
        return invalid("phase is out of range");
    }
    return {};
}

WireStatus validateOne(const LeaveRequest& message)
{
    return validateAuth(message.auth);
}

WireStatus validateOne(const LeaveReply& message)
{
    if (!withinRange(message.result, 2)) {
        return invalid("leave result is out of range");
    }
    return {};
}

WireStatus validateOne(const Redirect& message)
{
    WireStatus status = validateText(message.nodeId, kMaxNodeIdBytes, "nodeId", false);
    if (!status.ok()) {
        return status;
    }
    status = validateText(message.host, kMaxHostBytes, "host", false);
    if (!status.ok()) {
        return status;
    }
    if (message.port == 0) {
        return invalid("redirect port must not be 0");
    }
    if (message.epoch == 0) {
        return invalid("epoch must not be 0");
    }
    return {};
}

WireStatus validateOne(const ErrorReply& message)
{
    const auto code = static_cast<unsigned>(message.code);
    if (code < 1 || code > 11) {
        return invalid("error code is out of range");
    }
    return validateText(message.message, kMaxErrorMessageBytes, "error message", true);
}

WireStatus validateOne(const HeartbeatQuery& message)
{
    if (message.roundId == 0) {
        return invalid("heartbeat roundId must not be 0");
    }
    return {};
}

WireStatus validateOne(const HeartbeatReply& message)
{
    if (message.roundId == 0) {
        return invalid("heartbeat roundId must not be 0");
    }
    return {};
}

WireStatus validateOne(const ClockSyncRequest&)
{
    return {};
}

WireStatus validateOne(const ClockSyncReply& message)
{
    if (message.t2 < message.t1) {
        return invalid("clock sync t2 must not be earlier than t1");
    }
    return {};
}

WireStatus validateOne(const RoomSnapshot& message)
{
    if (message.epoch == 0) {
        return invalid("epoch must not be 0");
    }
    if (!withinRange(message.phase, 6)) {
        return invalid("phase is out of range");
    }
    if (message.volume > kMaxVolume) {
        return invalid("volume must be 0..100");
    }
    if (message.playlistLoop > 2) {
        return invalid("playlistLoop must be 0..2");
    }
    for (std::size_t index = 0; index < message.members.size(); ++index) {
        const RoomMemberInfo& member = message.members[index];
        if (isNullGuid(member.sessionId)) {
            return invalid("member sessionId must not be null");
        }
        if (!isKnownRole(member.role)) {
            return invalid("member role is not Host or Replica");
        }
        for (std::size_t other = index + 1; other < message.members.size(); ++other) {
            if (message.members[other].sessionId == member.sessionId) {
                return invalid("duplicate member sessionId");
            }
        }
    }
    WireStatus status = validateHash(message.materialHash, message.phase != Phase::Idle);
    if (!status.ok()) {
        return status;
    }
    if (message.phase != Phase::Idle) {
        if (message.playbackId == 0) {
            return invalid("playbackId must not be 0 for active playback");
        }
        return validateText(message.materialId, kMaxMaterialIdBytes, "materialId", false);
    }
    return validateText(message.materialId, kMaxMaterialIdBytes, "materialId", true);
}

WireStatus validateOne(const ResyncRequest& message)
{
    return validateAuth(message.auth);
}

WireStatus validateOne(const Prepare& message)
{
    WireStatus status = validatePlayback(message.epoch, message.playbackId);
    if (!status.ok()) {
        return status;
    }
    status = validateText(message.materialId, kMaxMaterialIdBytes, "materialId", false);
    if (!status.ok()) {
        return status;
    }
    status = validateHash(message.materialHash, true);
    if (!status.ok()) {
        return status;
    }
    if (message.syncStrictness > 1) {
        return invalid("syncStrictness must be 0 or 1");
    }
    return {};
}

WireStatus validateOne(const Ready& message)
{
    WireStatus status = validateAuth(message.auth);
    if (!status.ok()) {
        return status;
    }
    status = validatePlayback(message.epoch, message.playbackId);
    if (!status.ok()) {
        return status;
    }
    status = validateHash(message.materialHash, message.ready);
    if (!status.ok()) {
        return status;
    }
    return {};
}

WireStatus validateOne(const AllReady& message)
{
    WireStatus status = validatePlayback(message.epoch, message.playbackId);
    if (!status.ok()) {
        return status;
    }
    for (std::size_t index = 0; index < message.readySessions.size(); ++index) {
        const Guid& sessionId = message.readySessions[index];
        if (isNullGuid(sessionId)) {
            return invalid("ready sessionId must not be null");
        }
        for (std::size_t other = index + 1; other < message.readySessions.size(); ++other) {
            if (message.readySessions[other] == sessionId) {
                return invalid("duplicate ready sessionId");
            }
        }
    }
    return {};
}

WireStatus validateOne(const Scheduled& message)
{
    WireStatus status = validatePlayback(message.epoch, message.playbackId);
    if (!status.ok()) {
        return status;
    }
    if (message.startAtHostMonoUs == 0) {
        return invalid("startAtHostMonoUs must not be 0");
    }
    return {};
}

WireStatus validateOne(const Stopped& message)
{
    WireStatus status = validateAuth(message.auth);
    if (!status.ok()) {
        return status;
    }
    status = validatePlayback(message.epoch, message.playbackId);
    if (!status.ok()) {
        return status;
    }
    if (!withinRange(message.reason, 3)) {
        return invalid("stop reason is out of range");
    }
    return {};
}

WireStatus validateOne(const PlaylistUpdate& message)
{
    if (message.epoch == 0) {
        return invalid("epoch must not be 0");
    }
    if (message.playlistRevision == 0) {
        return invalid("playlistRevision must not be 0");
    }
    if (message.loopMode > 2) {
        return invalid("playlist loop mode must be 0..2");
    }
    if (message.entries.size() > kMaxPlaylistEntries) {
        return invalid("playlist update exceeds entry limit");
    }
    for (const PlaylistEntry& entry : message.entries) {
        WireStatus status = validateText(entry.materialId, kMaxMaterialIdBytes, "materialId", false);
        if (!status.ok()) {
            return status;
        }
        status = validateHash(entry.materialHash, true);
        if (!status.ok()) {
            return status;
        }
    }
    return {};
}

WireStatus validateOne(const Timecode& message)
{
    return validatePlayback(message.epoch, message.playbackId);
}

WireStatus validateOne(const HostCommand& message)
{
    WireStatus status = validateAuth(message.auth);
    if (!status.ok()) {
        return status;
    }
    status = validatePlayback(message.epoch, message.playbackId);
    if (!status.ok()) {
        return status;
    }
    if (message.operationId == 0) {
        return invalid("operationId must not be 0");
    }
    if (message.hostSeq == 0) {
        return invalid("hostSeq must not be 0");
    }
    return validateCommandValue(message.command, message.value);
}

WireStatus validateOne(const HostCommandResult& message)
{
    if (message.operationId == 0) {
        return invalid("operationId must not be 0");
    }
    if (message.hostSeq == 0) {
        return invalid("hostSeq must not be 0");
    }
    if (!withinRange(message.result, 5)) {
        return invalid("commit result is out of range");
    }
    return {};
}

WireStatus validateOne(const ControlEvent& message)
{
    WireStatus status = validatePlayback(message.epoch, message.playbackId);
    if (!status.ok()) {
        return status;
    }
    if (message.controlRev == 0) {
        return invalid("controlRev must not be 0");
    }
    if (message.operationId == 0) {
        return invalid("operationId must not be 0");
    }
    if (message.hostSeq == 0) {
        return invalid("hostSeq must not be 0");
    }
    return validateCommandValue(message.command, message.value);
}

WireStatus validateOne(const HostPlaybackSnapshot& message)
{
    WireStatus status = validateAuth(message.auth);
    if (!status.ok()) {
        return status;
    }
    status = validatePlayback(message.epoch, message.playbackId);
    if (!status.ok()) {
        return status;
    }
    if (message.volume > kMaxVolume) {
        return invalid("volume must be 0..100");
    }
    if (message.playlistLoop > 2) {
        return invalid("playlistLoop must be 0..2");
    }
    if (message.playbackMode > 1) {
        return invalid("playbackMode must be 0..1");
    }
    if (message.playbackState > 2) {
        return invalid("playbackState must be 0..2");
    }
    if (message.speedPermille < 100 || message.speedPermille > 4000) {
        return invalid("speedPermille must be 100..4000");
    }
    return {};
}

WireStatus validateOne(const PlaybackFinished& message)
{
    WireStatus status = validateAuth(message.auth);
    if (!status.ok()) {
        return status;
    }
    status = validatePlayback(message.epoch, message.playbackId);
    if (!status.ok()) {
        return status;
    }
    if (message.attempt > 16) {
        return invalid("playback finished attempt exceeds limit");
    }
    return {};
}

WireStatus validateOne(const PlaybackFinishedAck& message)
{
    // 回执可能用于拒绝非法轮次（epoch/playbackId 原样回显），因此只校验路由字段。
    if (message.roomId == 0) {
        return invalid("roomId must not be 0");
    }
    return {};
}

WireStatus validateOne(const HostAck& message)
{
    WireStatus status = validateAuth(message.auth);
    if (!status.ok()) {
        return status;
    }
    if (message.ackFor == 0) {
        return invalid("ackFor must not be 0");
    }
    // v5.7：应答必须带回指令标记，缺标记的应答不认。
    if (message.commandId == 0) {
        return invalid("commandId must not be 0");
    }
    // v5.8：应答信封收发方 GUID 必须存在，否则无法与指令一对一核对。
    if (isNullGuid(message.senderGuid)) {
        return invalid("senderGuid must not be null");
    }
    if (isNullGuid(message.receiverGuid)) {
        return invalid("receiverGuid must not be null");
    }
    if (message.auth.role != Role::Host) {
        return invalid("host ack must come from host");
    }
    return {};
}

WireStatus validateOne(const LightingConfig& message)
{
    if (message.epoch == 0) {
        return invalid("epoch must not be 0");
    }
    if (message.defaultPort == 0) {
        return invalid("lighting defaultPort must not be 0");
    }
    if (message.targets.size() > kMaxLightingTargets) {
        return invalid("lighting target count exceeds limit");
    }
    for (const LightingTarget& target : message.targets) {
        const WireStatus status =
            validateText(target.host, kMaxHostBytes, "lighting target host", false);
        if (!status.ok()) {
            return status;
        }
        if (target.port == 0) {
            return invalid("lighting target port must not be 0");
        }
    }
    return {};
}

WireStatus validateOne(const MaterialBegin& message)
{
    WireStatus status = validateAuth(message.auth);
    if (!status.ok()) {
        return status;
    }
    status = validateText(message.materialId, kMaxMaterialIdBytes, "materialId", false);
    if (!status.ok()) {
        return status;
    }
    status = validateHash(message.materialHash, true);
    if (!status.ok()) {
        return status;
    }
    if (message.sizeBytes == 0) {
        return invalid("material sizeBytes must not be 0");
    }
    return {};
}

WireStatus validateOne(const MaterialChunk& message)
{
    WireStatus status = validateAuth(message.auth);
    if (!status.ok()) {
        return status;
    }
    status = validateHash(message.materialHash, true);
    if (!status.ok()) {
        return status;
    }
    if (message.data.empty()) {
        return invalid("material chunk data must not be empty");
    }
    if (message.data.size() > kMaxMaterialChunkBytes) {
        return invalid("material chunk exceeds block limit");
    }
    return {};
}

WireStatus validateOne(const MaterialEnd& message)
{
    WireStatus status = validateAuth(message.auth);
    if (!status.ok()) {
        return status;
    }
    status = validateHash(message.materialHash, true);
    if (!status.ok()) {
        return status;
    }
    if (message.sizeBytes == 0) {
        return invalid("material sizeBytes must not be 0");
    }
    return {};
}

WireStatus validateOne(const MaterialRequest& message)
{
    WireStatus status = validateAuth(message.auth);
    if (!status.ok()) {
        return status;
    }
    status = validateHash(message.materialHash, true);
    if (!status.ok()) {
        return status;
    }
    if (message.maxBytes == 0 || message.maxBytes > kMaxMaterialChunkBytes) {
        return invalid("material request maxBytes must be 1..block limit");
    }
    return {};
}

WireStatus validateOne(const MaterialData& message)
{
    WireStatus status = validateAuth(message.auth);
    if (!status.ok()) {
        return status;
    }
    status = validateHash(message.materialHash, true);
    if (!status.ok()) {
        return status;
    }
    if (message.data.size() > kMaxMaterialChunkBytes) {
        return invalid("material data exceeds block limit");
    }
    return {};
}

WireStatus validateOne(const MaterialListRequest& message)
{
    if (message.kind > kFileKindLighting) {
        return invalid("material list kind out of range");
    }
    return validateAuth(message.auth);
}

WireStatus validateOne(const MaterialList& message)
{
    if (message.kind > kFileKindLighting) {
        return invalid("material list kind out of range");
    }
    if (message.revision == 0) {
        return invalid("material list revision must not be 0");
    }
    if (message.entries.size() > kMaterialListPageSize) {
        return invalid("material list exceeds page limit");
    }
    if (message.offset % kMaterialListPageSize != 0) {
        return invalid("material list offset must be page-aligned");
    }
    if (!message.last && message.entries.size() != kMaterialListPageSize) {
        return invalid("non-last material list page must be full");
    }
    for (const MaterialListEntry& entry : message.entries) {
        WireStatus status = validateText(entry.materialId, kMaxMaterialIdBytes, "materialId", false);
        if (!status.ok()) {
            return status;
        }
        status = validateHash(entry.materialHash, true);
        if (!status.ok()) {
            return status;
        }
        if (entry.sizeBytes == 0) {
            return invalid("material sizeBytes must not be 0");
        }
    }
    return {};
}

WireStatus validateOne(const MaterialListChanged& message)
{
    if (message.revision == 0) {
        return invalid("material list revision must not be 0");
    }
    return {};
}

WireStatus validateOne(const MaterialDelete& message)
{
    WireStatus status = validateAuth(message.auth);
    if (!status.ok()) {
        return status;
    }
    return validateHash(message.materialHash, true);
}

WireStatus validateOne(const MaterialSelect& message)
{
    if (message.kind > kFileKindLighting) {
        return invalid("material select kind out of range");
    }
    WireStatus status = validateAuth(message.auth);
    if (!status.ok()) {
        return status;
    }
    return validateHash(message.materialHash, true);
}

WireStatus validateOne(const MaterialOperationResult& message)
{
    const auto operation = static_cast<unsigned>(message.operation);
    if (operation < static_cast<unsigned>(MaterialOperation::Upload)
        || operation > static_cast<unsigned>(MaterialOperation::Refresh)) {
        return invalid("material operation is out of range");
    }
    // 刷新是素材库级操作，不对应单个素材：结果里允许 materialHash 为空。
    // 若强制要求非空，播放中被拒绝的刷新回执会被客户端判为协议错误并断链，
    // 分播将陷入“断线→恢复→再被拒”的死循环。
    if (message.operation != MaterialOperation::Refresh) {
        const WireStatus status = validateHash(message.materialHash, true);
        if (!status.ok()) {
            return status;
        }
    }
    return validateText(message.message,
                        kMaxErrorMessageBytes,
                        "material operation message",
                        message.success);
}

WireStatus validateOne(const MaterialCancel& message)
{
    WireStatus status = validateAuth(message.auth);
    if (!status.ok()) {
        return status;
    }
    return validateHash(message.materialHash, true);
}

WireStatus validateOne(const ShutdownRequest& message)
{
    if (message.magic.empty() || message.magic.size() > 64) {
        return invalid("shutdown magic is invalid");
    }
    return {};
}

WireStatus validateOne(const MaterialBatchManifest& message)
{
    if (message.entries.size() > kMaterialBatchEntries) {
        return invalid("material batch manifest exceeds limit");
    }
    for (const MaterialBatchItem& entry : message.entries) {
        WireStatus status =
            validateText(entry.materialId, kMaxMaterialIdBytes, "materialId", false);
        if (!status.ok()) {
            return status;
        }
        status = validateHash(entry.materialHash, true);
        if (!status.ok()) {
            return status;
        }
    }
    return {};
}

WireStatus validateOne(const MaterialBatchPlan& message)
{
    if (message.missingHashes.size() > kMaterialBatchEntries) {
        return invalid("material batch plan exceeds limit");
    }
    for (const std::string& hash : message.missingHashes) {
        const WireStatus status = validateHash(hash, true);
        if (!status.ok()) {
            return status;
        }
    }
    return {};
}

WireStatus validateOne(const SetPortVolume& message)
{
    // 下行不带 auth：连接已认证，仅校验取值范围。
    if (message.volume > kMaxVolume) {
        return invalid("port volume must be 0..100");
    }
    return {};
}

WireStatus validateOne(const PortVolumeReport& message)
{
    const WireStatus status = validateAuth(message.auth);
    if (!status.ok()) {
        return status;
    }
    if (message.volume > kMaxVolume) {
        return invalid("port volume must be 0..100");
    }
    return {};
}

WireStatus validateOne(const LightingResetToInitialState&)
{
    // 空载荷命令，无字段需要校验。
    return {};
}

WireStatus validateOne(const LightingLibrary& message)
{
    if (message.entries.size() > kMaxLightingLibraryEntries) {
        return invalid("lighting library exceeds limit");
    }
    for (const LightingLibraryEntry& entry : message.entries) {
        if (entry.fileName.empty() || entry.fileName.size() > kMaxMaterialIdBytes) {
            return invalid("invalid lighting file name");
        }
        if (entry.name.size() > kMaxMaterialIdBytes ||
            entry.materialId.size() > kMaxMaterialIdBytes) {
            return invalid("invalid lighting entry text");
        }
        if (entry.universes.size() > kMaxLightingUniverses) {
            return invalid("lighting universes exceed limit");
        }
        if (entry.stopPointUs < entry.startPointUs) {
            return invalid("lighting stop point before start point");
        }
    }
    return {};
}

WireStatus validateOne(const SessionKicked& message)
{
    if (message.reason == 0) {
        return invalid("invalid kick reason");
    }
    return {};
}

} // namespace

WireStatus validateFrameHeader(const FrameHeader& header)
{
    if (header.versionMajor != kVersionMajor) {
        return WireStatus{WireError::UnsupportedMajor, "unsupported protocol major version"};
    }
    if (!isKnownMessageType(static_cast<std::uint16_t>(header.type))) {
        return WireStatus{WireError::UnknownMessageType, "unknown message type"};
    }
    if (header.payloadLength > kMaxPayloadBytes) {
        return WireStatus{WireError::FrameTooLarge, "payload exceeds protocol maximum"};
    }
    return {};
}

WireStatus validateMessage(const Message& message)
{
    return std::visit([](const auto& value) { return validateOne(value); }, message);
}

} // namespace syncplayer::protocol
