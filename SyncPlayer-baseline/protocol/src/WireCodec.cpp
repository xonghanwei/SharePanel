#include "syncplayer/protocol/WireCodec.h"

#include <cstddef>
#include <type_traits>
#include <utility>

namespace syncplayer::protocol {
namespace {

void encodeGuid(PayloadWriter& writer, const Guid& guid);
WireStatus decodeGuid(PayloadReader& reader, Guid& guid);

WireStatus fail(WireError code, std::string detail)
{
    return WireStatus{code, std::move(detail)};
}

void appendLe16(std::vector<std::uint8_t>& out, std::uint16_t value)
{
    out.push_back(static_cast<std::uint8_t>(value & 0xFFu));
    out.push_back(static_cast<std::uint8_t>((value >> 8) & 0xFFu));
}

void appendLe32(std::vector<std::uint8_t>& out, std::uint32_t value)
{
    for (int shift = 0; shift < 32; shift += 8) {
        out.push_back(static_cast<std::uint8_t>((value >> shift) & 0xFFu));
    }
}

void appendLe64(std::vector<std::uint8_t>& out, std::uint64_t value)
{
    for (int shift = 0; shift < 64; shift += 8) {
        out.push_back(static_cast<std::uint8_t>((value >> shift) & 0xFFu));
    }
}

std::uint16_t readLe16(const std::uint8_t* data)
{
    return static_cast<std::uint16_t>(data[0])
        | static_cast<std::uint16_t>(static_cast<std::uint16_t>(data[1]) << 8);
}

std::uint32_t readLe32(const std::uint8_t* data)
{
    std::uint32_t value = 0;
    for (int index = 0; index < 4; ++index) {
        value |= static_cast<std::uint32_t>(data[index]) << (index * 8);
    }
    return value;
}

std::uint64_t readLe64(const std::uint8_t* data)
{
    std::uint64_t value = 0;
    for (int index = 0; index < 8; ++index) {
        value |= static_cast<std::uint64_t>(data[index]) << (index * 8);
    }
    return value;
}

bool isContinuation(std::uint8_t byte)
{
    return (byte & 0xC0u) == 0x80u;
}

bool isValidUtf8(const std::uint8_t* data, std::size_t size)
{
    std::size_t index = 0;
    while (index < size) {
        const std::uint8_t first = data[index];
        if (first < 0x80u) {
            ++index;
            continue;
        }
        if (first >= 0xC2u && first <= 0xDFu) {
            if (index + 1 >= size || !isContinuation(data[index + 1])) {
                return false;
            }
            index += 2;
            continue;
        }
        if (first >= 0xE0u && first <= 0xEFu) {
            if (index + 2 >= size) {
                return false;
            }
            const std::uint8_t second = data[index + 1];
            const std::uint8_t third = data[index + 2];
            if (!isContinuation(second) || !isContinuation(third)) {
                return false;
            }
            if (first == 0xE0u && second < 0xA0u) {
                return false;
            }
            if (first == 0xEDu && second > 0x9Fu) {
                return false;
            }
            index += 3;
            continue;
        }
        if (first >= 0xF0u && first <= 0xF4u) {
            if (index + 3 >= size) {
                return false;
            }
            const std::uint8_t second = data[index + 1];
            const std::uint8_t third = data[index + 2];
            const std::uint8_t fourth = data[index + 3];
            if (!isContinuation(second) || !isContinuation(third) || !isContinuation(fourth)) {
                return false;
            }
            if (first == 0xF0u && second < 0x90u) {
                return false;
            }
            if (first == 0xF4u && second > 0x8Fu) {
                return false;
            }
            index += 4;
            continue;
        }
        return false;
    }
    return true;
}

WireStatus parseHeader(const std::uint8_t* data,
                       std::size_t available,
                       std::uint32_t maxPayloadBytes,
                       FrameHeader& header,
                       std::size_t& totalBytes)
{
    if (available < kFrameHeaderBytes) {
        return fail(WireError::NeedMoreData, "need complete frame header");
    }
    if (readLe16(data) != kMagic) {
        return fail(WireError::BadMagic, "magic does not match SP");
    }
    header.versionMajor = data[2];
    header.versionMinor = data[3];
    if (header.versionMajor != kVersionMajor) {
        return fail(WireError::UnsupportedMajor, "unsupported protocol major version");
    }
    const std::uint16_t rawType = readLe16(data + 4);
    if (!isKnownMessageType(rawType)) {
        return fail(WireError::UnknownMessageType, "unknown message type");
    }
    header.type = static_cast<MessageType>(rawType);
    header.flags = readLe16(data + 6);
    header.payloadLength = readLe32(data + 8);
    if (header.payloadLength > maxPayloadBytes) {
        return fail(WireError::FrameTooLarge, "payload exceeds configured maximum");
    }
    totalBytes = kFrameHeaderBytes + header.payloadLength;
    return {};
}

void encodeAuth(PayloadWriter& writer, const AuthBlock& auth)
{
    writer.writeU64(auth.roomId);
    writer.writeU8(static_cast<std::uint8_t>(auth.role));
    encodeGuid(writer, auth.sessionId);
    writer.writeU64(auth.token);
}

WireStatus decodeAuth(PayloadReader& reader, AuthBlock& auth)
{
    WireStatus status = reader.readU64(auth.roomId);
    if (!status.ok()) {
        return status;
    }
    std::uint8_t role = 0;
    status = reader.readU8(role);
    if (!status.ok()) {
        return status;
    }
    auth.role = static_cast<Role>(role);
    status = decodeGuid(reader, auth.sessionId);
    if (!status.ok()) {
        return status;
    }
    return reader.readU64(auth.token);
}

// v5.8：GUID 固定 16 字节，逐字节写出/读入。
void encodeGuid(PayloadWriter& writer, const Guid& guid)
{
    for (const std::uint8_t byte : guid) {
        writer.writeU8(byte);
    }
}

WireStatus decodeGuid(PayloadReader& reader, Guid& guid)
{
    for (std::uint8_t& byte : guid) {
        const WireStatus status = reader.readU8(byte);
        if (!status.ok()) {
            return status;
        }
    }
    return {};
}

template <typename Enum>
WireStatus decodeEnum(PayloadReader& reader, Enum& value)
{
    std::uint8_t raw = 0;
    const WireStatus status = reader.readU8(raw);
    if (!status.ok()) {
        return status;
    }
    value = static_cast<Enum>(raw);
    return {};
}

#define SP_WIRE_TRY(expr)             \
    do {                              \
        const WireStatus s__ = (expr); \
        if (!s__.ok()) {              \
            return s__;               \
        }                             \
    } while (false)

void encodePayload(PayloadWriter& writer, const JoinRequest& message)
{
    writer.writeU8(static_cast<std::uint8_t>(message.role));
    writer.writeU64(message.roomId);
    writer.writeString(message.mac);
    writer.writeString(message.name);
    encodeGuid(writer, message.endpointGuid);
    // v5.10 扩展：tag=1 携带本端配置 JSON；空串不写，保持旧帧字节不变。
    if (!message.configJson.empty()) {
        writer.writeU16(1);
        writer.writeU16(static_cast<std::uint16_t>(2 + message.configJson.size()));
        writer.writeString(message.configJson);
    }
}

void encodePayload(PayloadWriter& writer, const JoinReply& message)
{
    writer.writeU8(static_cast<std::uint8_t>(message.result));
    writer.writeU64(message.roomId);
    encodeGuid(writer, message.sessionId);
    writer.writeU8(message.slot);
    writer.writeU64(message.token);
    writer.writeU64(message.epoch);
    writer.writeU64(message.serverEpoch);
}

void encodePayload(PayloadWriter& writer, const ResumeRequest& message)
{
    encodeAuth(writer, message.auth);
    writer.writeU64(message.epoch);
    writer.writeU32(message.lastControlRev);
}

void encodePayload(PayloadWriter& writer, const ResumeReply& message)
{
    writer.writeU8(static_cast<std::uint8_t>(message.result));
    writer.writeU64(message.roomId);
    encodeGuid(writer, message.sessionId);
    writer.writeU8(message.slot);
    writer.writeU64(message.token);
    writer.writeU64(message.epoch);
    writer.writeU32(message.controlRev);
    writer.writeU64(message.playbackId);
    writer.writeU8(static_cast<std::uint8_t>(message.phase));
}

void encodePayload(PayloadWriter& writer, const LeaveRequest& message)
{
    encodeAuth(writer, message.auth);
}

void encodePayload(PayloadWriter& writer, const LeaveReply& message)
{
    writer.writeU8(static_cast<std::uint8_t>(message.result));
}

void encodePayload(PayloadWriter& writer, const Redirect& message)
{
    writer.writeString(message.nodeId);
    writer.writeString(message.host);
    writer.writeU16(message.port);
    writer.writeU64(message.epoch);
}

void encodePayload(PayloadWriter& writer, const ErrorReply& message)
{
    writer.writeU16(static_cast<std::uint16_t>(message.code));
    writer.writeBool(message.retryable);
    writer.writeU32(message.retryAfterMs);
    writer.writeU64(message.epoch);
    writer.writeString(message.message);
}

void encodePayload(PayloadWriter& writer, const HeartbeatQuery& message)
{
    writer.writeU32(message.roundId);
}

void encodePayload(PayloadWriter& writer, const HeartbeatReply& message)
{
    writer.writeU32(message.roundId);
}

void encodePayload(PayloadWriter& writer, const ClockSyncRequest& message)
{
    writer.writeU64(message.t0);
}

void encodePayload(PayloadWriter& writer, const ClockSyncReply& message)
{
    writer.writeU64(message.t0);
    writer.writeU64(message.t1);
    writer.writeU64(message.t2);
}

void encodePayload(PayloadWriter& writer, const RoomSnapshot& message)
{
    writer.writeU64(message.epoch);
    writer.writeU64(message.playbackId);
    writer.writeU8(static_cast<std::uint8_t>(message.phase));
    writer.writeU32(message.controlRev);
    writer.writeString(message.materialId);
    writer.writeString(message.materialHash);
    writer.writeU32(message.playlistRevision);
    writer.writeU64(message.positionUs);
    writer.writeBool(message.playing);
    writer.writeBool(message.muted);
    writer.writeU8(message.volume);
    writer.writeU16(static_cast<std::uint16_t>(message.members.size()));
    for (const RoomMemberInfo& member : message.members) {
        encodeGuid(writer, member.sessionId);
        writer.writeU8(member.slot);
        writer.writeU8(static_cast<std::uint8_t>(member.role));
        writer.writeBool(member.ready);
        writer.writeBool(member.stopped);
    }
    writer.writeU64(message.serverMonoUs);
    writer.writeU32(message.playlistIndex);
    writer.writeU8(message.playlistLoop);
    writer.writeBool(message.autoPlay);
    writer.writeU64(message.nextKeyframeUs);
}

void encodePayload(PayloadWriter& writer, const ResyncRequest& message)
{
    encodeAuth(writer, message.auth);
    writer.writeU64(message.epoch);
    writer.writeU32(message.lastControlRev);
}

void encodePayload(PayloadWriter& writer, const Prepare& message)
{
    writer.writeU64(message.epoch);
    writer.writeU64(message.playbackId);
    writer.writeString(message.materialId);
    writer.writeString(message.materialHash);
    writer.writeU32(message.playlistRevision);
    writer.writeU32(message.playlistIndex);
    writer.writeU64(message.startPositionUs);
    writer.writeU8(message.syncStrictness);
    writer.writeU64(message.commandId);
    encodeGuid(writer, message.senderGuid);
    encodeGuid(writer, message.receiverGuid);
    writer.writeU64(message.sentMonoUs);
}

void encodePayload(PayloadWriter& writer, const Ready& message)
{
    encodeAuth(writer, message.auth);
    writer.writeU64(message.epoch);
    writer.writeU64(message.playbackId);
    writer.writeString(message.materialHash);
    writer.writeBool(message.ready);
}

void encodePayload(PayloadWriter& writer, const AllReady& message)
{
    writer.writeU64(message.epoch);
    writer.writeU64(message.playbackId);
    writer.writeU16(static_cast<std::uint16_t>(message.readySessions.size()));
    for (const Guid& sessionId : message.readySessions) {
        encodeGuid(writer, sessionId);
    }
}

void encodePayload(PayloadWriter& writer, const Scheduled& message)
{
    writer.writeU64(message.epoch);
    writer.writeU64(message.playbackId);
    writer.writeU64(message.startAtHostMonoUs);
    writer.writeU64(message.startPositionUs);
    writer.writeU64(message.commandId);
    encodeGuid(writer, message.senderGuid);
    encodeGuid(writer, message.receiverGuid);
    writer.writeU64(message.sentMonoUs);
}

void encodePayload(PayloadWriter& writer, const Stopped& message)
{
    encodeAuth(writer, message.auth);
    writer.writeU64(message.epoch);
    writer.writeU64(message.playbackId);
    writer.writeU8(static_cast<std::uint8_t>(message.reason));
}

void encodePayload(PayloadWriter& writer, const PlaylistUpdate& message)
{
    writer.writeU64(message.epoch);
    writer.writeU32(message.playlistRevision);
    writer.writeU8(message.loopMode);
    writer.writeU32(static_cast<std::uint32_t>(message.entries.size()));
    for (const PlaylistEntry& entry : message.entries) {
        writer.writeString(entry.materialId);
        writer.writeString(entry.materialHash);
    }
}

void encodePayload(PayloadWriter& writer, const Timecode& message)
{
    writer.writeU64(message.epoch);
    writer.writeU64(message.playbackId);
    writer.writeU32(message.sampleSeq);
    writer.writeU64(message.serverMonoUs);
    writer.writeU64(message.positionUs);
    writer.writeBool(message.playing);
    writer.writeU64(message.nextKeyframeUs);
    writer.writeU64(message.lastFramePtsUs);
    writer.writeU64(message.lastFramePresentServerUs);
    writer.writeU64(message.presentedFrames);
    writer.writeU64(message.droppedFrames);
}

void encodePayload(PayloadWriter& writer, const HostCommand& message)
{
    encodeAuth(writer, message.auth);
    writer.writeU64(message.epoch);
    writer.writeU64(message.playbackId);
    writer.writeU64(message.operationId);
    writer.writeU64(message.hostSeq);
    writer.writeU8(static_cast<std::uint8_t>(message.command));
    writer.writeU64(message.value);
}

void encodePayload(PayloadWriter& writer, const HostCommandResult& message)
{
    writer.writeU64(message.operationId);
    writer.writeU64(message.hostSeq);
    writer.writeU8(static_cast<std::uint8_t>(message.result));
    writer.writeU32(message.controlRev);
    writer.writeU64(message.epoch);
    writer.writeU64(message.playbackId);
    writer.writeU64(message.startAtServerMonoUs);
}

void encodePayload(PayloadWriter& writer, const ControlEvent& message)
{
    writer.writeU64(message.epoch);
    writer.writeU64(message.playbackId);
    writer.writeU32(message.controlRev);
    writer.writeU64(message.operationId);
    writer.writeU64(message.hostSeq);
    writer.writeU8(static_cast<std::uint8_t>(message.command));
    writer.writeU64(message.value);
    writer.writeU64(message.serverMonoUs);
    writer.writeU64(message.startAtServerMonoUs);
    writer.writeU64(message.commandId);
    encodeGuid(writer, message.senderGuid);
    encodeGuid(writer, message.receiverGuid);
    writer.writeU64(message.sentMonoUs);
}

void encodePayload(PayloadWriter& writer, const HostPlaybackSnapshot& message)
{
    encodeAuth(writer, message.auth);
    writer.writeU64(message.epoch);
    writer.writeU64(message.playbackId);
    writer.writeU32(message.controlRev);
    writer.writeBool(message.playing);
    writer.writeU64(message.positionUs);
    writer.writeU64(message.hostMonoUs);
    writer.writeU8(message.volume);
    writer.writeBool(message.muted);
    writer.writeU8(message.playlistLoop);
    writer.writeBool(message.autoPlay);
    writer.writeU16(message.speedPermille);
    writer.writeU8(message.playbackMode);
    writer.writeU8(message.playbackState);
    writer.writeU32(message.playlistIndex);
    writer.writeU64(message.frameSeq);
    writer.writeU64(static_cast<std::uint64_t>(message.lastFramePtsUs));
}

void encodePayload(PayloadWriter& writer, const PlaybackFinished& message)
{
    encodeAuth(writer, message.auth);
    writer.writeU64(message.epoch);
    writer.writeU64(message.playbackId);
    writer.writeU32(message.controlRev);
    writer.writeU64(message.finishPositionUs);
    writer.writeU64(message.hostMonoUs);
    writer.writeU8(message.attempt);
    writer.writeU8(message.cause);
}

void encodePayload(PayloadWriter& writer, const PlaybackFinishedAck& message)
{
    writer.writeU64(message.roomId);
    writer.writeU64(message.epoch);
    writer.writeU64(message.playbackId);
    writer.writeU32(message.controlRev);
    writer.writeU64(message.finishPositionUs);
    writer.writeU8(message.attemptEcho);
    writer.writeU8(static_cast<std::uint8_t>(message.result));
    writer.writeU64(message.mirrorPositionUs);
    writer.writeU64(message.serverMonoUs);
}

void encodePayload(PayloadWriter& writer, const HostAck& message)
{
    encodeAuth(writer, message.auth);
    writer.writeU8(message.ackFor);
    writer.writeU64(message.epoch);
    writer.writeU64(message.playbackId);
    writer.writeU64(message.commandId);
    writer.writeU64(message.hostMonoUs);
    encodeGuid(writer, message.senderGuid);
    encodeGuid(writer, message.receiverGuid);
}

void encodePayload(PayloadWriter& writer, const LightingConfig& message)
{
    writer.writeU64(message.epoch);
    writer.writeU16(message.defaultPort);
    writer.writeBool(message.allowLocalOverride);
    writer.writeU16(static_cast<std::uint16_t>(message.targets.size()));
    for (const LightingTarget& target : message.targets) {
        writer.writeString(target.host);
        writer.writeU16(target.port);
    }
}

void encodePayload(PayloadWriter& writer, const MaterialBegin& message)
{
    encodeAuth(writer, message.auth);
    writer.writeString(message.materialId);
    writer.writeString(message.materialHash);
    writer.writeU64(message.sizeBytes);
}

void encodePayload(PayloadWriter& writer, const MaterialChunk& message)
{
    encodeAuth(writer, message.auth);
    writer.writeString(message.materialHash);
    writer.writeU64(message.offset);
    writer.writeBytes(message.data);
}

void encodePayload(PayloadWriter& writer, const MaterialEnd& message)
{
    encodeAuth(writer, message.auth);
    writer.writeString(message.materialHash);
    writer.writeU64(message.sizeBytes);
}

void encodePayload(PayloadWriter& writer, const MaterialRequest& message)
{
    encodeAuth(writer, message.auth);
    writer.writeString(message.materialHash);
    writer.writeU64(message.offset);
    writer.writeU32(message.maxBytes);
}

void encodePayload(PayloadWriter& writer, const MaterialData& message)
{
    encodeAuth(writer, message.auth);
    writer.writeString(message.materialHash);
    writer.writeU64(message.offset);
    writer.writeBool(message.last);
    writer.writeBytes(message.data);
}

void encodePayload(PayloadWriter& writer, const MaterialListRequest& message)
{
    encodeAuth(writer, message.auth);
    writer.writeU32(message.offset);
    writer.writeU8(message.kind);
}

void encodePayload(PayloadWriter& writer, const MaterialList& message)
{
    writer.writeU64(message.revision);
    writer.writeU32(message.offset);
    writer.writeBool(message.last);
    writer.writeU32(static_cast<std::uint32_t>(message.entries.size()));
    for (const MaterialListEntry& entry : message.entries) {
        writer.writeString(entry.materialId);
        writer.writeString(entry.materialHash);
        writer.writeU64(entry.sizeBytes);
    }
    writer.writeU8(message.kind);
}

void encodePayload(PayloadWriter& writer, const MaterialListChanged& message)
{
    writer.writeU64(message.revision);
}

void encodePayload(PayloadWriter& writer, const MaterialDelete& message)
{
    encodeAuth(writer, message.auth);
    writer.writeString(message.materialHash);
}

void encodePayload(PayloadWriter& writer, const MaterialSelect& message)
{
    encodeAuth(writer, message.auth);
    writer.writeString(message.materialHash);
    writer.writeU8(message.kind);
    writer.writeU32(message.playlistIndex);
}

void encodePayload(PayloadWriter& writer, const MaterialOperationResult& message)
{
    writer.writeU8(static_cast<std::uint8_t>(message.operation));
    writer.writeString(message.materialHash);
    writer.writeBool(message.success);
    writer.writeString(message.message);
}

void encodePayload(PayloadWriter& writer, const MaterialCancel& message)
{
    encodeAuth(writer, message.auth);
    writer.writeString(message.materialHash);
}

void encodePayload(PayloadWriter& writer, const ShutdownRequest& message)
{
    writer.writeString(message.magic);
}

void encodePayload(PayloadWriter& writer, const MaterialBatchManifest& message)
{
    writer.writeU32(static_cast<std::uint32_t>(message.entries.size()));
    for (const MaterialBatchItem& entry : message.entries) {
        writer.writeString(entry.materialId);
        writer.writeString(entry.materialHash);
        writer.writeU64(entry.sizeBytes);
    }
}

void encodePayload(PayloadWriter& writer, const MaterialBatchPlan& message)
{
    writer.writeU32(message.total);
    writer.writeU32(static_cast<std::uint32_t>(message.missingHashes.size()));
    for (const std::string& hash : message.missingHashes) {
        writer.writeString(hash);
    }
}

void encodePayload(PayloadWriter& writer, const SetPortVolume& message)
{
    writer.writeU8(message.volume);
    writer.writeBool(message.muted);
}

void encodePayload(PayloadWriter& writer, const PortVolumeReport& message)
{
    encodeAuth(writer, message.auth);
    writer.writeU8(message.volume);
    writer.writeBool(message.muted);
}

void encodePayload(PayloadWriter&, const LightingResetToInitialState&)
{
    // 空载荷：命令本身即语义，触发一次「灯光复位到初始状态」。
}

void encodePayload(PayloadWriter& writer, const LightingLibrary& message)
{
    writer.writeU16(static_cast<std::uint16_t>(message.entries.size()));
    for (const LightingLibraryEntry& entry : message.entries) {
        writer.writeString(entry.fileName);
        writer.writeString(entry.name);
        writer.writeString(entry.materialId);
        writer.writeU16(entry.frameRateX100);
        writer.writeU16(static_cast<std::uint16_t>(entry.universes.size()));
        for (const std::uint16_t universe : entry.universes) {
            writer.writeU16(universe);
        }
        writer.writeU64(entry.durationUs);
        writer.writeU64(static_cast<std::uint64_t>(entry.startPointUs));
        writer.writeU64(static_cast<std::uint64_t>(entry.stopPointUs));
    }
}

void encodePayload(PayloadWriter& writer, const SessionKicked& message)
{
    writer.writeU8(message.reason);
}

WireStatus decodePayload(PayloadReader& reader, JoinRequest& message)
{
    SP_WIRE_TRY(decodeEnum(reader, message.role));
    SP_WIRE_TRY(reader.readU64(message.roomId));
    SP_WIRE_TRY(reader.readString(message.mac, kMaxMacBytes));
    SP_WIRE_TRY(reader.readString(message.name, kMaxNameBytes));
    SP_WIRE_TRY(decodeGuid(reader, message.endpointGuid));
    bool hasConfig = false;
    while (!reader.empty()) {
        std::uint16_t tag = 0;
        std::uint16_t length = 0;
        SP_WIRE_TRY(reader.readU16(tag));
        SP_WIRE_TRY(reader.readU16(length));
        if (tag != 1) {
            return fail(WireError::InvalidExtension, "unknown join extension tag");
        }
        if (hasConfig) {
            return fail(WireError::InvalidExtension, "duplicate join extension tag");
        }
        const std::size_t before = reader.remaining();
        SP_WIRE_TRY(reader.readString(message.configJson, kMaxConfigJsonBytes));
        if (before - reader.remaining() != length) {
            return fail(WireError::InvalidLength, "join config extension length mismatch");
        }
        hasConfig = true;
    }
    return {};
}

WireStatus decodePayload(PayloadReader& reader, JoinReply& message)
{
    SP_WIRE_TRY(decodeEnum(reader, message.result));
    SP_WIRE_TRY(reader.readU64(message.roomId));
    SP_WIRE_TRY(decodeGuid(reader, message.sessionId));
    SP_WIRE_TRY(reader.readU8(message.slot));
    SP_WIRE_TRY(reader.readU64(message.token));
    SP_WIRE_TRY(reader.readU64(message.epoch));
    SP_WIRE_TRY(reader.readU64(message.serverEpoch));
    return {};
}

WireStatus decodePayload(PayloadReader& reader, ResumeRequest& message)
{
    SP_WIRE_TRY(decodeAuth(reader, message.auth));
    SP_WIRE_TRY(reader.readU64(message.epoch));
    SP_WIRE_TRY(reader.readU32(message.lastControlRev));
    return {};
}

WireStatus decodePayload(PayloadReader& reader, ResumeReply& message)
{
    SP_WIRE_TRY(decodeEnum(reader, message.result));
    SP_WIRE_TRY(reader.readU64(message.roomId));
    SP_WIRE_TRY(decodeGuid(reader, message.sessionId));
    SP_WIRE_TRY(reader.readU8(message.slot));
    SP_WIRE_TRY(reader.readU64(message.token));
    SP_WIRE_TRY(reader.readU64(message.epoch));
    SP_WIRE_TRY(reader.readU32(message.controlRev));
    SP_WIRE_TRY(reader.readU64(message.playbackId));
    SP_WIRE_TRY(decodeEnum(reader, message.phase));
    return {};
}

WireStatus decodePayload(PayloadReader& reader, LeaveRequest& message)
{
    return decodeAuth(reader, message.auth);
}

WireStatus decodePayload(PayloadReader& reader, LeaveReply& message)
{
    return decodeEnum(reader, message.result);
}

WireStatus decodePayload(PayloadReader& reader, Redirect& message)
{
    SP_WIRE_TRY(reader.readString(message.nodeId, kMaxNodeIdBytes));
    SP_WIRE_TRY(reader.readString(message.host, kMaxHostBytes));
    SP_WIRE_TRY(reader.readU16(message.port));
    SP_WIRE_TRY(reader.readU64(message.epoch));
    return {};
}

WireStatus decodePayload(PayloadReader& reader, ErrorReply& message)
{
    std::uint16_t code = 0;
    SP_WIRE_TRY(reader.readU16(code));
    message.code = static_cast<ErrorCode>(code);
    SP_WIRE_TRY(reader.readBool(message.retryable));
    SP_WIRE_TRY(reader.readU32(message.retryAfterMs));
    SP_WIRE_TRY(reader.readU64(message.epoch));
    SP_WIRE_TRY(reader.readString(message.message, kMaxErrorMessageBytes));
    return {};
}

WireStatus decodePayload(PayloadReader& reader, HeartbeatQuery& message)
{
    return reader.readU32(message.roundId);
}

WireStatus decodePayload(PayloadReader& reader, HeartbeatReply& message)
{
    return reader.readU32(message.roundId);
}

WireStatus decodePayload(PayloadReader& reader, ClockSyncRequest& message)
{
    return reader.readU64(message.t0);
}

WireStatus decodePayload(PayloadReader& reader, ClockSyncReply& message)
{
    SP_WIRE_TRY(reader.readU64(message.t0));
    SP_WIRE_TRY(reader.readU64(message.t1));
    SP_WIRE_TRY(reader.readU64(message.t2));
    return {};
}

WireStatus decodePayload(PayloadReader& reader, RoomSnapshot& message)
{
    SP_WIRE_TRY(reader.readU64(message.epoch));
    SP_WIRE_TRY(reader.readU64(message.playbackId));
    SP_WIRE_TRY(decodeEnum(reader, message.phase));
    SP_WIRE_TRY(reader.readU32(message.controlRev));
    SP_WIRE_TRY(reader.readString(message.materialId, kMaxMaterialIdBytes));
    SP_WIRE_TRY(reader.readString(message.materialHash, kMaxMaterialHashBytes));
    SP_WIRE_TRY(reader.readU32(message.playlistRevision));
    SP_WIRE_TRY(reader.readU64(message.positionUs));
    SP_WIRE_TRY(reader.readBool(message.playing));
    SP_WIRE_TRY(reader.readBool(message.muted));
    SP_WIRE_TRY(reader.readU8(message.volume));
    std::uint16_t memberCount = 0;
    SP_WIRE_TRY(reader.readU16(memberCount));
    if (memberCount > kMaxRoomMembers) {
        return fail(WireError::InvalidField, "room member list exceeds limit");
    }
    message.members.clear();
    message.members.reserve(memberCount);
    for (std::uint16_t index = 0; index < memberCount; ++index) {
        RoomMemberInfo member;
        SP_WIRE_TRY(decodeGuid(reader, member.sessionId));
        SP_WIRE_TRY(reader.readU8(member.slot));
        std::uint8_t role = 0;
        SP_WIRE_TRY(reader.readU8(role));
        member.role = static_cast<Role>(role);
        SP_WIRE_TRY(reader.readBool(member.ready));
        SP_WIRE_TRY(reader.readBool(member.stopped));
        message.members.push_back(member);
    }
    SP_WIRE_TRY(reader.readU64(message.serverMonoUs));
    SP_WIRE_TRY(reader.readU32(message.playlistIndex));
    SP_WIRE_TRY(reader.readU8(message.playlistLoop));
    SP_WIRE_TRY(reader.readBool(message.autoPlay));
    SP_WIRE_TRY(reader.readU64(message.nextKeyframeUs));
    return {};
}

WireStatus decodePayload(PayloadReader& reader, ResyncRequest& message)
{
    SP_WIRE_TRY(decodeAuth(reader, message.auth));
    SP_WIRE_TRY(reader.readU64(message.epoch));
    SP_WIRE_TRY(reader.readU32(message.lastControlRev));
    return {};
}

WireStatus decodePayload(PayloadReader& reader, Prepare& message)
{
    SP_WIRE_TRY(reader.readU64(message.epoch));
    SP_WIRE_TRY(reader.readU64(message.playbackId));
    SP_WIRE_TRY(reader.readString(message.materialId, kMaxMaterialIdBytes));
    SP_WIRE_TRY(reader.readString(message.materialHash, kMaxMaterialHashBytes));
    SP_WIRE_TRY(reader.readU32(message.playlistRevision));
    SP_WIRE_TRY(reader.readU32(message.playlistIndex));
    SP_WIRE_TRY(reader.readU64(message.startPositionUs));
    SP_WIRE_TRY(reader.readU8(message.syncStrictness));
    SP_WIRE_TRY(reader.readU64(message.commandId));
    SP_WIRE_TRY(decodeGuid(reader, message.senderGuid));
    SP_WIRE_TRY(decodeGuid(reader, message.receiverGuid));
    SP_WIRE_TRY(reader.readU64(message.sentMonoUs));
    return {};
}

WireStatus decodePayload(PayloadReader& reader, Ready& message)
{
    SP_WIRE_TRY(decodeAuth(reader, message.auth));
    SP_WIRE_TRY(reader.readU64(message.epoch));
    SP_WIRE_TRY(reader.readU64(message.playbackId));
    SP_WIRE_TRY(reader.readString(message.materialHash, kMaxMaterialHashBytes));
    SP_WIRE_TRY(reader.readBool(message.ready));
    return {};
}

WireStatus decodePayload(PayloadReader& reader, AllReady& message)
{
    SP_WIRE_TRY(reader.readU64(message.epoch));
    SP_WIRE_TRY(reader.readU64(message.playbackId));
    std::uint16_t count = 0;
    SP_WIRE_TRY(reader.readU16(count));
    if (count > kMaxRoomMembers) {
        return fail(WireError::InvalidField, "all-ready list exceeds limit");
    }
    message.readySessions.clear();
    message.readySessions.reserve(count);
    for (std::uint16_t index = 0; index < count; ++index) {
        Guid sessionId{};
        SP_WIRE_TRY(decodeGuid(reader, sessionId));
        message.readySessions.push_back(sessionId);
    }
    return {};
}

WireStatus decodePayload(PayloadReader& reader, Scheduled& message)
{
    SP_WIRE_TRY(reader.readU64(message.epoch));
    SP_WIRE_TRY(reader.readU64(message.playbackId));
    SP_WIRE_TRY(reader.readU64(message.startAtHostMonoUs));
    SP_WIRE_TRY(reader.readU64(message.startPositionUs));
    SP_WIRE_TRY(reader.readU64(message.commandId));
    SP_WIRE_TRY(decodeGuid(reader, message.senderGuid));
    SP_WIRE_TRY(decodeGuid(reader, message.receiverGuid));
    SP_WIRE_TRY(reader.readU64(message.sentMonoUs));
    return {};
}

WireStatus decodePayload(PayloadReader& reader, Stopped& message)
{
    SP_WIRE_TRY(decodeAuth(reader, message.auth));
    SP_WIRE_TRY(reader.readU64(message.epoch));
    SP_WIRE_TRY(reader.readU64(message.playbackId));
    SP_WIRE_TRY(decodeEnum(reader, message.reason));
    return {};
}

WireStatus decodePayload(PayloadReader& reader, PlaylistUpdate& message)
{
    SP_WIRE_TRY(reader.readU64(message.epoch));
    SP_WIRE_TRY(reader.readU32(message.playlistRevision));
    SP_WIRE_TRY(reader.readU8(message.loopMode));
    std::uint32_t count = 0;
    SP_WIRE_TRY(reader.readU32(count));
    if (count > kMaxPlaylistEntries) {
        return fail(WireError::InvalidLength, "playlist update exceeds entry limit");
    }
    message.entries.clear();
    message.entries.reserve(count);
    for (std::uint32_t index = 0; index < count; ++index) {
        PlaylistEntry entry;
        SP_WIRE_TRY(reader.readString(entry.materialId, kMaxMaterialIdBytes));
        SP_WIRE_TRY(reader.readString(entry.materialHash, kMaxMaterialHashBytes));
        message.entries.push_back(std::move(entry));
    }
    return {};
}

WireStatus decodePayload(PayloadReader& reader, Timecode& message)
{
    SP_WIRE_TRY(reader.readU64(message.epoch));
    SP_WIRE_TRY(reader.readU64(message.playbackId));
    SP_WIRE_TRY(reader.readU32(message.sampleSeq));
    SP_WIRE_TRY(reader.readU64(message.serverMonoUs));
    SP_WIRE_TRY(reader.readU64(message.positionUs));
    SP_WIRE_TRY(reader.readBool(message.playing));
    SP_WIRE_TRY(reader.readU64(message.nextKeyframeUs));
    SP_WIRE_TRY(reader.readU64(message.lastFramePtsUs));
    SP_WIRE_TRY(reader.readU64(message.lastFramePresentServerUs));
    SP_WIRE_TRY(reader.readU64(message.presentedFrames));
    SP_WIRE_TRY(reader.readU64(message.droppedFrames));
    return {};
}

WireStatus decodePayload(PayloadReader& reader, HostCommand& message)
{
    SP_WIRE_TRY(decodeAuth(reader, message.auth));
    SP_WIRE_TRY(reader.readU64(message.epoch));
    SP_WIRE_TRY(reader.readU64(message.playbackId));
    SP_WIRE_TRY(reader.readU64(message.operationId));
    SP_WIRE_TRY(reader.readU64(message.hostSeq));
    SP_WIRE_TRY(decodeEnum(reader, message.command));
    SP_WIRE_TRY(reader.readU64(message.value));
    return {};
}

WireStatus decodePayload(PayloadReader& reader, HostCommandResult& message)
{
    SP_WIRE_TRY(reader.readU64(message.operationId));
    SP_WIRE_TRY(reader.readU64(message.hostSeq));
    SP_WIRE_TRY(decodeEnum(reader, message.result));
    SP_WIRE_TRY(reader.readU32(message.controlRev));
    SP_WIRE_TRY(reader.readU64(message.epoch));
    SP_WIRE_TRY(reader.readU64(message.playbackId));
    SP_WIRE_TRY(reader.readU64(message.startAtServerMonoUs));
    return {};
}

WireStatus decodePayload(PayloadReader& reader, ControlEvent& message)
{
    SP_WIRE_TRY(reader.readU64(message.epoch));
    SP_WIRE_TRY(reader.readU64(message.playbackId));
    SP_WIRE_TRY(reader.readU32(message.controlRev));
    SP_WIRE_TRY(reader.readU64(message.operationId));
    SP_WIRE_TRY(reader.readU64(message.hostSeq));
    SP_WIRE_TRY(decodeEnum(reader, message.command));
    SP_WIRE_TRY(reader.readU64(message.value));
    SP_WIRE_TRY(reader.readU64(message.serverMonoUs));
    SP_WIRE_TRY(reader.readU64(message.startAtServerMonoUs));
    SP_WIRE_TRY(reader.readU64(message.commandId));
    SP_WIRE_TRY(decodeGuid(reader, message.senderGuid));
    SP_WIRE_TRY(decodeGuid(reader, message.receiverGuid));
    SP_WIRE_TRY(reader.readU64(message.sentMonoUs));
    return {};
}

WireStatus decodePayload(PayloadReader& reader, HostPlaybackSnapshot& message)
{
    SP_WIRE_TRY(decodeAuth(reader, message.auth));
    SP_WIRE_TRY(reader.readU64(message.epoch));
    SP_WIRE_TRY(reader.readU64(message.playbackId));
    SP_WIRE_TRY(reader.readU32(message.controlRev));
    SP_WIRE_TRY(reader.readBool(message.playing));
    SP_WIRE_TRY(reader.readU64(message.positionUs));
    SP_WIRE_TRY(reader.readU64(message.hostMonoUs));
    SP_WIRE_TRY(reader.readU8(message.volume));
    SP_WIRE_TRY(reader.readBool(message.muted));
    SP_WIRE_TRY(reader.readU8(message.playlistLoop));
    SP_WIRE_TRY(reader.readBool(message.autoPlay));
    SP_WIRE_TRY(reader.readU16(message.speedPermille));
    SP_WIRE_TRY(reader.readU8(message.playbackMode));
    SP_WIRE_TRY(reader.readU8(message.playbackState));
    SP_WIRE_TRY(reader.readU32(message.playlistIndex));
    SP_WIRE_TRY(reader.readU64(message.frameSeq));
    std::uint64_t lastFramePtsRaw = 0;
    SP_WIRE_TRY(reader.readU64(lastFramePtsRaw));
    message.lastFramePtsUs = static_cast<PositionUs>(lastFramePtsRaw);
    return {};
}

WireStatus decodePayload(PayloadReader& reader, PlaybackFinished& message)
{
    SP_WIRE_TRY(decodeAuth(reader, message.auth));
    SP_WIRE_TRY(reader.readU64(message.epoch));
    SP_WIRE_TRY(reader.readU64(message.playbackId));
    SP_WIRE_TRY(reader.readU32(message.controlRev));
    SP_WIRE_TRY(reader.readU64(message.finishPositionUs));
    SP_WIRE_TRY(reader.readU64(message.hostMonoUs));
    SP_WIRE_TRY(reader.readU8(message.attempt));
    SP_WIRE_TRY(reader.readU8(message.cause));
    return {};
}

WireStatus decodePayload(PayloadReader& reader, PlaybackFinishedAck& message)
{
    SP_WIRE_TRY(reader.readU64(message.roomId));
    SP_WIRE_TRY(reader.readU64(message.epoch));
    SP_WIRE_TRY(reader.readU64(message.playbackId));
    SP_WIRE_TRY(reader.readU32(message.controlRev));
    SP_WIRE_TRY(reader.readU64(message.finishPositionUs));
    SP_WIRE_TRY(reader.readU8(message.attemptEcho));
    SP_WIRE_TRY(decodeEnum(reader, message.result));
    SP_WIRE_TRY(reader.readU64(message.mirrorPositionUs));
    SP_WIRE_TRY(reader.readU64(message.serverMonoUs));
    return {};
}

WireStatus decodePayload(PayloadReader& reader, HostAck& message)
{
    SP_WIRE_TRY(decodeAuth(reader, message.auth));
    SP_WIRE_TRY(reader.readU8(message.ackFor));
    SP_WIRE_TRY(reader.readU64(message.epoch));
    SP_WIRE_TRY(reader.readU64(message.playbackId));
    SP_WIRE_TRY(reader.readU64(message.commandId));
    SP_WIRE_TRY(reader.readU64(message.hostMonoUs));
    SP_WIRE_TRY(decodeGuid(reader, message.senderGuid));
    SP_WIRE_TRY(decodeGuid(reader, message.receiverGuid));
    return {};
}

WireStatus decodePayload(PayloadReader& reader, LightingConfig& message)
{
    SP_WIRE_TRY(reader.readU64(message.epoch));
    SP_WIRE_TRY(reader.readU16(message.defaultPort));
    SP_WIRE_TRY(reader.readBool(message.allowLocalOverride));
    std::uint16_t count = 0;
    SP_WIRE_TRY(reader.readU16(count));
    if (count > kMaxLightingTargets) {
        return fail(WireError::InvalidLength, "lighting config exceeds target limit");
    }
    message.targets.clear();
    message.targets.reserve(count);
    for (std::uint16_t index = 0; index < count; ++index) {
        LightingTarget target;
        SP_WIRE_TRY(reader.readString(target.host, kMaxHostBytes));
        SP_WIRE_TRY(reader.readU16(target.port));
        message.targets.push_back(std::move(target));
    }
    return {};
}

WireStatus decodePayload(PayloadReader& reader, MaterialBegin& message)
{
    SP_WIRE_TRY(decodeAuth(reader, message.auth));
    SP_WIRE_TRY(reader.readString(message.materialId, kMaxMaterialIdBytes));
    SP_WIRE_TRY(reader.readString(message.materialHash, kMaxMaterialHashBytes));
    SP_WIRE_TRY(reader.readU64(message.sizeBytes));
    return {};
}

WireStatus decodePayload(PayloadReader& reader, MaterialChunk& message)
{
    SP_WIRE_TRY(decodeAuth(reader, message.auth));
    SP_WIRE_TRY(reader.readString(message.materialHash, kMaxMaterialHashBytes));
    SP_WIRE_TRY(reader.readU64(message.offset));
    SP_WIRE_TRY(reader.readBytes(message.data, kMaxMaterialChunkBytes));
    return {};
}

WireStatus decodePayload(PayloadReader& reader, MaterialEnd& message)
{
    SP_WIRE_TRY(decodeAuth(reader, message.auth));
    SP_WIRE_TRY(reader.readString(message.materialHash, kMaxMaterialHashBytes));
    SP_WIRE_TRY(reader.readU64(message.sizeBytes));
    return {};
}

WireStatus decodePayload(PayloadReader& reader, MaterialRequest& message)
{
    SP_WIRE_TRY(decodeAuth(reader, message.auth));
    SP_WIRE_TRY(reader.readString(message.materialHash, kMaxMaterialHashBytes));
    SP_WIRE_TRY(reader.readU64(message.offset));
    SP_WIRE_TRY(reader.readU32(message.maxBytes));
    return {};
}

WireStatus decodePayload(PayloadReader& reader, MaterialData& message)
{
    SP_WIRE_TRY(decodeAuth(reader, message.auth));
    SP_WIRE_TRY(reader.readString(message.materialHash, kMaxMaterialHashBytes));
    SP_WIRE_TRY(reader.readU64(message.offset));
    SP_WIRE_TRY(reader.readBool(message.last));
    SP_WIRE_TRY(reader.readBytes(message.data, kMaxMaterialChunkBytes));
    return {};
}

WireStatus decodePayload(PayloadReader& reader, MaterialListRequest& message)
{
    SP_WIRE_TRY(decodeAuth(reader, message.auth));
    SP_WIRE_TRY(reader.readU32(message.offset));
    return reader.readU8(message.kind);
}

WireStatus decodePayload(PayloadReader& reader, MaterialList& message)
{
    SP_WIRE_TRY(reader.readU64(message.revision));
    SP_WIRE_TRY(reader.readU32(message.offset));
    SP_WIRE_TRY(reader.readBool(message.last));
    std::uint32_t count = 0;
    SP_WIRE_TRY(reader.readU32(count));
    if (count > kMaterialListPageSize) {
        return fail(WireError::InvalidLength, "material list exceeds page limit");
    }
    message.entries.reserve(count);
    for (std::uint32_t index = 0; index < count; ++index) {
        MaterialListEntry entry;
        SP_WIRE_TRY(reader.readString(entry.materialId, kMaxMaterialIdBytes));
        SP_WIRE_TRY(reader.readString(entry.materialHash, kMaxMaterialHashBytes));
        SP_WIRE_TRY(reader.readU64(entry.sizeBytes));
        message.entries.push_back(std::move(entry));
    }
    return reader.readU8(message.kind);
}

WireStatus decodePayload(PayloadReader& reader, MaterialListChanged& message)
{
    return reader.readU64(message.revision);
}

WireStatus decodePayload(PayloadReader& reader, MaterialDelete& message)
{
    SP_WIRE_TRY(decodeAuth(reader, message.auth));
    return reader.readString(message.materialHash, kMaxMaterialHashBytes);
}

WireStatus decodePayload(PayloadReader& reader, MaterialSelect& message)
{
    SP_WIRE_TRY(decodeAuth(reader, message.auth));
    SP_WIRE_TRY(reader.readString(message.materialHash, kMaxMaterialHashBytes));
    SP_WIRE_TRY(reader.readU8(message.kind));
    // 旧客户端不带索引；缺省时保留 kInvalidPlaylistIndex，由服务端回退 hash 匹配。
    if (reader.remaining() >= sizeof(std::uint32_t)) {
        return reader.readU32(message.playlistIndex);
    }
    return {};
}

WireStatus decodePayload(PayloadReader& reader, MaterialOperationResult& message)
{
    SP_WIRE_TRY(decodeEnum(reader, message.operation));
    SP_WIRE_TRY(reader.readString(message.materialHash, kMaxMaterialHashBytes));
    SP_WIRE_TRY(reader.readBool(message.success));
    SP_WIRE_TRY(reader.readString(message.message, kMaxErrorMessageBytes));
    return {};
}

WireStatus decodePayload(PayloadReader& reader, MaterialCancel& message)
{
    SP_WIRE_TRY(decodeAuth(reader, message.auth));
    return reader.readString(message.materialHash, kMaxMaterialHashBytes);
}

WireStatus decodePayload(PayloadReader& reader, ShutdownRequest& message)
{
    return reader.readString(message.magic, 64);
}

WireStatus decodePayload(PayloadReader& reader, MaterialBatchManifest& message)
{
    std::uint32_t count = 0;
    SP_WIRE_TRY(reader.readU32(count));
    if (count > kMaterialBatchEntries) {
        return fail(WireError::InvalidLength, "material batch manifest exceeds limit");
    }
    message.entries.clear();
    message.entries.reserve(count);
    for (std::uint32_t index = 0; index < count; ++index) {
        MaterialBatchItem entry;
        SP_WIRE_TRY(reader.readString(entry.materialId, kMaxMaterialIdBytes));
        SP_WIRE_TRY(reader.readString(entry.materialHash, kMaxMaterialHashBytes));
        SP_WIRE_TRY(reader.readU64(entry.sizeBytes));
        message.entries.push_back(std::move(entry));
    }
    return {};
}

WireStatus decodePayload(PayloadReader& reader, MaterialBatchPlan& message)
{
    SP_WIRE_TRY(reader.readU32(message.total));
    std::uint32_t count = 0;
    SP_WIRE_TRY(reader.readU32(count));
    if (count > kMaterialBatchEntries) {
        return fail(WireError::InvalidLength, "material batch plan exceeds limit");
    }
    message.missingHashes.clear();
    message.missingHashes.reserve(count);
    for (std::uint32_t index = 0; index < count; ++index) {
        std::string hash;
        SP_WIRE_TRY(reader.readString(hash, kMaxMaterialHashBytes));
        message.missingHashes.push_back(std::move(hash));
    }
    return {};
}

WireStatus decodePayload(PayloadReader& reader, SetPortVolume& message)
{
    SP_WIRE_TRY(reader.readU8(message.volume));
    SP_WIRE_TRY(reader.readBool(message.muted));
    return {};
}

WireStatus decodePayload(PayloadReader& reader, PortVolumeReport& message)
{
    SP_WIRE_TRY(decodeAuth(reader, message.auth));
    SP_WIRE_TRY(reader.readU8(message.volume));
    SP_WIRE_TRY(reader.readBool(message.muted));
    return {};
}

WireStatus decodePayload(PayloadReader&, LightingResetToInitialState&)
{
    return {};
}

WireStatus decodePayload(PayloadReader& reader, LightingLibrary& message)
{
    std::uint16_t count = 0;
    SP_WIRE_TRY(reader.readU16(count));
    if (count > kMaxLightingLibraryEntries) {
        return fail(WireError::InvalidLength, "lighting library exceeds limit");
    }
    message.entries.clear();
    message.entries.reserve(count);
    for (std::uint16_t index = 0; index < count; ++index) {
        LightingLibraryEntry entry;
        SP_WIRE_TRY(reader.readString(entry.fileName, kMaxMaterialIdBytes));
        SP_WIRE_TRY(reader.readString(entry.name, kMaxMaterialIdBytes));
        SP_WIRE_TRY(reader.readString(entry.materialId, kMaxMaterialIdBytes));
        SP_WIRE_TRY(reader.readU16(entry.frameRateX100));
        std::uint16_t universeCount = 0;
        SP_WIRE_TRY(reader.readU16(universeCount));
        if (universeCount > kMaxLightingUniverses) {
            return fail(WireError::InvalidLength, "lighting universes exceed limit");
        }
        entry.universes.reserve(universeCount);
        for (std::uint16_t universe = 0; universe < universeCount; ++universe) {
            std::uint16_t value = 0;
            SP_WIRE_TRY(reader.readU16(value));
            entry.universes.push_back(value);
        }
        SP_WIRE_TRY(reader.readU64(entry.durationUs));
        std::uint64_t start = 0;
        std::uint64_t stop = 0;
        SP_WIRE_TRY(reader.readU64(start));
        SP_WIRE_TRY(reader.readU64(stop));
        entry.startPointUs = static_cast<std::int64_t>(start);
        entry.stopPointUs = static_cast<std::int64_t>(stop);
        message.entries.push_back(std::move(entry));
    }
    return {};
}

WireStatus decodePayload(PayloadReader& reader, SessionKicked& message)
{
    SP_WIRE_TRY(reader.readU8(message.reason));
    return {};
}

#undef SP_WIRE_TRY

template <typename T>
WireStatus decodeAs(const FrameHeader& header, PayloadReader& reader, Message& out)
{
    T value;
    const WireStatus decodeStatus = decodePayload(reader, value);
    if (!decodeStatus.ok()) {
        return decodeStatus;
    }
    if (header.versionMinor > kVersionMinor) {
        const WireStatus extensionStatus = reader.skipExtensions();
        if (!extensionStatus.ok()) {
            return extensionStatus;
        }
    } else if (!reader.empty()) {
        return fail(WireError::TrailingBytes, "payload has unexpected trailing bytes");
    }
    out = std::move(value);
    return {};
}

WireStatus decodePayloadByType(const FrameHeader& header, PayloadReader& reader, Message& out)
{
    switch (header.type) {
    case MessageType::JoinRequest:
        return decodeAs<JoinRequest>(header, reader, out);
    case MessageType::JoinReply:
        return decodeAs<JoinReply>(header, reader, out);
    case MessageType::ResumeRequest:
        return decodeAs<ResumeRequest>(header, reader, out);
    case MessageType::ResumeReply:
        return decodeAs<ResumeReply>(header, reader, out);
    case MessageType::LeaveRequest:
        return decodeAs<LeaveRequest>(header, reader, out);
    case MessageType::LeaveReply:
        return decodeAs<LeaveReply>(header, reader, out);
    case MessageType::Redirect:
        return decodeAs<Redirect>(header, reader, out);
    case MessageType::ErrorReply:
        return decodeAs<ErrorReply>(header, reader, out);
    case MessageType::HeartbeatQuery:
        return decodeAs<HeartbeatQuery>(header, reader, out);
    case MessageType::HeartbeatReply:
        return decodeAs<HeartbeatReply>(header, reader, out);
    case MessageType::ClockSyncRequest:
        return decodeAs<ClockSyncRequest>(header, reader, out);
    case MessageType::ClockSyncReply:
        return decodeAs<ClockSyncReply>(header, reader, out);
    case MessageType::RoomSnapshot:
        return decodeAs<RoomSnapshot>(header, reader, out);
    case MessageType::ResyncRequest:
        return decodeAs<ResyncRequest>(header, reader, out);
    case MessageType::Prepare:
        return decodeAs<Prepare>(header, reader, out);
    case MessageType::Ready:
        return decodeAs<Ready>(header, reader, out);
    case MessageType::AllReady:
        return decodeAs<AllReady>(header, reader, out);
    case MessageType::Scheduled:
        return decodeAs<Scheduled>(header, reader, out);
    case MessageType::Stopped:
        return decodeAs<Stopped>(header, reader, out);
    case MessageType::PlaylistUpdate:
        return decodeAs<PlaylistUpdate>(header, reader, out);
    case MessageType::Timecode:
        return decodeAs<Timecode>(header, reader, out);
    case MessageType::HostCommand:
        return decodeAs<HostCommand>(header, reader, out);
    case MessageType::HostCommandResult:
        return decodeAs<HostCommandResult>(header, reader, out);
    case MessageType::ControlEvent:
        return decodeAs<ControlEvent>(header, reader, out);
    case MessageType::HostPlaybackSnapshot:
        return decodeAs<HostPlaybackSnapshot>(header, reader, out);
    case MessageType::PlaybackFinished:
        return decodeAs<PlaybackFinished>(header, reader, out);
    case MessageType::PlaybackFinishedAck:
        return decodeAs<PlaybackFinishedAck>(header, reader, out);
    case MessageType::HostAck:
        return decodeAs<HostAck>(header, reader, out);
    case MessageType::LightingConfig:
        return decodeAs<LightingConfig>(header, reader, out);
    case MessageType::MaterialBegin:
        return decodeAs<MaterialBegin>(header, reader, out);
    case MessageType::MaterialChunk:
        return decodeAs<MaterialChunk>(header, reader, out);
    case MessageType::MaterialEnd:
        return decodeAs<MaterialEnd>(header, reader, out);
    case MessageType::MaterialRequest:
        return decodeAs<MaterialRequest>(header, reader, out);
    case MessageType::MaterialData:
        return decodeAs<MaterialData>(header, reader, out);
    case MessageType::MaterialListRequest:
        return decodeAs<MaterialListRequest>(header, reader, out);
    case MessageType::MaterialList:
        return decodeAs<MaterialList>(header, reader, out);
    case MessageType::MaterialListChanged:
        return decodeAs<MaterialListChanged>(header, reader, out);
    case MessageType::MaterialDelete:
        return decodeAs<MaterialDelete>(header, reader, out);
    case MessageType::MaterialSelect:
        return decodeAs<MaterialSelect>(header, reader, out);
    case MessageType::MaterialOperationResult:
        return decodeAs<MaterialOperationResult>(header, reader, out);
    case MessageType::MaterialCancel:
        return decodeAs<MaterialCancel>(header, reader, out);
    case MessageType::MaterialBatchManifest:
        return decodeAs<MaterialBatchManifest>(header, reader, out);
    case MessageType::MaterialBatchPlan:
        return decodeAs<MaterialBatchPlan>(header, reader, out);
    case MessageType::ShutdownRequest:
        return decodeAs<ShutdownRequest>(header, reader, out);
    case MessageType::SetPortVolume:
        return decodeAs<SetPortVolume>(header, reader, out);
    case MessageType::PortVolumeReport:
        return decodeAs<PortVolumeReport>(header, reader, out);
    case MessageType::LightingLibrary:
        return decodeAs<LightingLibrary>(header, reader, out);
    case MessageType::SessionKicked:
        return decodeAs<SessionKicked>(header, reader, out);
    case MessageType::LightingResetToInitialState:
        return decodeAs<LightingResetToInitialState>(header, reader, out);
    }
    return fail(WireError::UnknownMessageType, "unsupported message type");
}

} // namespace

bool isKnownMessageType(std::uint16_t raw) noexcept
{
    switch (static_cast<MessageType>(raw)) {
    case MessageType::JoinRequest:
    case MessageType::JoinReply:
    case MessageType::ResumeRequest:
    case MessageType::ResumeReply:
    case MessageType::LeaveRequest:
    case MessageType::LeaveReply:
    case MessageType::Redirect:
    case MessageType::ErrorReply:
    case MessageType::HeartbeatQuery:
    case MessageType::HeartbeatReply:
    case MessageType::ClockSyncRequest:
    case MessageType::ClockSyncReply:
    case MessageType::RoomSnapshot:
    case MessageType::ResyncRequest:
    case MessageType::Prepare:
    case MessageType::PlaylistUpdate:
    case MessageType::Ready:
    case MessageType::AllReady:
    case MessageType::Scheduled:
    case MessageType::Stopped:
    case MessageType::Timecode:
    case MessageType::HostCommand:
    case MessageType::HostCommandResult:
    case MessageType::ControlEvent:
    case MessageType::HostPlaybackSnapshot:
    case MessageType::LightingConfig:
    case MessageType::MaterialBegin:
    case MessageType::MaterialChunk:
    case MessageType::MaterialEnd:
    case MessageType::MaterialRequest:
    case MessageType::MaterialData:
    case MessageType::MaterialListRequest:
    case MessageType::MaterialList:
    case MessageType::MaterialListChanged:
    case MessageType::MaterialDelete:
    case MessageType::MaterialSelect:
    case MessageType::MaterialOperationResult:
    case MessageType::MaterialCancel:
    case MessageType::MaterialBatchManifest:
    case MessageType::MaterialBatchPlan:
    case MessageType::ShutdownRequest:
    case MessageType::SetPortVolume:
    case MessageType::PortVolumeReport:
    case MessageType::LightingLibrary:
    case MessageType::SessionKicked:
    case MessageType::LightingResetToInitialState:
    case MessageType::PlaybackFinished:
    case MessageType::PlaybackFinishedAck:
    case MessageType::HostAck:
        return true;
    }
    return false;
}

void PayloadWriter::writeU8(std::uint8_t value)
{
    data_.push_back(value);
}

void PayloadWriter::writeU16(std::uint16_t value)
{
    appendLe16(data_, value);
}

void PayloadWriter::writeU32(std::uint32_t value)
{
    appendLe32(data_, value);
}

void PayloadWriter::writeU64(std::uint64_t value)
{
    appendLe64(data_, value);
}

void PayloadWriter::writeBool(bool value)
{
    data_.push_back(value ? 1u : 0u);
}

void PayloadWriter::writeString(std::string_view value)
{
    if (!status_.ok()) {
        return;
    }
    if (value.size() > 0xFFFFu) {
        fail(WireError::InvalidLength, "string exceeds 65535 bytes");
        return;
    }
    appendLe16(data_, static_cast<std::uint16_t>(value.size()));
    const auto* bytes = reinterpret_cast<const std::uint8_t*>(value.data());
    data_.insert(data_.end(), bytes, bytes + value.size());
}

void PayloadWriter::writeBytes(const std::vector<std::uint8_t>& value)
{
    if (!status_.ok()) {
        return;
    }
    if (value.size() > 0xFFFFFFFFu) {
        fail(WireError::InvalidLength, "byte block exceeds 32-bit length");
        return;
    }
    appendLe32(data_, static_cast<std::uint32_t>(value.size()));
    data_.insert(data_.end(), value.begin(), value.end());
}

std::vector<std::uint8_t> PayloadWriter::take()
{
    return std::move(data_);
}

void PayloadWriter::fail(WireError code, std::string detail)
{
    if (status_.ok()) {
        status_ = WireStatus{code, std::move(detail)};
    }
}

PayloadReader::PayloadReader(ByteView payload)
    : data_(payload.data)
    , size_(payload.size)
{
}

WireStatus PayloadReader::ensure(std::size_t bytes) const
{
    if (bytes > size_ - offset_) {
        return fail(WireError::Truncated, "payload is truncated");
    }
    return {};
}

WireStatus PayloadReader::readU8(std::uint8_t& out)
{
    const WireStatus status = ensure(1);
    if (!status.ok()) {
        return status;
    }
    out = data_[offset_];
    ++offset_;
    return {};
}

WireStatus PayloadReader::readU16(std::uint16_t& out)
{
    const WireStatus status = ensure(2);
    if (!status.ok()) {
        return status;
    }
    out = readLe16(data_ + offset_);
    offset_ += 2;
    return {};
}

WireStatus PayloadReader::readU32(std::uint32_t& out)
{
    const WireStatus status = ensure(4);
    if (!status.ok()) {
        return status;
    }
    out = readLe32(data_ + offset_);
    offset_ += 4;
    return {};
}

WireStatus PayloadReader::readU64(std::uint64_t& out)
{
    const WireStatus status = ensure(8);
    if (!status.ok()) {
        return status;
    }
    out = readLe64(data_ + offset_);
    offset_ += 8;
    return {};
}

WireStatus PayloadReader::readBool(bool& out)
{
    std::uint8_t raw = 0;
    const WireStatus status = readU8(raw);
    if (!status.ok()) {
        return status;
    }
    if (raw > 1u) {
        return fail(WireError::InvalidField, "boolean field must be 0 or 1");
    }
    out = raw != 0;
    return {};
}

WireStatus PayloadReader::readString(std::string& out, std::size_t maxBytes)
{
    std::uint16_t length = 0;
    WireStatus status = readU16(length);
    if (!status.ok()) {
        return status;
    }
    status = ensure(length);
    if (!status.ok()) {
        return status;
    }
    if (static_cast<std::size_t>(length) > maxBytes) {
        return fail(WireError::InvalidLength, "string exceeds field limit");
    }
    if (!isValidUtf8(data_ + offset_, length)) {
        return fail(WireError::InvalidUtf8, "string is not valid UTF-8");
    }
    out.assign(reinterpret_cast<const char*>(data_ + offset_), length);
    offset_ += length;
    return {};
}

WireStatus PayloadReader::readBytes(std::vector<std::uint8_t>& out, std::size_t maxBytes)
{
    std::uint32_t length = 0;
    WireStatus status = readU32(length);
    if (!status.ok()) {
        return status;
    }
    status = ensure(length);
    if (!status.ok()) {
        return status;
    }
    if (static_cast<std::size_t>(length) > maxBytes) {
        return fail(WireError::InvalidLength, "byte block exceeds field limit");
    }
    out.assign(data_ + offset_, data_ + offset_ + length);
    offset_ += length;
    return {};
}

WireStatus PayloadReader::skipExtensions()
{
    bool hasPrevious = false;
    std::uint16_t previousTag = 0;
    while (!empty()) {
        std::uint16_t tag = 0;
        std::uint16_t length = 0;
        WireStatus status = readU16(tag);
        if (!status.ok()) {
            return status;
        }
        status = readU16(length);
        if (!status.ok()) {
            return status;
        }
        if (tag == 0) {
            return fail(WireError::InvalidExtension, "extension tag 0 is reserved");
        }
        if (hasPrevious && tag <= previousTag) {
            return fail(WireError::InvalidExtension, "extension tags must be strictly increasing");
        }
        status = ensure(length);
        if (!status.ok()) {
            return status;
        }
        offset_ += length;
        previousTag = tag;
        hasPrevious = true;
    }
    return {};
}

WireStatus encodeFrame(MessageType type,
                       ByteView payload,
                       std::uint16_t flags,
                       std::uint8_t minor,
                       std::vector<std::uint8_t>& out)
{
    if (!isKnownMessageType(static_cast<std::uint16_t>(type))) {
        return fail(WireError::UnknownMessageType, "cannot encode unknown message type");
    }
    if (payload.size > kMaxPayloadBytes) {
        return fail(WireError::FrameTooLarge, "payload exceeds protocol maximum");
    }
    out.clear();
    out.reserve(kFrameHeaderBytes + payload.size);
    appendLe16(out, kMagic);
    out.push_back(kVersionMajor);
    out.push_back(minor);
    appendLe16(out, static_cast<std::uint16_t>(type));
    appendLe16(out, flags);
    appendLe32(out, static_cast<std::uint32_t>(payload.size));
    if (payload.size != 0) {
        out.insert(out.end(), payload.data, payload.data + payload.size);
    }
    return {};
}

WireStatus encodeMessage(const Message& message, std::vector<std::uint8_t>& out)
{
    return std::visit(
        [&out](const auto& value) -> WireStatus {
            using Value = std::decay_t<decltype(value)>;
            PayloadWriter writer;
            encodePayload(writer, value);
            if (!writer.status().ok()) {
                return writer.status();
            }
            const std::vector<std::uint8_t> payload = writer.take();
            if (payload.size() > kMaxPayloadBytes) {
                return fail(WireError::PayloadTooLarge, "encoded payload exceeds protocol maximum");
            }
            return encodeFrame(Value::kWireType, ByteView(payload), 0, kVersionMinor, out);
        },
        message);
}

FrameDecodeResult decodeFrame(ByteView frame)
{
    FrameDecodeResult result;
    if (frame.size < kFrameHeaderBytes) {
        result.status = fail(WireError::Truncated, "frame is shorter than header");
        return result;
    }
    FrameHeader header;
    std::size_t totalBytes = 0;
    result.status = parseHeader(frame.data, frame.size, kMaxPayloadBytes, header, totalBytes);
    if (result.status.needMoreData()) {
        result.status = fail(WireError::Truncated, "frame header is incomplete");
        return result;
    }
    if (!result.status.ok()) {
        return result;
    }
    if (frame.size < totalBytes) {
        result.status = fail(WireError::Truncated, "frame payload is incomplete");
        return result;
    }
    if (frame.size > totalBytes) {
        result.status = fail(WireError::TrailingBytes, "bytes after frame payload");
        return result;
    }
    result.frame.header = header;
    result.frame.payload.assign(frame.data + kFrameHeaderBytes, frame.data + totalBytes);
    return result;
}

MessageDecodeResult decodeFramePayload(const FrameHeader& header, ByteView payload)
{
    MessageDecodeResult result;
    PayloadReader reader(payload);
    Message message;
    result.status = decodePayloadByType(header, reader, message);
    if (!result.status.ok()) {
        return result;
    }
    result.message = std::move(message);
    return result;
}

MessageDecodeResult decodeMessage(ByteView frame)
{
    FrameDecodeResult decoded = decodeFrame(frame);
    if (!decoded.status.ok()) {
        MessageDecodeResult result;
        result.status = decoded.status;
        return result;
    }
    return decodeFramePayload(decoded.frame.header, ByteView(decoded.frame.payload));
}

FrameDecoder::FrameDecoder(std::uint32_t maxPayloadBytes)
    : maxPayloadBytes_(maxPayloadBytes)
{
}

void FrameDecoder::append(ByteView data)
{
    append(data.data, data.size);
}

void FrameDecoder::append(const std::uint8_t* data, std::size_t size)
{
    if (data == nullptr || size == 0) {
        return;
    }
    buffer_.insert(buffer_.end(), data, data + size);
}

FrameDecodeResult FrameDecoder::nextFrame()
{
    FrameDecodeResult result;
    if (bufferedBytes() < kFrameHeaderBytes) {
        result.status = fail(WireError::NeedMoreData, "need complete frame header");
        return result;
    }
    const std::uint8_t* base = buffer_.data() + offset_;
    const std::size_t available = bufferedBytes();
    FrameHeader header;
    std::size_t totalBytes = 0;
    result.status = parseHeader(base, available, maxPayloadBytes_, header, totalBytes);
    if (result.status.needMoreData()) {
        return result;
    }
    if (!result.status.ok()) {
        reset();
        return result;
    }
    if (available < totalBytes) {
        result.status = fail(WireError::NeedMoreData, "need complete frame payload");
        return result;
    }
    result.frame.header = header;
    result.frame.payload.assign(base + kFrameHeaderBytes, base + totalBytes);
    offset_ += totalBytes;
    compact();
    return result;
}

void FrameDecoder::reset()
{
    buffer_.clear();
    offset_ = 0;
}

void FrameDecoder::compact()
{
    if (offset_ == 0) {
        return;
    }
    if (offset_ == buffer_.size()) {
        buffer_.clear();
        offset_ = 0;
        return;
    }
    if (offset_ >= 4096) {
        buffer_.erase(buffer_.begin(), buffer_.begin() + static_cast<std::ptrdiff_t>(offset_));
        offset_ = 0;
    }
}

} // namespace syncplayer::protocol
