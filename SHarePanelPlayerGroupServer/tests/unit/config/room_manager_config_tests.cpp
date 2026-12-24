#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QString>

#include <cstdio>
#include <cstdlib>
#include <string>

#include "config/RoomManagerConfig.h"

namespace {

int g_failures = 0;

void check(bool condition, const char* what, int line)
{
    if (!condition) {
        std::fprintf(stderr, "FAIL line %d: %s\n", line, what);
        ++g_failures;
    }
}

QJsonObject fromJson(const char* text)
{
    QJsonParseError error;
    const QJsonDocument doc = QJsonDocument::fromJson(text, &error);
    if (error.error != QJsonParseError::NoError || !doc.isObject()) {
        std::fprintf(stderr, "test fixture JSON invalid: %s\n",
                     error.errorString().toUtf8().constData());
        std::exit(2);
    }
    return doc.object();
}

#define CHECK(cond) check((cond), #cond, __LINE__)

void testLegacySingleRoom()
{
    const auto result = spgs::config::expandRooms(fromJson(R"({
        "groupId": 1002,
        "clientPort": 19604,
        "controlPort": 19602,
        "centerAccount": "player-gs-mgmt",
        "centerGuid": "guid-player-gs-mgmt",
        "centerPassword": "player-gs-secret"
    })"));
    CHECK(result.ok());
    if (!result.ok()) return;
    CHECK(result.rooms.size() == 1);
    CHECK(result.rooms[0].groupId == 1002);
    CHECK(result.rooms[0].roomId == 1);
    CHECK(result.rooms[0].values.value(QStringLiteral("clientPort")).toInt() == 19604);
    CHECK(result.rooms[0].values.value(QStringLiteral("controlPort")).toInt() == 19602);
    CHECK(result.rooms[0].values.value(QStringLiteral("account")).toString() ==
          QStringLiteral("player-gs-mgmt"));
    CHECK(result.rooms[0].values.value(QStringLiteral("guid")).toString() ==
          QStringLiteral("guid-player-gs-mgmt"));
    CHECK(result.rooms[0].values.value(QStringLiteral("password")).toString() ==
          QStringLiteral("player-gs-secret"));
}

void testMultiRoomInheritanceAndDerivation()
{
    const auto result = spgs::config::expandRooms(fromJson(R"({
        "clientPort": 19604,
        "controlPort": 19602,
        "stateDb": "/home/xong/spgs-data/state/rooms.db",
        "centerHost": "127.0.0.1",
        "centerPort": 19600,
        "account": "player-gs-mgmt",
        "password": "player-gs-secret",
        "rooms": [
            {"groupId": 1002, "guid": "guid-player-gs-mgmt", "primaryGuid": "guid-primary-player"},
            {"groupId": 1003, "roomId": 2, "guid": "guid-player-gs-mgmt-1003",
             "primaryGuid": "guid-primary-player-1003", "controlPort": 19612}
        ]
    })"));
    CHECK(result.ok());
    if (!result.ok()) return;
    CHECK(result.rooms.size() == 2);

    const auto& first = result.rooms[0];
    const auto& second = result.rooms[1];
    CHECK(first.groupId == 1002 && first.roomId == 1);
    CHECK(second.groupId == 1003 && second.roomId == 2);
    CHECK(first.values.value(QStringLiteral("clientPort")).toInt() == 19604);
    CHECK(first.values.value(QStringLiteral("controlPort")).toInt() == 19602);
    CHECK(second.values.value(QStringLiteral("clientPort")).toInt() == 19605);
    CHECK(second.values.value(QStringLiteral("controlPort")).toInt() == 19612);
    CHECK(first.values.value(QStringLiteral("stateDb")).toString() ==
          QStringLiteral("/home/xong/spgs-data/state/rooms-group-1002.db"));
    CHECK(second.values.value(QStringLiteral("stateDb")).toString() ==
          QStringLiteral("/home/xong/spgs-data/state/rooms-group-1003.db"));
    CHECK(first.values.value(QStringLiteral("centerHost")).toString() ==
          QStringLiteral("127.0.0.1"));
    CHECK(second.values.value(QStringLiteral("password")).toString() ==
          QStringLiteral("player-gs-secret"));
    CHECK(first.values.value(QStringLiteral("guid")).toString() ==
          QStringLiteral("guid-player-gs-mgmt"));
    CHECK(second.values.value(QStringLiteral("guid")).toString() ==
          QStringLiteral("guid-player-gs-mgmt-1003"));
    CHECK(first.values.value(QStringLiteral("rooms")).isUndefined());
}

void testValidationErrors()
{
    CHECK(!spgs::config::expandRooms(fromJson(R"({"rooms": []})")).ok());
    CHECK(!spgs::config::expandRooms(fromJson(R"({"rooms": [{"roomId": 1}]})")).ok());
    CHECK(!spgs::config::expandRooms(fromJson(R"({
        "rooms": [{"groupId": 1002}, {"groupId": 1002, "roomId": 2}]
    })")).ok());
    CHECK(!spgs::config::expandRooms(fromJson(R"({
        "rooms": [{"groupId": 1002, "roomId": 1}, {"groupId": 1003, "roomId": 1}]
    })")).ok());
    CHECK(!spgs::config::expandRooms(fromJson(R"({
        "rooms": [{"groupId": 1002, "clientPort": 19604, "controlPort": 19602},
                  {"groupId": 1003, "clientPort": 19604, "controlPort": 19612}]
    })")).ok());
    CHECK(!spgs::config::expandRooms(fromJson(R"({
        "rooms": [{"groupId": 1002, "clientPort": 19604, "controlPort": 19602},
                  {"groupId": 1003, "clientPort": 19614, "controlPort": 19602}]
    })")).ok());
}

void testRoomAndReplicaLimits()
{
    using namespace spgs::config;
    const auto eightRooms = expandRooms(fromJson(R"({
        "maxRooms": 8,
        "maxReplicasPerRoom": 2,
        "rooms": [
            {"groupId": 1002}, {"groupId": 1003}, {"groupId": 1004}, {"groupId": 1005},
            {"groupId": 1006}, {"groupId": 1007}, {"groupId": 1008}, {"groupId": 1009}
        ]
    })"));
    CHECK(eightRooms.ok());
    if (!eightRooms.ok()) return;
    CHECK(eightRooms.maxRooms == 8);
    CHECK(eightRooms.maxReplicasPerRoom == 2);
    CHECK(eightRooms.rooms.size() == 8);
    CHECK(eightRooms.rooms[0].values.value(QStringLiteral("maxRooms")).toInt() == 8);
    CHECK(eightRooms.rooms[7].values.value(QStringLiteral("maxReplicasPerRoom")).toInt() == 2);

    const auto nineRooms = expandRooms(fromJson(R"({
        "maxRooms": 8,
        "rooms": [
            {"groupId": 1002}, {"groupId": 1003}, {"groupId": 1004}, {"groupId": 1005},
            {"groupId": 1006}, {"groupId": 1007}, {"groupId": 1008}, {"groupId": 1009},
            {"groupId": 1010}
        ]
    })"));
    CHECK(!nineRooms.ok());
    CHECK(nineRooms.error.find("exceeding maxRooms=8") != std::string::npos);

    const auto customLimit = expandRooms(fromJson(R"({
        "maxRooms": 4,
        "maxReplicasPerRoom": 1,
        "rooms": [{"groupId": 1002}, {"groupId": 1003}]
    })"));
    CHECK(customLimit.ok());
    if (customLimit.ok()) {
        CHECK(customLimit.maxRooms == 4);
        CHECK(customLimit.maxReplicasPerRoom == 1);
        CHECK(customLimit.rooms[0].values.value(QStringLiteral("maxReplicasPerRoom")).toInt() == 1);
    }
    CHECK(!expandRooms(fromJson(R"({"maxRooms": 0, "groupId": 1002})")).ok());
    CHECK(!expandRooms(fromJson(R"({"maxReplicasPerRoom": -1, "groupId": 1002})")).ok());
}

} // namespace

int main()
{
    testLegacySingleRoom();
    testMultiRoomInheritanceAndDerivation();
    testValidationErrors();
    testRoomAndReplicaLimits();
    if (g_failures != 0) {
        std::fprintf(stderr, "room_manager_config_tests: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("room_manager_config_tests: ALL PASS\n");
    return 0;
}
