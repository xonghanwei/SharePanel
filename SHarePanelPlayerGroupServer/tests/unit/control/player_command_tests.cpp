// 步骤 5 单元测试：统一 PlayerCommand 模型、JSON 数据负荷编解码与房间仲裁。
#include <QCoreApplication>
#include <QJsonObject>
#include <QSet>
#include <QString>

#include <cstdio>
#include <set>
#include <string>
#include <vector>

#include "SharePanel/Core/BusinessPayload.h"
#include "control/CommandArbiter.h"
#include "syncplayer/storage/MemoryRoomStateStore.h"

using namespace spgs::control;
using namespace syncplayer;

namespace {

int g_failures = 0;

void expect(bool condition, const char* expression, int line)
{
    if (condition) {
        return;
    }
    std::printf("  FAIL line %d: %s\n", line, expression);
    ++g_failures;
}

#define EXPECT(expr) expect((expr), #expr, __LINE__)

PlayerCommand makeCommand(const std::string& cardId,
                          const std::string& action,
                          const QJsonObject& params = {})
{
    PlayerCommand command;
    command.seq = 7;
    command.deviceAddress = "1002/guid-primary-player";
    command.groupId = 1002;
    command.primaryGuid = "guid-primary-player";
    command.cardId = cardId;
    command.action = action;
    command.params = params;
    return command;
}

} // namespace

