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

WireStatus validateSessionForRole(Role role, SessionId sessionId, bool allowUnassigned)
{
    if (allowUnassigned && sessionId == kUnassignedSessionId) {
        return {};
    }
    if (!isKnownRole(role)) {
        return invalid("role is not Host or Replica");
    }
    if (role == Role::Host) {
        if (sessionId != 0) {
            return invalid("host sessionId must be 0");
        }
        return {};
    }
    if (sessionId > kMaxReplicaSessionId) {
        return invalid("replica sessionId must be 0..7");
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
    case CommandType::Play:
    case CommandType::Pause:
    case CommandType::Stop:
        if (value != 0) {
            return invalid("command value must be 0");
        }
        return {};
    case CommandType::Seek:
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
    }
    return invalid("unknown command type");
}

WireStatus validateOne(const JoinRequest& message)
{
    if (message.roomId == 0) {
        return invalid("roomId must not be 0");
    }
    if (!isKnownRole(message.role)) {
        return invalid("role is not Host or Replica");
    }
    if (message.sessionId != kUnassignedSessionId) {
        return invalid("Join sessionId must be unassigned (0xFF)");
    }
    WireStatus status = validateText(message.mac, kMaxMacBytes, "mac", false);
    if (!status.ok()) {
        return status;
    }
    return validateText(message.name, kMaxNameBytes, "name", false);
}

WireStatus validateOne(const JoinReply& message)
{
    if (!withinRange(message.result, 7)) {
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
    if (message.sessionId > kMaxReplicaSessionId) {
        return invalid("sessionId must be 0..7");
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
    if (message.sessionId > kMaxReplicaSessionId) {
        return invalid("sessionId must be 0..7");
    }
    if (!withinRange(message.phase, 5)) {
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
    if (message.replyMask == 0) {
        return invalid("heartbeat replyMask must not be 0");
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
    if (!withinRange(message.phase, 5)) {
        return invalid("phase is out of range");
    }
    if (message.volume > kMaxVolume) {
        return invalid("volume must be 0..100");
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
    status = validateHash(message.lightingHash, false);
    if (!status.ok()) {
        return status;
    }
    return validateText(message.lightingId, kMaxLightingIdBytes, "lightingId", true);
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
    status = validateHash(message.lightingHash, false);
    if (!status.ok()) {
        return status;
    }
    return validateText(message.lightingId, kMaxLightingIdBytes, "lightingId", true);
}

WireStatus validateOne(const AllReady& message)
{
    return validatePlayback(message.epoch, message.playbackId);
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
