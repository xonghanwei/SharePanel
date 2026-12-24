#include "syncplayer/storage/StateCodec.h"

#include "syncplayer/protocol/WireCodec.h"

namespace syncplayer::storage {
namespace {

bool readOk(const protocol::WireStatus& status, std::string& detail)
{
    if (status.ok()) {
        return true;
    }
    detail = status.detail.empty() ? "状态快照字段越界" : status.detail;
    return false;
}

bool validPhase(std::uint8_t value)
{
    return value <= static_cast<std::uint8_t>(protocol::Phase::Stopping);
}

bool validCommand(std::uint8_t value)
{
    return value >= static_cast<std::uint8_t>(protocol::CommandType::Previous) &&
           value <= static_cast<std::uint8_t>(protocol::CommandType::Volume);
}

bool validCommitResult(std::uint8_t value)
{
    return value <= static_cast<std::uint8_t>(protocol::CommitResult::Aborted);
}

} // namespace

bool encodeRoomState(const room::RoomState& state,
                     const std::deque<room::DedupEntry>& dedup,
                     std::vector<std::uint8_t>& out)
{
    if (state.materialId.size() > protocol::kMaxMaterialIdBytes ||
        state.materialHash.size() > protocol::kMaxMaterialHashBytes ||
        state.lightingHash.size() > protocol::kMaxLightingHashBytes ||
        state.lightingId.size() > protocol::kMaxLightingIdBytes) {
        return false;
    }
    if (dedup.size() > kMaxDedupEntries) {
        return false;
    }

    protocol::PayloadWriter writer;
    writer.writeU32(kStateCodecMagic);
    writer.writeU16(kStateCodecVersion);

    writer.writeU64(state.roomId);
    writer.writeU64(state.epoch);
    writer.writeU32(state.controlRev);
    writer.writeU64(state.playbackId);
    writer.writeU8(static_cast<std::uint8_t>(state.phase));

    writer.writeString(state.materialId);
    writer.writeString(state.materialHash);
    writer.writeString(state.lightingHash);
    writer.writeString(state.lightingId);
    writer.writeU64(state.lightingSizeBytes);
    writer.writeU32(state.playlistRevision);

    writer.writeU64(state.startPositionUs);
    writer.writeU64(state.startAtHostMonoUs);
    writer.writeU64(state.positionUs);

    writer.writeBool(state.playing);
    writer.writeBool(state.muted);
    writer.writeU8(state.volume);
    writer.writeU8(state.expectedMask);
    writer.writeU8(state.readyMask);
    writer.writeU8(state.stoppedMask);
    writer.writeU8(state.syncStrictness);
    writer.writeU8(state.hostDisconnectAction);

    writer.writeU64(state.maxHostSeq);
    writer.writeU16(static_cast<std::uint16_t>(dedup.size()));

    for (const room::DedupEntry& entry : dedup) {
        writer.writeU64(entry.operationId);
        writer.writeU64(entry.hostSeq);
        writer.writeU64(entry.epoch);
        writer.writeU64(entry.playbackId);
        writer.writeU8(static_cast<std::uint8_t>(entry.command));
        writer.writeU64(entry.value);
        writer.writeU8(static_cast<std::uint8_t>(entry.result));
        writer.writeU32(entry.controlRev);
    }

    if (!writer.status().ok()) {
        return false;
    }
    out = writer.take();
    return true;
}

bool decodeRoomState(const std::vector<std::uint8_t>& payload,
                     room::RoomState& state,
                     std::deque<room::DedupEntry>& dedup,
                     std::string& detail)
{
    if (payload.size() > kMaxStatePayloadBytes) {
        detail = "状态快照超过大小上限";
        return false;
    }

    protocol::PayloadReader reader{protocol::ByteView(payload)};

    std::uint32_t magic = 0;
    std::uint16_t version = 0;
    if (!readOk(reader.readU32(magic), detail) || magic != kStateCodecMagic) {
        detail = "状态快照 magic 非法";
        return false;
    }
    if (!readOk(reader.readU16(version), detail) ||
        version < 2 || version > kStateCodecVersion) {
        detail = "状态快照版本不支持";
        return false;
    }

    room::RoomState decoded;
    if (!readOk(reader.readU64(decoded.roomId), detail) ||
        !readOk(reader.readU64(decoded.epoch), detail) ||
        !readOk(reader.readU32(decoded.controlRev), detail) ||
        !readOk(reader.readU64(decoded.playbackId), detail)) {
        return false;
    }

    std::uint8_t phase = 0;
    if (!readOk(reader.readU8(phase), detail) || !validPhase(phase)) {
        detail = "状态快照 phase 非法";
        return false;
    }
    decoded.phase = static_cast<protocol::Phase>(phase);

    if (!readOk(reader.readString(decoded.materialId, protocol::kMaxMaterialIdBytes), detail) ||
        !readOk(reader.readString(decoded.materialHash, protocol::kMaxMaterialHashBytes),
                detail) ||
        (version >= 4 &&
         !readOk(reader.readString(decoded.lightingHash, protocol::kMaxLightingHashBytes),
                 detail)) ||
        (version >= 5 &&
         !readOk(reader.readString(decoded.lightingId, protocol::kMaxLightingIdBytes),
                 detail)) ||
        (version >= 6 && !readOk(reader.readU64(decoded.lightingSizeBytes), detail)) ||
        !readOk(reader.readU32(decoded.playlistRevision), detail) ||
        !readOk(reader.readU64(decoded.startPositionUs), detail) ||
        !readOk(reader.readU64(decoded.startAtHostMonoUs), detail) ||
        !readOk(reader.readU64(decoded.positionUs), detail) ||
        !readOk(reader.readBool(decoded.playing), detail) ||
        !readOk(reader.readBool(decoded.muted), detail) ||
        !readOk(reader.readU8(decoded.volume), detail) ||
        !readOk(reader.readU8(decoded.expectedMask), detail) ||
        !readOk(reader.readU8(decoded.readyMask), detail) ||
        !readOk(reader.readU8(decoded.stoppedMask), detail) ||
        !readOk(reader.readU8(decoded.syncStrictness), detail) ||
        (version >= 3 && !readOk(reader.readU8(decoded.hostDisconnectAction), detail)) ||
        !readOk(reader.readU64(decoded.maxHostSeq), detail)) {
        return false;
    }
    if (decoded.volume > protocol::kMaxVolume) {
        detail = "状态快照 volume 超过 100";
        return false;
    }

    std::uint16_t count = 0;
    if (!readOk(reader.readU16(count), detail)) {
        return false;
    }
    if (count > kMaxDedupEntries) {
        detail = "状态快照去重记录超限";
        return false;
    }

    std::deque<room::DedupEntry> entries;
    for (std::uint16_t index = 0; index < count; ++index) {
        room::DedupEntry entry;
        std::uint8_t command = 0;
        std::uint8_t result = 0;
        if (!readOk(reader.readU64(entry.operationId), detail) ||
            !readOk(reader.readU64(entry.hostSeq), detail) ||
            !readOk(reader.readU64(entry.epoch), detail) ||
            !readOk(reader.readU64(entry.playbackId), detail) ||
            !readOk(reader.readU8(command), detail) ||
            !readOk(reader.readU64(entry.value), detail) ||
            !readOk(reader.readU8(result), detail) ||
            !readOk(reader.readU32(entry.controlRev), detail)) {
            return false;
        }
        if (!validCommand(command) || !validCommitResult(result)) {
            detail = "状态快照去重记录枚举非法";
            return false;
        }
        entry.command = static_cast<protocol::CommandType>(command);
        entry.result = static_cast<protocol::CommitResult>(result);
        entries.push_back(entry);
    }

    if (!reader.empty()) {
        detail = "状态快照存在尾随字节";
        return false;
    }

    state = decoded;
    dedup = std::move(entries);
    detail.clear();
    return true;
}

} // namespace syncplayer::storage