int main(int argc, char** argv)
{
    QCoreApplication app(argc, argv);

    // 16 张 AV 卡片与动作一一对应，无重复。
    const auto specs = cardActionSpecs();
    EXPECT(specs.size() == 16);
    std::set<std::string> cardIds;
    std::set<std::string> actions;
    for (const auto& spec : specs) {
        EXPECT(cardIds.insert(spec.cardId).second);
        EXPECT(actions.insert(spec.action).second);
        CardActionSpec found;
        EXPECT(findCardAction(spec.cardId, &found));
        EXPECT(std::string(found.action) == spec.action);
    }

    // 请求模型 → JSON → BusinessPayload(Json) → 解码还原。
    QJsonObject volumeParams;
    volumeParams.insert(QStringLiteral("value"), 66);
    const PlayerCommand request = makeCommand(kCardVolume, "volume", volumeParams);
    const sc::Bytes requestWire =
        PlayerCommandCodec::wrapJson(PlayerCommandCodec::encodeRequest(request));
    EXPECT(!requestWire.empty());
    PlayerCommand decodedRequest;
    std::string error;
    EXPECT(PlayerCommandCodec::decodeRequest(requestWire, &decodedRequest, &error));
    EXPECT(error.empty());
    EXPECT(decodedRequest.seq == request.seq);
    EXPECT(decodedRequest.deviceAddress == request.deviceAddress);
    EXPECT(decodedRequest.primaryGuid == request.primaryGuid);
    EXPECT(decodedRequest.groupId == request.groupId);
    EXPECT(decodedRequest.cardId == kCardVolume);
    EXPECT(decodedRequest.action == "volume");
    EXPECT(decodedRequest.scope == "all");
    EXPECT(decodedRequest.params.value(QStringLiteral("value")).toInt() == 66);

    // 校验非法参数与非法卡片/动作。
    QJsonObject badVolume;
    badVolume.insert(QStringLiteral("value"), 150);
    EXPECT(!PlayerCommandCodec::decodeRequest(
        PlayerCommandCodec::wrapJson(PlayerCommandCodec::encodeRequest(
            makeCommand(kCardVolume, "volume", badVolume))),
        &decodedRequest, &error));
    EXPECT(error.find("0..99") != std::string::npos);
    EXPECT(!PlayerCommandCodec::decodeRequest(
        PlayerCommandCodec::wrapJson(PlayerCommandCodec::encodeRequest(
            makeCommand("av.cmd.unknown", "volume", volumeParams))),
        &decodedRequest, &error));
    EXPECT(!findCardAction("av.cmd.unknown"));

    // 同步事件模型往返（含 epoch / controlRev / startAtHostMonoUs）。
    PlayerCommandEvent event;
    event.seq = 7;
    event.groupId = 1002;
    event.roomId = 1;
    event.primaryGuid = "guid-primary-player";
    event.epoch = 3;
    event.playbackId = 2;
    event.controlRev = 11;
    event.hostSeq = 9;
    event.startAtHostMonoUs = 12'345'678;
    event.cardId = kCardPlay;
    event.action = "play";
    event.params = volumeParams;
    const sc::Bytes eventWire =
        PlayerCommandCodec::wrapJson(PlayerCommandCodec::encodeEvent(event));
    PlayerCommandEvent decodedEvent;
    EXPECT(PlayerCommandCodec::decodeEvent(eventWire, &decodedEvent, &error));
    EXPECT(decodedEvent.primaryGuid == "guid-primary-player");
    EXPECT(decodedEvent.epoch == 3 && decodedEvent.controlRev == 11);
    EXPECT(decodedEvent.hostSeq == 9 && decodedEvent.startAtHostMonoUs == 12'345'678);
    EXPECT(decodedEvent.cardId == kCardPlay && decodedEvent.action == "play");

    // 播放器回执与汇总回执往返。
    PlayerCommandAck ack;
    ack.seq = 7;
    ack.cardId = kCardVolume;
    ack.playerGuid = "player-1";
    ack.ok = true;
    ack.appliedAtUs = 99;
    PlayerCommandAck decodedAck;
    EXPECT(PlayerCommandCodec::decodeAck(
        PlayerCommandCodec::wrapJson(PlayerCommandCodec::encodeAck(ack)),
        &decodedAck, &error));
    EXPECT(decodedAck.ok && decodedAck.playerGuid == "player-1");

    std::vector<PlayerCommandAck> replies = {ack};
    GroupCommandAck groupAck = CommandArbiter::aggregateAcks(7, 1002, kCardVolume, replies, 2);
    EXPECT(!groupAck.ok);
    replies.push_back(ack);
    replies.back().playerGuid = "player-2";
    groupAck = CommandArbiter::aggregateAcks(7, 1002, kCardVolume, replies, 2);
    EXPECT(groupAck.ok);
    GroupCommandAck decodedGroupAck;
    EXPECT(PlayerCommandCodec::decodeGroupAck(
        PlayerCommandCodec::encodeGroupAck(groupAck), &decodedGroupAck, &error));
    EXPECT(decodedGroupAck.ok && decodedGroupAck.replies.size() == 2);

    // 仲裁器：房间状态机推进 + 同步元数据单调递增 + 错误分组拒绝。
    storage::MemoryRoomStateStore store;
    room::RoomPlaybackService rooms(store);
    const spgs::control::DeviceAddressResolver resolver =
        [](const std::string& address, spgs::control::DeviceAddress* out) {
            const auto slash = address.find('/');
            if (slash == std::string::npos) {
                return false;
            }
            out->groupId = static_cast<std::uint32_t>(std::stoul(address.substr(0, slash)));
            out->primaryGuid = address.substr(slash + 1);
            return !out->primaryGuid.empty();
        };
    CommandArbiter arbiter(rooms, 1002, 1, resolver);

    QJsonObject loadParams;
    loadParams.insert(QStringLiteral("materialId"), QStringLiteral("material-1"));
    loadParams.insert(QStringLiteral("materialHash"), QString(std::string(64, 'b').c_str()));
    const auto first = arbiter.arbitrate(makeCommand(kCardLoadFile, "load_media", loadParams));
    EXPECT(first.ok);
    EXPECT(first.event.primaryGuid == "guid-primary-player");
    EXPECT(first.event.controlRev == 1 && first.event.hostSeq == 1);
    EXPECT(first.event.epoch == rooms.epoch(1));
    // load_media 是 Control 模式（无 Prepare/Ready 屏障），不带定时启动时间戳。
    EXPECT(first.event.startAtHostMonoUs == 0);

    const auto second = arbiter.arbitrate(makeCommand(kCardPlay, "play"));
    EXPECT(second.ok);
    EXPECT(second.event.startAtHostMonoUs > 0);
    EXPECT(second.event.controlRev > first.event.controlRev);
    EXPECT(second.event.hostSeq > first.event.hostSeq);
    EXPECT(second.event.epoch == first.event.epoch);
    PlayerCommandEvent decodedSecond;
    EXPECT(PlayerCommandCodec::decodeEvent(second.eventWire, &decodedSecond, &error));
    EXPECT(decodedSecond.controlRev == second.event.controlRev);

    PlayerCommand wrongGroup = makeCommand(kCardPlay, "play");
    wrongGroup.groupId = 1001;
    EXPECT(!arbiter.arbitrate(wrongGroup).ok);

    PlayerCommand wrongAddress = makeCommand(kCardPlay, "play");
    wrongAddress.deviceAddress = "1001/guid-primary-player";
    EXPECT(!arbiter.arbitrate(wrongAddress).ok);

    PlayerCommand wrongAction = makeCommand(kCardPlay, "pause");
    EXPECT(!arbiter.arbitrate(wrongAction).ok);

    // 回执汇总：3 个播放器（1 主 + 2 分），重复回执不重复计数，失败立即完成。
    CommandAckCollector collector;
    PlayerCommandAck collectorAck;
    collectorAck.seq = 42;
    collectorAck.cardId = kCardVolume;
    collectorAck.playerGuid = "guid-primary-player";
    collectorAck.ok = true;
    EXPECT(!collector.record(collectorAck, 3, 1002).complete);
    EXPECT(!collector.record(collectorAck, 3, 1002).complete); // duplicate guid
    collectorAck.playerGuid = "guid-replica-1";
    EXPECT(!collector.record(collectorAck, 3, 1002).complete);
    collectorAck.playerGuid = "guid-replica-2";
    const auto complete = collector.record(collectorAck, 3, 1002);
    EXPECT(complete.complete && complete.ack.ok && complete.ack.replies.size() == 3);

    collectorAck.seq = 43;
    collectorAck.playerGuid = "guid-replica-1";
    collectorAck.ok = false;
    collectorAck.error = "decode failed";
    const auto failed = collector.record(collectorAck, 3, 1002);
    EXPECT(failed.complete && !failed.ack.ok);
    EXPECT(failed.ack.error.find("decode failed") != std::string::npos);

    if (g_failures == 0) {
        std::printf("[PASS] player_command_tests (16 cards / JSON payload / arbiter / acks)\n");
        return 0;
    }
    std::printf("[FAIL] player_command_tests: %d assertions failed\n", g_failures);
    return 1;
}
