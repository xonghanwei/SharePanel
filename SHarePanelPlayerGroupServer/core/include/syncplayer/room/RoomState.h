#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <tuple>

#include "syncplayer/protocol/WireTypes.h"

namespace syncplayer::room {

using protocol::CommandType;
using protocol::CommitResult;
using protocol::ControlRev;
using protocol::Epoch;
using protocol::HostSeq;
using protocol::MonoUs;
using protocol::OperationId;
using protocol::Phase;
using protocol::PlaybackId;
using protocol::PositionUs;
using protocol::RoomId;
using protocol::SessionId;
using protocol::StopReason;

inline constexpr std::uint8_t kAllReplicaMask = 0xFF;
inline constexpr std::size_t kDefaultDedupCapacity = 64;
inline constexpr MonoUs kDefaultStopBarrierTimeoutUs = 5'000'000;

enum class RoomError {
    Ok,
    NotLeader,
    StaleEpoch,
    EpochMismatch,
    StalePlayback,
    StaleControlRev,
    StaleHostSeq,
    InvalidPhase,
    BarrierIncomplete,
    SessionInvalid,
    SessionNotExpected,
    MaterialMismatch,
    LightingMismatch,
    LightingNotFound,
    DuplicatePayloadConflict,
    InvalidCommand,
    StopAborted,
    StorageConflict,
    StorageTimeout,
    StorageUnavailable,
    StorageCorrupt,
};

struct RoomStatus {
    RoomError code = RoomError::Ok;
    std::string detail;

    bool ok() const noexcept { return code == RoomError::Ok; }
};

// 持久化的房间快照。瞬时在线状态、socket、generation、时间码不在其中。
struct RoomState {
    RoomId roomId = 0;
    Epoch epoch = 0;
    ControlRev controlRev = 0;
    PlaybackId playbackId = 0;
    Phase phase = Phase::Idle;
    std::string materialId;
    std::string materialHash;
    std::string lightingHash;
    std::string lightingId;
    std::uint64_t lightingSizeBytes = 0;
    std::uint32_t playlistRevision = 0;
    PositionUs startPositionUs = 0;
    MonoUs startAtHostMonoUs = 0;
    PositionUs positionUs = 0;
    bool playing = false;
    bool muted = false;
    std::uint8_t volume = 0;
    std::uint8_t expectedMask = 0;
    std::uint8_t readyMask = 0;
    std::uint8_t stoppedMask = 0;
    std::uint8_t syncStrictness = 1;  // 0=Follow, 1=Sync-Lock 默认
    std::uint8_t hostDisconnectAction = 0;  // 0=StopAll (Follow 默认), 1=KeepPlaying
    HostSeq maxHostSeq = 0;

    auto tie() const
    {
        return std::tie(roomId, epoch, controlRev, playbackId, phase, materialId, materialHash,
                        lightingHash, lightingId, lightingSizeBytes, playlistRevision,
                        startPositionUs, startAtHostMonoUs, positionUs, playing, muted,
                        volume, expectedMask, readyMask, stoppedMask, syncStrictness,
                        hostDisconnectAction, maxHostSeq);
    }
    friend bool operator==(const RoomState& lhs, const RoomState& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

// 有界去重记录，用于同 operationId 重试返回原结果。
struct DedupEntry {
    OperationId operationId = 0;
    HostSeq hostSeq = 0;
    Epoch epoch = 0;
    PlaybackId playbackId = 0;
    CommandType command = CommandType::Play;
    std::uint64_t value = 0;
    CommitResult result = CommitResult::Committed;
    ControlRev controlRev = 0;

    auto tie() const
    {
        return std::tie(operationId, hostSeq, epoch, playbackId, command, value, result,
                        controlRev);
    }
    friend bool operator==(const DedupEntry& lhs, const DedupEntry& rhs)
    {
        return lhs.tie() == rhs.tie();
    }
};

enum class RoomEventType {
    AllReady,
    StopCompleted,
    StopAborted,
};

struct RoomEvent {
    RoomEventType type = RoomEventType::AllReady;
    Epoch epoch = 0;
    PlaybackId playbackId = 0;
    std::uint8_t mask = 0;
    StopReason reason = StopReason::Normal;
};

struct HostCommandOutcome {
    CommitResult result = CommitResult::Rejected;
    ControlRev controlRev = 0;
    Epoch epoch = 0;
    PlaybackId playbackId = 0;
    RoomError error = RoomError::Ok;
};

} // namespace syncplayer::room
