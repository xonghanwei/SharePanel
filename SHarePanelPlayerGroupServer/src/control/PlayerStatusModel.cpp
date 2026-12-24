#include "control/PlayerStatusModel.h"

#include <QJsonDocument>
#include <QJsonValue>
#include <QString>

namespace spgs::control {

namespace {

QByteArray toJson(const QJsonObject& object)
{
    return QJsonDocument(object).toJson(QJsonDocument::Compact);
}

bool parseObject(const QByteArray& json,
                 QJsonObject* out,
                 const char* expectedKind = nullptr)
{
    QJsonParseError error;
    const QJsonDocument document = QJsonDocument::fromJson(json, &error);
    if (error.error != QJsonParseError::NoError || !document.isObject()) {
        return false;
    }
    const QJsonObject object = document.object();
    if (object.value(QStringLiteral("schemaVersion")).toInt(-1) !=
        kPlayerStatusSchemaVersion) {
        return false;
    }
    if (expectedKind != nullptr &&
        object.value(QStringLiteral("kind")).toString().toStdString() != expectedKind) {
        return false;
    }
    *out = object;
    return true;
}

QJsonObject baseObject(const char* kind)
{
    QJsonObject object;
    object.insert(QStringLiteral("kind"), QString::fromLatin1(kind));
    object.insert(QStringLiteral("schemaVersion"), kPlayerStatusSchemaVersion);
    return object;
}

std::string strField(const QJsonObject& object, const char* key)
{
    return object.value(QString::fromLatin1(key)).toString().toStdString();
}

std::uint64_t u64Field(const QJsonObject& object, const char* key)
{
    return object.value(QString::fromLatin1(key)).toVariant().toULongLong();
}

std::int64_t i64Field(const QJsonObject& object, const char* key)
{
    return object.value(QString::fromLatin1(key)).toVariant().toLongLong();
}

} // namespace

std::string statusKindOf(const QByteArray& json)
{
    QJsonObject object;
    if (!parseObject(json, &object)) {
        return {};
    }
    return object.value(QStringLiteral("kind")).toString().toStdString();
}

std::string statusKindOf(const QJsonObject& object)
{
    if (object.value(QStringLiteral("schemaVersion")).toInt(-1) !=
        kPlayerStatusSchemaVersion) {
        return {};
    }
    return object.value(QStringLiteral("kind")).toString().toStdString();
}

QJsonObject PlayerStatusSnapshot::toJson() const
{
    QJsonObject object = baseObject(kKindStatusReport);
    object.insert(QStringLiteral("guid"), QString::fromStdString(guid));
    object.insert(QStringLiteral("account"), QString::fromStdString(account));
    object.insert(QStringLiteral("name"), QString::fromStdString(name));
    object.insert(QStringLiteral("groupId"), static_cast<qint64>(groupId));
    object.insert(QStringLiteral("roomId"), static_cast<qint64>(roomId));
    object.insert(QStringLiteral("primary"), primary);
    object.insert(QStringLiteral("connState"), QString::fromStdString(connState));
    object.insert(QStringLiteral("failure"), QString::fromStdString(failure));
    object.insert(QStringLiteral("lastSeenUs"), static_cast<qint64>(lastSeenUs));
    object.insert(QStringLiteral("prepared"), prepared);
    object.insert(QStringLiteral("playing"), playing);
    object.insert(QStringLiteral("cardId"), QString::fromStdString(cardId));
    object.insert(QStringLiteral("action"), QString::fromStdString(action));
    object.insert(QStringLiteral("materialId"), QString::fromStdString(materialId));
    object.insert(QStringLiteral("lastError"), QString::fromStdString(lastError));
    object.insert(QStringLiteral("epoch"), static_cast<qint64>(epoch));
    object.insert(QStringLiteral("playbackId"), static_cast<qint64>(playbackId));
    object.insert(QStringLiteral("controlRev"), static_cast<qint64>(controlRev));
    object.insert(QStringLiteral("hostSeq"), static_cast<qint64>(hostSeq));
    object.insert(QStringLiteral("positionUs"), static_cast<qint64>(positionUs));
    object.insert(QStringLiteral("startAtHostMonoUs"),
                  static_cast<qint64>(startAtHostMonoUs));
    object.insert(QStringLiteral("avUnitId"), avUnitId);
    object.insert(QStringLiteral("avEvent"), avEvent);
    object.insert(QStringLiteral("avValue"), avValue);
    object.insert(QStringLiteral("appliedEvents"), static_cast<qint64>(appliedEvents));
    object.insert(QStringLiteral("rejectedEvents"), static_cast<qint64>(rejectedEvents));
    object.insert(QStringLiteral("frameSource"), QString::fromStdString(frameSource));
    object.insert(QStringLiteral("fps"), fps);
    object.insert(QStringLiteral("waitingNewPrimary"), waitingNewPrimary);
    return object;
}

bool PlayerStatusSnapshot::fromJson(const QJsonObject& object,
                                    PlayerStatusSnapshot* out)
{
    if (!out || statusKindOf(object) != kKindStatusReport) {
        return false;
    }
    out->guid = strField(object, "guid");
    out->account = strField(object, "account");
    out->name = strField(object, "name");
    out->groupId = object.value(QStringLiteral("groupId")).toVariant().toUInt();
    out->roomId = object.value(QStringLiteral("roomId")).toVariant().toUInt();
    out->primary = object.value(QStringLiteral("primary")).toBool();
    out->connState = strField(object, "connState");
    out->failure = strField(object, "failure");
    out->lastSeenUs = i64Field(object, "lastSeenUs");
    out->prepared = object.value(QStringLiteral("prepared")).toBool();
    out->playing = object.value(QStringLiteral("playing")).toBool();
    out->cardId = strField(object, "cardId");
    out->action = strField(object, "action");
    out->materialId = strField(object, "materialId");
    out->lastError = strField(object, "lastError");
    out->epoch = u64Field(object, "epoch");
    out->playbackId = u64Field(object, "playbackId");
    out->controlRev = u64Field(object, "controlRev");
    out->hostSeq = u64Field(object, "hostSeq");
    out->positionUs = i64Field(object, "positionUs");
    out->startAtHostMonoUs = i64Field(object, "startAtHostMonoUs");
    out->avUnitId = object.value(QStringLiteral("avUnitId")).toInt();
    out->avEvent = object.value(QStringLiteral("avEvent")).toInt();
    out->avValue = object.value(QStringLiteral("avValue")).toInt();
    out->appliedEvents = u64Field(object, "appliedEvents");
    out->rejectedEvents = u64Field(object, "rejectedEvents");
    out->frameSource = strField(object, "frameSource");
    out->fps = object.value(QStringLiteral("fps")).toDouble();
    out->waitingNewPrimary = object.value(QStringLiteral("waitingNewPrimary")).toBool();
    return !out->guid.empty();
}

QJsonObject PlayerAlarm::toJson() const
{
    QJsonObject object = baseObject(kKindAlarm);
    object.insert(QStringLiteral("code"), QString::fromStdString(code));
    object.insert(QStringLiteral("severity"), QString::fromStdString(severity));
    object.insert(QStringLiteral("guid"), QString::fromStdString(guid));
    object.insert(QStringLiteral("sinceUs"), static_cast<qint64>(sinceUs));
    object.insert(QStringLiteral("message"), QString::fromStdString(message));
    return object;
}

bool PlayerAlarm::fromJson(const QJsonObject& object, PlayerAlarm* out)
{
    if (!out || statusKindOf(object) != kKindAlarm) {
        return false;
    }
    out->code = strField(object, "code");
    out->severity = strField(object, "severity");
    out->guid = strField(object, "guid");
    out->sinceUs = i64Field(object, "sinceUs");
    out->message = strField(object, "message");
    return !out->code.empty();
}

QJsonObject PlayerStatusView::toJson() const
{
    QJsonObject object = baseObject(kKindStatusView);
    object.insert(QStringLiteral("groupId"), static_cast<qint64>(groupId));
    object.insert(QStringLiteral("roomId"), static_cast<qint64>(roomId));
    object.insert(QStringLiteral("primaryGuid"), QString::fromStdString(primaryGuid));
    object.insert(QStringLiteral("primaryOnline"), primaryOnline);
    object.insert(QStringLiteral("waitingNewPrimary"), waitingNewPrimary);
    object.insert(QStringLiteral("memberCount"), static_cast<qint64>(memberCount));
    object.insert(QStringLiteral("replicaCount"), static_cast<qint64>(replicaCount));
    object.insert(QStringLiteral("maxReplicas"), static_cast<qint64>(maxReplicas));
    object.insert(QStringLiteral("uplinkConnected"), uplinkConnected);
    QJsonArray memberArray;
    for (const auto& member : members) {
        memberArray.append(member.toJson());
    }
    object.insert(QStringLiteral("members"), memberArray);
    QJsonArray alarmArray;
    for (const auto& alarm : alarms) {
        alarmArray.append(alarm.toJson());
    }
    object.insert(QStringLiteral("alarms"), alarmArray);
    return object;
}

QByteArray PlayerStatusView::toJsonBytes() const
{
    return QJsonDocument(toJson()).toJson(QJsonDocument::Compact);
}

QByteArray encodeStatusReport(const PlayerStatusSnapshot& snapshot)
{
    return toJson(snapshot.toJson());
}

bool decodeStatusReport(const QByteArray& json, PlayerStatusSnapshot* out)
{
    QJsonObject object;
    return parseObject(json, &object, kKindStatusReport) &&
           PlayerStatusSnapshot::fromJson(object, out);
}

QByteArray encodeStatusResp(bool ok,
                            std::int64_t serverTimeUs,
                            const std::string& primaryGuid,
                            bool primaryOnline,
                            bool waitingNewPrimary,
                            const std::string& error)
{
    QJsonObject object = baseObject(kKindStatusResp);
    object.insert(QStringLiteral("ok"), ok);
    object.insert(QStringLiteral("serverTimeUs"), static_cast<qint64>(serverTimeUs));
    object.insert(QStringLiteral("primaryGuid"), QString::fromStdString(primaryGuid));
    object.insert(QStringLiteral("primaryOnline"), primaryOnline);
    object.insert(QStringLiteral("waitingNewPrimary"), waitingNewPrimary);
    if (!error.empty()) {
        object.insert(QStringLiteral("error"), QString::fromStdString(error));
    }
    return toJson(object);
}

bool decodeStatusResp(const QByteArray& json,
                      bool* ok,
                      std::int64_t* serverTimeUs,
                      std::string* primaryGuid,
                      bool* primaryOnline,
                      bool* waitingNewPrimary,
                      std::string* error)
{
    QJsonObject object;
    if (!parseObject(json, &object, kKindStatusResp)) {
        return false;
    }
    if (ok) *ok = object.value(QStringLiteral("ok")).toBool();
    if (serverTimeUs) *serverTimeUs = i64Field(object, "serverTimeUs");
    if (primaryGuid) *primaryGuid = strField(object, "primaryGuid");
    if (primaryOnline) *primaryOnline = object.value(QStringLiteral("primaryOnline")).toBool();
    if (waitingNewPrimary) {
        *waitingNewPrimary =
            object.value(QStringLiteral("waitingNewPrimary")).toBool();
    }
    if (error) *error = strField(object, "error");
    return true;
}

QByteArray encodeStatusQuery(std::uint32_t groupId,
                             std::uint32_t roomId,
                             const std::string& guid)
{
    QJsonObject object = baseObject(kKindStatusQuery);
    object.insert(QStringLiteral("groupId"), static_cast<qint64>(groupId));
    object.insert(QStringLiteral("roomId"), static_cast<qint64>(roomId));
    object.insert(QStringLiteral("guid"), QString::fromStdString(guid));
    return toJson(object);
}

bool decodeStatusQuery(const QByteArray& json,
                       std::uint32_t* groupId,
                       std::uint32_t* roomId,
                       std::string* guid)
{
    QJsonObject object;
    if (!parseObject(json, &object, kKindStatusQuery)) {
        return false;
    }
    if (groupId) *groupId = object.value(QStringLiteral("groupId")).toVariant().toUInt();
    if (roomId) *roomId = object.value(QStringLiteral("roomId")).toVariant().toUInt();
    if (guid) *guid = strField(object, "guid");
    return true;
}

QByteArray encodeAlarm(const PlayerAlarm& alarm)
{
    return toJson(alarm.toJson());
}

bool decodeAlarm(const QByteArray& json, PlayerAlarm* out)
{
    QJsonObject object;
    return parseObject(json, &object, kKindAlarm) && PlayerAlarm::fromJson(object, out);
}

QByteArray encodePrimaryOffline(std::uint32_t groupId,
                                std::uint32_t roomId,
                                const std::string& offlinePrimaryGuid,
                                std::int64_t sinceUs,
                                const std::string& reason)
{
    QJsonObject object = baseObject(kKindPrimaryOffline);
    object.insert(QStringLiteral("groupId"), static_cast<qint64>(groupId));
    object.insert(QStringLiteral("roomId"), static_cast<qint64>(roomId));
    object.insert(QStringLiteral("offlinePrimaryGuid"),
                  QString::fromStdString(offlinePrimaryGuid));
    object.insert(QStringLiteral("sinceUs"), static_cast<qint64>(sinceUs));
    object.insert(QStringLiteral("reason"), QString::fromStdString(reason));
    object.insert(QStringLiteral("policy"), QString::fromLatin1(kPrimaryOfflinePolicyWait));
    return toJson(object);
}

bool decodePrimaryOffline(const QByteArray& json,
                          std::uint32_t* groupId,
                          std::uint32_t* roomId,
                          std::string* offlinePrimaryGuid,
                          std::int64_t* sinceUs,
                          std::string* reason)
{
    QJsonObject object;
    if (!parseObject(json, &object, kKindPrimaryOffline)) {
        return false;
    }
    if (object.value(QStringLiteral("policy")).toString().toStdString() !=
        kPrimaryOfflinePolicyWait) {
        return false;
    }
    if (groupId) *groupId = object.value(QStringLiteral("groupId")).toVariant().toUInt();
    if (roomId) *roomId = object.value(QStringLiteral("roomId")).toVariant().toUInt();
    if (offlinePrimaryGuid) *offlinePrimaryGuid = strField(object, "offlinePrimaryGuid");
    if (sinceUs) *sinceUs = i64Field(object, "sinceUs");
    if (reason) *reason = strField(object, "reason");
    return true;
}

QByteArray encodePrimaryOnline(std::uint32_t groupId,
                               std::uint32_t roomId,
                               const std::string& newPrimaryGuid,
                               std::int64_t sinceUs)
{
    QJsonObject object = baseObject(kKindPrimaryOnline);
    object.insert(QStringLiteral("groupId"), static_cast<qint64>(groupId));
    object.insert(QStringLiteral("roomId"), static_cast<qint64>(roomId));
    object.insert(QStringLiteral("newPrimaryGuid"),
                  QString::fromStdString(newPrimaryGuid));
    object.insert(QStringLiteral("sinceUs"), static_cast<qint64>(sinceUs));
    return toJson(object);
}

bool decodePrimaryOnline(const QByteArray& json,
                         std::uint32_t* groupId,
                         std::uint32_t* roomId,
                         std::string* newPrimaryGuid,
                         std::int64_t* sinceUs)
{
    QJsonObject object;
    if (!parseObject(json, &object, kKindPrimaryOnline)) {
        return false;
    }
    if (groupId) *groupId = object.value(QStringLiteral("groupId")).toVariant().toUInt();
    if (roomId) *roomId = object.value(QStringLiteral("roomId")).toVariant().toUInt();
    if (newPrimaryGuid) *newPrimaryGuid = strField(object, "newPrimaryGuid");
    if (sinceUs) *sinceUs = i64Field(object, "sinceUs");
    return !strField(object, "newPrimaryGuid").empty();
}

} // namespace spgs::control
