#include "syncplayer/servercatalog/ServerStateCodec.h"

#include "syncplayer/protocol/WireCodec.h"

namespace syncplayer::servercatalog {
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
           value <= static_cast<std::uint8_t>(protocol::CommandType::PlaylistLoop);
}

bool validCommitResult(std::uint8_t value)
{
    return value <= static_cast<std::uint8_t>(protocol::CommitResult::Aborted);
}

} // namespace

bool encodeRoomState(const RoomState& state,
                     const std::deque<DedupEntry>& dedup,
                     std::vector<std::uint8_t>& out)
{
    if (state.materialId.size() > protocol::kMaxMaterialIdBytes ||
        state.materialHash.size() > protocol::kMaxMaterialHashBytes) {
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
    writer.writeU32(state.playlistRevision);
    writer.writeU32(state.playlistIndex);
    writer.writeU8(state.loopMode);

    writer.writeU64(state.startPositionUs);
    writer.writeU64(state.positionUs);

    writer.writeBool(state.playing);
    writer.writeBool(state.muted);
    writer.writeU8(state.volume);
    // v5.6：就绪/期望/停止改为显式会话 id 列表，无位掩码。
    auto writeSessions = [&writer](const std::vector<protocol::Guid>& sessions) {
        writer.writeU16(static_cast<std::uint16_t>(sessions.size()));
        for (const protocol::Guid& sessionId : sessions) {
            for (const std::uint8_t byte : sessionId) {
                writer.writeU8(byte);
            }
        }
    };
    writeSessions(state.expectedSessions);
    writeSessions(state.readySessions);

    // v3：Follow 字段。
    writer.writeU64(state.startAtHostMonoUs);
    writeSessions(state.stoppedSessions);
    writer.writeU8(state.syncStrictness);
    writer.writeU8(state.hostDisconnectAction);
    writer.writeBool(state.hostReady);

    writer.writeU64(state.maxHostSeq);
    writer.writeU16(static_cast<std::uint16_t>(dedup.size()));

    for (const DedupEntry& entry : dedup) {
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
                     RoomState& state,
                     std::deque<DedupEntry>& dedup,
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
        version < kStateCodecVersionMin || version > kStateCodecVersion) {
        detail = "状态快照版本不支持";
        return false;
    }

    RoomState decoded;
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
        !readOk(reader.readU32(decoded.playlistRevision), detail) ||
        !readOk(reader.readU32(decoded.playlistIndex), detail) ||
        !readOk(reader.readU8(decoded.loopMode), detail) ||
        !readOk(reader.readU64(decoded.startPositionUs), detail) ||
        !readOk(reader.readU64(decoded.positionUs), detail) ||
        !readOk(reader.readBool(decoded.playing), detail) ||
        !readOk(reader.readBool(decoded.muted), detail) ||
        !readOk(reader.readU8(decoded.volume), detail)) {
        return false;
    }
    // v5.6：成员/就绪/停止均为显式 id 列表。
    auto readSessions = [&reader, &detail](std::vector<protocol::Guid>& sessions) {
        std::uint16_t listCount = 0;
        if (!readOk(reader.readU16(listCount), detail)) {
            return false;
        }
        if (listCount > protocol::kMaxRoomMembers) {
            detail = "状态快照成员列表超限";
            return false;
        }
        sessions.clear();
        sessions.reserve(listCount);
        for (std::uint16_t index = 0; index < listCount; ++index) {
            protocol::Guid sessionId{};
            for (std::uint8_t& byte : sessionId) {
                if (!readOk(reader.readU8(byte), detail)) {
                    return false;
                }
            }
            if (protocol::isNullGuid(sessionId)) {
                detail = "状态快照成员 sessionId 非法";
                return false;
            }
            sessions.push_back(sessionId);
        }
        return true;
    };
    if (!readSessions(decoded.expectedSessions) || !readSessions(decoded.readySessions)) {
        return false;
    }
    if (version >= 3) {
        if (!readOk(reader.readU64(decoded.startAtHostMonoUs), detail) ||
            !readSessions(decoded.stoppedSessions) ||
            !readOk(reader.readU8(decoded.syncStrictness), detail) ||
            !readOk(reader.readU8(decoded.hostDisconnectAction), detail) ||
            !readOk(reader.readBool(decoded.hostReady), detail)) {
            return false;
        }
    }
    if (!readOk(reader.readU64(decoded.maxHostSeq), detail)) {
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

    std::deque<DedupEntry> entries;
    for (std::uint16_t index = 0; index < count; ++index) {
        DedupEntry entry;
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

} // namespace syncplayer::servercatalog
