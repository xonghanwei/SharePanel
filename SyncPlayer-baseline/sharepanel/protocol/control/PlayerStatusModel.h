#pragma once

#include <QByteArray>
#include <QJsonArray>
#include <QJsonObject>

#include <cstdint>
#include <string>
#include <vector>

namespace spgs::control {

constexpr int kPlayerStatusSchemaVersion = 1;
constexpr const char* kKindStatusReport = "player.status.report";
constexpr const char* kKindStatusResp = "player.status.resp";
constexpr const char* kKindStatusQuery = "player.status.query";
constexpr const char* kKindStatusView = "player.status.view";
constexpr const char* kKindAlarm = "player.alarm";
constexpr const char* kKindPrimaryOffline = "player.primary.offline";
constexpr const char* kKindPrimaryOnline = "player.primary.online";
constexpr const char* kPrimaryOfflinePolicyWait = "wait-for-new-primary";
constexpr const char* kPrimaryOfflineMessage =
    "primary offline, waiting for new primary";
constexpr const char* kAlarmReplicaLimit = "REPLICA_LIMIT_REACHED";

struct PlayerStatusSnapshot {
    std::string guid;
    std::string account;
    std::string name;
    std::uint32_t groupId = 0;
    std::uint32_t roomId = 1;
    bool primary = false;
    std::string connState = "Ready";
    std::string failure = "None";
    std::int64_t lastSeenUs = 0;
    bool prepared = false;
    bool playing = false;
    std::string cardId;
    std::string action;
    std::string materialId;
    std::string lastError;
    std::uint64_t epoch = 0;
    std::uint64_t playbackId = 0;
    std::uint64_t controlRev = 0;
    std::uint64_t hostSeq = 0;
    std::int64_t positionUs = 0;
    std::int64_t startAtHostMonoUs = 0;
    int avUnitId = 0;
    int avEvent = 0;
    int avValue = 0;
    std::uint64_t appliedEvents = 0;
    std::uint64_t rejectedEvents = 0;
    std::string frameSource = "none";
    double fps = 0.0;
    bool waitingNewPrimary = false;

    QJsonObject toJson() const;
    static bool fromJson(const QJsonObject& object, PlayerStatusSnapshot* out);
};

struct PlayerAlarm {
    std::string code;
    std::string severity = "warning";
    std::string guid;
    std::int64_t sinceUs = 0;
    std::string message;

    QJsonObject toJson() const;
    static bool fromJson(const QJsonObject& object, PlayerAlarm* out);
};

struct PlayerStatusView {
    std::uint32_t groupId = 0;
    std::uint32_t roomId = 1;
    std::string primaryGuid;
    bool primaryOnline = false;
    bool waitingNewPrimary = false;
    std::vector<PlayerStatusSnapshot> members;
    std::vector<PlayerAlarm> alarms;
    std::size_t memberCount = 0;
    std::size_t replicaCount = 0;
    std::uint32_t maxReplicas = 2;
    bool uplinkConnected = false;

    QJsonObject toJson() const;
    QByteArray toJsonBytes() const;
};

// Returns the `kind` field of a raw JSON object, or an empty string.
std::string statusKindOf(const QByteArray& json);
std::string statusKindOf(const QJsonObject& object);

QByteArray encodeStatusReport(const PlayerStatusSnapshot& snapshot);
bool decodeStatusReport(const QByteArray& json, PlayerStatusSnapshot* out);

QByteArray encodeStatusResp(bool ok,
                            std::int64_t serverTimeUs,
                            const std::string& primaryGuid,
                            bool primaryOnline,
                            bool waitingNewPrimary,
                            const std::string& error = {});
bool decodeStatusResp(const QByteArray& json,
                      bool* ok,
                      std::int64_t* serverTimeUs,
                      std::string* primaryGuid,
                      bool* primaryOnline,
                      bool* waitingNewPrimary,
                      std::string* error = nullptr);

QByteArray encodeStatusQuery(std::uint32_t groupId,
                             std::uint32_t roomId,
                             const std::string& guid);
bool decodeStatusQuery(const QByteArray& json,
                       std::uint32_t* groupId,
                       std::uint32_t* roomId,
                       std::string* guid);

QByteArray encodeAlarm(const PlayerAlarm& alarm);
bool decodeAlarm(const QByteArray& json, PlayerAlarm* out);

// Decided policy: on primary offline, notify all replicas in the room and
// wait for a new primary to come online; never promote a replica automatically.
QByteArray encodePrimaryOffline(std::uint32_t groupId,
                                std::uint32_t roomId,
                                const std::string& offlinePrimaryGuid,
                                std::int64_t sinceUs,
                                const std::string& reason);
bool decodePrimaryOffline(const QByteArray& json,
                          std::uint32_t* groupId,
                          std::uint32_t* roomId,
                          std::string* offlinePrimaryGuid,
                          std::int64_t* sinceUs,
                          std::string* reason);

QByteArray encodePrimaryOnline(std::uint32_t groupId,
                               std::uint32_t roomId,
                               const std::string& newPrimaryGuid,
                               std::int64_t sinceUs);
bool decodePrimaryOnline(const QByteArray& json,
                         std::uint32_t* groupId,
                         std::uint32_t* roomId,
                         std::string* newPrimaryGuid,
                         std::int64_t* sinceUs);

} // namespace spgs::control
