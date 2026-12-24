#include <QByteArray>
#include <QString>

#include <cstdio>
#include <string>

#include "control/PlayerStatusModel.h"
#include "control/PlayerStatusMonitor.h"

namespace {

int g_failures = 0;

void check(bool condition, const char* what, int line)
{
    if (!condition) {
        std::fprintf(stderr, "FAIL line %d: %s\n", line, what);
        ++g_failures;
    }
}

#define CHECK(cond) check((cond), #cond, __LINE__)

spgs::control::PlayerStatusSnapshot makeSnapshot(const std::string& guid,
                                                 bool primary)
{
    spgs::control::PlayerStatusSnapshot out;
    out.guid = guid;
    out.account = guid;
    out.name = guid;
    out.groupId = 1002;
    out.roomId = 1;
    out.primary = primary;
    out.connState = "Ready";
    out.failure = "None";
    return out;
}

void testCodecRoundTrip()
{
    using namespace spgs::control;
    auto snapshot = makeSnapshot("guid-primary-player", true);
    snapshot.playing = true;
    snapshot.controlRev = 42;
    snapshot.appliedEvents = 7;
    const QByteArray reportJson = encodeStatusReport(snapshot);
    CHECK(statusKindOf(reportJson) == kKindStatusReport);
    PlayerStatusSnapshot decoded;
    CHECK(decodeStatusReport(reportJson, &decoded));
    CHECK(decoded.guid == "guid-primary-player");
    CHECK(decoded.primary);
    CHECK(decoded.playing);
    CHECK(decoded.controlRev == 42);
    CHECK(decoded.appliedEvents == 7);

    const QByteArray offlineJson = encodePrimaryOffline(
        1002, 1, "guid-primary-player", 123456, "status report timeout");
    std::uint32_t groupId = 0, roomId = 0;
    std::string guid, reason;
    std::int64_t sinceUs = 0;
    CHECK(decodePrimaryOffline(offlineJson, &groupId, &roomId, &guid,
                               &sinceUs, &reason));
    CHECK(groupId == 1002 && roomId == 1);
    CHECK(guid == "guid-primary-player");
    CHECK(sinceUs == 123456);
    CHECK(reason == "status report timeout");

    const QByteArray onlineJson = encodePrimaryOnline(
        1002, 1, "guid-primary-player-2", 234567);
    std::string newGuid;
    CHECK(decodePrimaryOnline(onlineJson, nullptr, nullptr, &newGuid, nullptr));
    CHECK(newGuid == "guid-primary-player-2");

    bool ok = false, waiting = false;
    std::string primaryGuid;
    CHECK(decodeStatusResp(encodeStatusResp(true, 99, "guid-primary-player-2",
                                            true, false),
                           &ok, nullptr, &primaryGuid, nullptr, &waiting));
    CHECK(ok && !waiting && primaryGuid == "guid-primary-player-2");

    PlayerAlarm alarm;
    alarm.code = "PRIMARY_OFFLINE";
    alarm.guid = "guid-primary-player";
    PlayerAlarm decodedAlarm;
    CHECK(decodeAlarm(encodeAlarm(alarm), &decodedAlarm));
    CHECK(decodedAlarm.code == "PRIMARY_OFFLINE");
}

void testPrimaryOfflineWaitForNewPrimary()
{
    using namespace spgs::control;
    PlayerStatusMonitorOptions options;
    options.groupId = 1002;
    options.roomId = 1;
    options.configuredPrimaryGuid = "guid-primary-player";
    options.statusTimeoutUs = 1000;
    PlayerStatusMonitor monitor(options);

    CHECK(!monitor.primaryOnline());
    CHECK(!monitor.waitingNewPrimary());

    const auto primaryReport = monitor.onReport(
        101, makeSnapshot("guid-primary-player", true), 0);
    CHECK(monitor.primaryOnline());
    CHECK(!monitor.waitingNewPrimary());
    CHECK(monitor.activePrimaryGuid() == "guid-primary-player");
    bool ok = false;
    decodeStatusResp(primaryReport.respJson, &ok, nullptr, nullptr, nullptr, nullptr);
    CHECK(ok);

    const auto replicaReport = monitor.onReport(
        102, makeSnapshot("guid-replica-1", false), 0);
    CHECK(replicaReport.events.empty());
    CHECK(monitor.view(2, true).members.size() == 2);

    const auto events = monitor.tick(2000);
    CHECK(events.size() == 2);
    bool sawPrimaryOffline = false;
    for (const auto& event : events) {
        if (event.type == PlayerStatusEvent::Type::PrimaryOffline) {
            sawPrimaryOffline = true;
            CHECK(event.alarm.code == "PRIMARY_OFFLINE");
            CHECK(event.alarm.guid == "guid-primary-player");
            std::uint32_t groupId = 0, roomId = 0;
            std::string guid, reason;
            CHECK(decodePrimaryOffline(event.noticeJson, &groupId, &roomId,
                                       &guid, nullptr, &reason));
            CHECK(groupId == 1002 && roomId == 1);
            CHECK(guid == "guid-primary-player");
        }
    }
    CHECK(sawPrimaryOffline);
    CHECK(!monitor.primaryOnline());
    CHECK(monitor.waitingNewPrimary());
    CHECK(monitor.view(2, true).waitingNewPrimary);
    CHECK(monitor.view(2, true).alarms.size() == 2);

    const auto newPrimary = monitor.onReport(
        103, makeSnapshot("guid-primary-player-2", true), 2500);
    CHECK(!monitor.waitingNewPrimary());
    CHECK(monitor.primaryOnline());
    CHECK(monitor.activePrimaryGuid() == "guid-primary-player-2");
    CHECK(newPrimary.events.size() == 1);
    CHECK(newPrimary.events.front().type ==
          PlayerStatusEvent::Type::PrimaryOnline);
    std::string newGuid;
    CHECK(decodePrimaryOnline(newPrimary.events.front().noticeJson,
                              nullptr, nullptr, &newGuid, nullptr));
    CHECK(newGuid == "guid-primary-player-2");
}

void testNoOfflineBeforeFirstPrimary()
{
    using namespace spgs::control;
    PlayerStatusMonitorOptions options;
    options.groupId = 1002;
    options.roomId = 1;
    options.statusTimeoutUs = 1000;
    PlayerStatusMonitor monitor(options);
    monitor.onReport(102, makeSnapshot("guid-replica-1", false), 0);
    const auto events = monitor.tick(5000);
    CHECK(!monitor.waitingNewPrimary());
    for (const auto& event : events) {
        CHECK(event.type != PlayerStatusEvent::Type::PrimaryOffline);
    }
}

void testReplicaOfflineDoesNotStopPrimary()
{
    using namespace spgs::control;
    PlayerStatusMonitorOptions options;
    options.groupId = 1002;
    options.roomId = 1;
    options.statusTimeoutUs = 1000;
    PlayerStatusMonitor monitor(options);
    monitor.onReport(101, makeSnapshot("guid-primary-player", true), 0);
    monitor.onReport(102, makeSnapshot("guid-replica-1", false), 0);
    monitor.onReport(101, makeSnapshot("guid-primary-player", true), 1500);
    const auto events = monitor.tick(2000);
    CHECK(events.size() == 1);
    CHECK(events.front().type == PlayerStatusEvent::Type::ReplicaOffline);
    CHECK(events.front().alarm.code == "REPLICA_OFFLINE");
    CHECK(monitor.primaryOnline());
    CHECK(!monitor.waitingNewPrimary());
    CHECK(monitor.clientIdForGuid("guid-primary-player") == 101);
    CHECK(monitor.clientIdForGuid("guid-replica-1") == 0);
}

void testReplicaLimitPerRoom()
{
    using namespace spgs::control;
    PlayerStatusMonitorOptions options;
    options.groupId = 1002;
    options.roomId = 1;
    options.maxReplicas = 2;
    options.statusTimeoutUs = 1000;
    PlayerStatusMonitor monitor(options);

    CHECK(monitor.maxReplicas() == 2);
    CHECK(monitor.onReport(101, makeSnapshot("guid-primary-player", true), 0)
              .respJson.contains("\"ok\":true"));
    CHECK(monitor.onReport(102, makeSnapshot("guid-replica-1", false), 0)
              .respJson.contains("\"ok\":true"));
    CHECK(monitor.onReport(103, makeSnapshot("guid-replica-2", false), 0)
              .respJson.contains("\"ok\":true"));
    CHECK(monitor.replicaCount() == 2);
    CHECK(monitor.view(3, true).replicaCount == 2);
    CHECK(monitor.view(3, true).maxReplicas == 2);

    const auto third = monitor.onReport(
        104, makeSnapshot("guid-replica-3", false), 100);
    bool ok = true;
    std::string error;
    CHECK(decodeStatusResp(third.respJson, &ok, nullptr, nullptr,
                           nullptr, nullptr, &error));
    CHECK(!ok);
    CHECK(error.find("replica limit reached (max=2)") != std::string::npos);
    CHECK(monitor.clientIdForGuid("guid-replica-3") == 0);
    CHECK(monitor.replicaCount() == 2);
    CHECK(monitor.view(3, true).members.size() == 3);

    // Re-reporting from an admitted replica must not consume a new slot.
    const auto refresh = monitor.onReport(
        102, makeSnapshot("guid-replica-1", false), 200);
    CHECK(refresh.respJson.contains("\"ok\":true"));
    CHECK(monitor.replicaCount() == 2);

    // A configurable cap of 1 rejects the second distinct replica.
    PlayerStatusMonitorOptions singleReplicaOptions = options;
    singleReplicaOptions.maxReplicas = 1;
    PlayerStatusMonitor single(singleReplicaOptions);
    CHECK(single.onReport(101, makeSnapshot("guid-primary-player", true), 0)
              .respJson.contains("\"ok\":true"));
    CHECK(single.onReport(102, makeSnapshot("guid-replica-1", false), 0)
              .respJson.contains("\"ok\":true"));
    CHECK(!single.onReport(103, makeSnapshot("guid-replica-2", false), 0)
               .respJson.contains("\"ok\":true"));
}

} // namespace

int main()
{
    testCodecRoundTrip();
    testPrimaryOfflineWaitForNewPrimary();
    testNoOfflineBeforeFirstPrimary();
    testReplicaOfflineDoesNotStopPrimary();
    testReplicaLimitPerRoom();
    if (g_failures != 0) {
        std::fprintf(stderr, "player_status_tests: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("player_status_tests: ALL PASS\n");
    return 0;
}
