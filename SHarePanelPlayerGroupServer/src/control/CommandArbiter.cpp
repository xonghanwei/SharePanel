#include "control/CommandArbiter.h"

#include <QJsonObject>

#include <utility>

#include "syncplayer/transport/MonoClock.h"

namespace spgs::control {

using namespace syncplayer;

CommandArbiter::CommandArbiter(room::RoomPlaybackService& rooms,
                               std::uint32_t groupId,
                               std::uint32_t roomId,
                               DeviceAddressResolver addressResolver)
    : rooms_(rooms)
    , groupId_(groupId)
    , roomId_(roomId)
    , addressResolver_(std::move(addressResolver))
{
}

ArbitrationResult CommandArbiter::arbitrate(const PlayerCommand& command)
{
    ArbitrationResult result;
    DeviceAddress address;
    if (command.deviceAddress.empty()) {
        result.error = "deviceAddress is required";
        return result;
    }
    if (!addressResolver_ || !addressResolver_(command.deviceAddress, &address) ||
        address.groupId != groupId_ || address.primaryGuid.empty()) {
        result.error = "device address does not resolve to a primary player in this group";
        return result;
    }
    if (command.groupId != 0 && command.groupId != address.groupId) {
        result.error = "command groupId does not match the device address";
        return result;
    }
    if (command.scope != "all") {
        result.error = "only scope=all is supported";
        return result;
    }

    CardActionSpec spec;
    if (!findCardAction(command.cardId, &spec)) {
        result.error = "unknown AV cardId";
        return result;
    }
    if (command.action != spec.action) {
        result.error = "action does not match the AV card";
        return result;
    }
    if (!validateParams(command.action, command.params, &result.error)) {
        return result;
    }

    const protocol::Epoch epoch = rooms_.epoch(roomId_);
    ++controlRev_;
    ++hostSeq_;

    if (spec.syncMode == SyncMode::Prepare || spec.syncMode == SyncMode::LoadOnly) {
        protocol::Prepare prepare;
        prepare.epoch = epoch;
        prepare.playbackId = playbackId_;
        prepare.materialId =
            command.params.value(QStringLiteral("materialId")).toString().toStdString();
        prepare.materialHash =
            command.params.value(QStringLiteral("materialHash")).toString().toStdString();
        prepare.playlistRevision = static_cast<std::uint32_t>(
            command.params.value(QStringLiteral("playlistRevision")).toVariant().toUInt());
        prepare.startPositionUs = static_cast<protocol::PositionUs>(
            command.params.value(QStringLiteral("startPositionUs")).toVariant().toULongLong());
        prepare.expectedMask = 0;
        prepare.syncStrictness = 0; // Follow: 一主播 + N 分播，Ready 收齐后统一起播

        const room::RoomStatus status =
            spec.syncMode == SyncMode::Prepare
                ? rooms_.prepare(roomId_, prepare)
                : rooms_.prepareLoadOnly(roomId_, prepare);
        if (!status.ok()) {
            ++playbackId_;
            result.error = status.detail;
            return result;
        }
        if (spec.syncMode == SyncMode::Prepare) {
            ++playbackId_;
        }
    } else if (command.action == "play") {
        // Follow 只加载模式下 Ready 收齐后可显式起播；否则由房间状态机自行推进。
        (void)rooms_.startLoaded(roomId_);
    }

    PlayerCommandEvent event;
    event.seq = command.seq;
    event.groupId = groupId_;
    event.roomId = roomId_;
    event.primaryGuid = address.primaryGuid;
    event.epoch = epoch;
    event.playbackId = playbackId_;
    event.controlRev = controlRev_;
    event.hostSeq = hostSeq_;
    event.cardId = command.cardId;
    event.action = command.action;
    event.params = command.params;
    if (spec.syncMode == SyncMode::Prepare || command.action == "play" ||
        command.action == "seek") {
        event.startAtHostMonoUs =
            static_cast<std::int64_t>(transport::steadyNowMonoUs()) + 100'000;
    }

    result.event = event;
    result.eventWire = PlayerCommandCodec::wrapJson(PlayerCommandCodec::encodeEvent(event));
    result.ok = !result.eventWire.empty();
    if (!result.ok) {
        result.error = "failed to encode synchronized player command payload";
    }
    return result;
}

GroupCommandAck CommandArbiter::aggregateAcks(
    std::uint64_t seq,
    std::uint32_t groupId,
    const std::string& cardId,
    const std::vector<PlayerCommandAck>& replies,
    std::size_t expectedPlayers)
{
    GroupCommandAck out;
    out.seq = seq;
    out.groupId = groupId;
    out.cardId = cardId;
    out.replies = replies;
    out.ok = replies.size() >= expectedPlayers;
    for (const auto& reply : replies) {
        if (!reply.ok) {
            out.ok = false;
            if (out.error.empty()) {
                out.error = reply.playerGuid + ": " + reply.error;
            }
        }
    }
    if (!out.ok && out.error.empty()) {
        out.error = "waiting for player acknowledgements";
    }
    return out;
}

CommandAckCollector::Outcome CommandAckCollector::record(
    const PlayerCommandAck& ack,
    std::size_t expectedPlayers,
    std::uint32_t groupId)
{
    Outcome outcome;
    if (expectedPlayers == 0) {
        expectedPlayers = 1;
    }
    Pending& pending = pending_[ack.seq];
    if (pending.cardId.empty()) {
        pending.cardId = ack.cardId;
    }
    if (!pending.seenGuids.insert(ack.playerGuid).second) {
        return outcome;
    }
    pending.replies.push_back(ack);
    if (pending.replies.size() < expectedPlayers && ack.ok) {
        return outcome;
    }
    outcome.complete = true;
    outcome.ack = CommandArbiter::aggregateAcks(
        ack.seq, groupId, pending.cardId, pending.replies, expectedPlayers);
    pending_.erase(ack.seq);
    return outcome;
}

void CommandAckCollector::remove(std::uint64_t seq)
{
    pending_.erase(seq);
}

} // namespace spgs::control
