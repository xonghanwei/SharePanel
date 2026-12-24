#include "control/PlayerCommandCodec.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>

#include "SharePanel/Core/BusinessPayload.h"
#include "SharePanel/Core/BusinessPayloadCodec.h"

namespace spgs::control {
namespace {

constexpr const char* kKindRequest = "player.command";
constexpr const char* kKindEvent = "player.command.event";
constexpr const char* kKindAck = "player.command.ack";
constexpr const char* kKindGroupAck = "group.command.ack";

QByteArray toJson(const QJsonObject& object)
{
    return QJsonDocument(object).toJson(QJsonDocument::Compact);
}

bool parseJson(const QByteArray& json,
               QJsonObject* out,
               std::string* error,
               const char* expectedKind)
{
    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(json, &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
        if (error != nullptr) {
            *error = "invalid JSON payload";
        }
        return false;
    }
    const QJsonObject object = document.object();
    const int version = object.value(QStringLiteral("schemaVersion")).toInt(-1);
    if (version != kPlayerCommandSchemaVersion) {
        if (error != nullptr) {
            *error = "unsupported player command schemaVersion";
        }
        return false;
    }
    if (expectedKind != nullptr &&
        object.value(QStringLiteral("kind")).toString().toStdString() != expectedKind) {
        if (error != nullptr) {
            *error = "unexpected player command kind";
        }
        return false;
    }
    *out = object;
    return true;
}

} // namespace

sc::Bytes PlayerCommandCodec::wrapJson(const QByteArray& json, std::string* error)
{
    const sc::Bytes body(json.constBegin(), json.constEnd());
    const sc::BusinessPayload payload =
        sc::BusinessPayloadCodec::makeSimple(body, sc::PayloadEncoding::Json);
    sc::BusinessPayloadCodec codec;
    const auto encoded = codec.encode(payload);
    if (!encoded.ok()) {
        if (error != nullptr) {
            *error = "business payload encode failed";
        }
        return {};
    }
    return encoded.value;
}

bool PlayerCommandCodec::unwrapJson(const sc::Bytes& wire,
                                    QByteArray* json,
                                    std::string* error)
{
    sc::BusinessPayloadCodec codec;
    const auto decoded = codec.decode(wire);
    if (!decoded.ok()) {
        if (error != nullptr) {
            *error = "business payload decode failed";
        }
        return false;
    }
    if (decoded.value.header.encoding !=
        static_cast<std::uint8_t>(sc::PayloadEncoding::Json)) {
        if (error != nullptr) {
            *error = "business payload is not JSON encoded";
        }
        return false;
    }
    for (const auto& section : decoded.value.sections) {
        if (section.header.tag == static_cast<std::uint16_t>(sc::PayloadSectionTag::Body)) {
            json->clear();
            json->append(reinterpret_cast<const char*>(section.value.data()),
                         static_cast<qsizetype>(section.value.size()));
            return true;
        }
    }
    if (error != nullptr) {
        *error = "business payload has no body section";
    }
    return false;
}

QByteArray PlayerCommandCodec::encodeRequest(const PlayerCommand& command)
{
    QJsonObject object;
    object.insert(QStringLiteral("kind"), QString::fromLatin1(kKindRequest));
    object.insert(QStringLiteral("schemaVersion"), kPlayerCommandSchemaVersion);
    object.insert(QStringLiteral("seq"), static_cast<qint64>(command.seq));
    object.insert(QStringLiteral("deviceAddress"),
                  QString::fromStdString(command.deviceAddress));
    object.insert(QStringLiteral("groupId"), static_cast<qint64>(command.groupId));
    object.insert(QStringLiteral("primaryGuid"),
                  QString::fromStdString(command.primaryGuid));
    object.insert(QStringLiteral("cardId"), QString::fromStdString(command.cardId));
    object.insert(QStringLiteral("action"), QString::fromStdString(command.action));
    object.insert(QStringLiteral("scope"), QString::fromStdString(command.scope));
    object.insert(QStringLiteral("params"), command.params);
    object.insert(QStringLiteral("issuedAtUs"), static_cast<qint64>(command.issuedAtUs));
    return toJson(object);
}

bool PlayerCommandCodec::decodeRequest(const sc::Bytes& wire,
                                       PlayerCommand* out,
                                       std::string* error)
{
    QByteArray json;
    if (!unwrapJson(wire, &json, error)) {
        return false;
    }
    QJsonObject object;
    if (!parseJson(json, &object, error, kKindRequest)) {
        return false;
    }
    out->seq = static_cast<std::uint64_t>(
        object.value(QStringLiteral("seq")).toVariant().toULongLong());
    out->deviceAddress =
        object.value(QStringLiteral("deviceAddress")).toString().toStdString();
    out->groupId = object.value(QStringLiteral("groupId")).toVariant().toUInt();
    out->primaryGuid = object.value(QStringLiteral("primaryGuid")).toString().toStdString();
    out->cardId = object.value(QStringLiteral("cardId")).toString().toStdString();
    out->action = object.value(QStringLiteral("action")).toString().toStdString();
    out->scope = object.value(QStringLiteral("scope")).toString("all").toStdString();
    out->params = object.value(QStringLiteral("params")).toObject();
    out->issuedAtUs = static_cast<std::int64_t>(
        object.value(QStringLiteral("issuedAtUs")).toVariant().toLongLong());
    if (!findCardAction(out->cardId) || out->action.empty()) {
        if (error != nullptr) {
            *error = "unknown cardId or empty action";
        }
        return false;
    }
    return validateParams(out->action, out->params, error);
}

QByteArray PlayerCommandCodec::encodeEvent(const PlayerCommandEvent& event)
{
    QJsonObject object;
    object.insert(QStringLiteral("kind"), QString::fromLatin1(kKindEvent));
    object.insert(QStringLiteral("schemaVersion"), kPlayerCommandSchemaVersion);
    object.insert(QStringLiteral("seq"), static_cast<qint64>(event.seq));
    object.insert(QStringLiteral("groupId"), static_cast<qint64>(event.groupId));
    object.insert(QStringLiteral("roomId"), static_cast<qint64>(event.roomId));
    object.insert(QStringLiteral("primaryGuid"), QString::fromStdString(event.primaryGuid));
    object.insert(QStringLiteral("epoch"), static_cast<qint64>(event.epoch));
    object.insert(QStringLiteral("playbackId"), static_cast<qint64>(event.playbackId));
    object.insert(QStringLiteral("controlRev"), static_cast<qint64>(event.controlRev));
    object.insert(QStringLiteral("hostSeq"), static_cast<qint64>(event.hostSeq));
    object.insert(QStringLiteral("startAtHostMonoUs"),
                  static_cast<qint64>(event.startAtHostMonoUs));
    object.insert(QStringLiteral("cardId"), QString::fromStdString(event.cardId));
    object.insert(QStringLiteral("action"), QString::fromStdString(event.action));
    object.insert(QStringLiteral("params"), event.params);
    return toJson(object);
}

bool PlayerCommandCodec::decodeEvent(const sc::Bytes& wire,
                                     PlayerCommandEvent* out,
                                     std::string* error)
{
    QByteArray json;
    if (!unwrapJson(wire, &json, error)) {
        return false;
    }
    QJsonObject object;
    if (!parseJson(json, &object, error, kKindEvent)) {
        return false;
    }
    out->seq = static_cast<std::uint64_t>(
        object.value(QStringLiteral("seq")).toVariant().toULongLong());
    out->groupId = object.value(QStringLiteral("groupId")).toVariant().toUInt();
    out->roomId = object.value(QStringLiteral("roomId")).toVariant().toUInt();
    out->primaryGuid = object.value(QStringLiteral("primaryGuid")).toString().toStdString();
    out->epoch = static_cast<std::uint64_t>(
        object.value(QStringLiteral("epoch")).toVariant().toULongLong());
    out->playbackId = static_cast<std::uint64_t>(
        object.value(QStringLiteral("playbackId")).toVariant().toULongLong());
    out->controlRev = static_cast<std::uint64_t>(
        object.value(QStringLiteral("controlRev")).toVariant().toULongLong());
    out->hostSeq = static_cast<std::uint64_t>(
        object.value(QStringLiteral("hostSeq")).toVariant().toULongLong());
    out->startAtHostMonoUs = static_cast<std::int64_t>(
        object.value(QStringLiteral("startAtHostMonoUs")).toVariant().toLongLong());
    out->cardId = object.value(QStringLiteral("cardId")).toString().toStdString();
    out->action = object.value(QStringLiteral("action")).toString().toStdString();
    out->params = object.value(QStringLiteral("params")).toObject();
    return true;
}

QByteArray PlayerCommandCodec::encodeAck(const PlayerCommandAck& ack)
{
    QJsonObject object;
    object.insert(QStringLiteral("kind"), QString::fromLatin1(kKindAck));
    object.insert(QStringLiteral("schemaVersion"), kPlayerCommandSchemaVersion);
    object.insert(QStringLiteral("seq"), static_cast<qint64>(ack.seq));
    object.insert(QStringLiteral("cardId"), QString::fromStdString(ack.cardId));
    object.insert(QStringLiteral("playerGuid"), QString::fromStdString(ack.playerGuid));
    object.insert(QStringLiteral("ok"), ack.ok);
    object.insert(QStringLiteral("error"), QString::fromStdString(ack.error));
    object.insert(QStringLiteral("appliedAtUs"), static_cast<qint64>(ack.appliedAtUs));
    return toJson(object);
}

bool PlayerCommandCodec::decodeAck(const sc::Bytes& wire,
                                   PlayerCommandAck* out,
                                   std::string* error)
{
    QByteArray json;
    if (!unwrapJson(wire, &json, error)) {
        return false;
    }
    QJsonObject object;
    if (!parseJson(json, &object, error, kKindAck)) {
        return false;
    }
    out->seq = static_cast<std::uint64_t>(
        object.value(QStringLiteral("seq")).toVariant().toULongLong());
    out->cardId = object.value(QStringLiteral("cardId")).toString().toStdString();
    out->playerGuid = object.value(QStringLiteral("playerGuid")).toString().toStdString();
    out->ok = object.value(QStringLiteral("ok")).toBool();
    out->error = object.value(QStringLiteral("error")).toString().toStdString();
    out->appliedAtUs = static_cast<std::int64_t>(
        object.value(QStringLiteral("appliedAtUs")).toVariant().toLongLong());
    return true;
}

QByteArray PlayerCommandCodec::encodeGroupAck(const GroupCommandAck& ack)
{
    QJsonObject object;
    object.insert(QStringLiteral("kind"), QString::fromLatin1(kKindGroupAck));
    object.insert(QStringLiteral("schemaVersion"), kPlayerCommandSchemaVersion);
    object.insert(QStringLiteral("seq"), static_cast<qint64>(ack.seq));
    object.insert(QStringLiteral("groupId"), static_cast<qint64>(ack.groupId));
    object.insert(QStringLiteral("cardId"), QString::fromStdString(ack.cardId));
    object.insert(QStringLiteral("ok"), ack.ok);
    object.insert(QStringLiteral("error"), QString::fromStdString(ack.error));
    QJsonArray replies;
    for (const auto& reply : ack.replies) {
        QJsonObject item;
        item.insert(QStringLiteral("playerGuid"), QString::fromStdString(reply.playerGuid));
        item.insert(QStringLiteral("ok"), reply.ok);
        item.insert(QStringLiteral("error"), QString::fromStdString(reply.error));
        replies.append(item);
    }
    object.insert(QStringLiteral("replies"), replies);
    return toJson(object);
}

bool PlayerCommandCodec::decodeGroupAck(const QByteArray& json,
                                        GroupCommandAck* out,
                                        std::string* error)
{
    QJsonObject object;
    if (!parseJson(json, &object, error, kKindGroupAck)) {
        return false;
    }
    out->seq = static_cast<std::uint64_t>(
        object.value(QStringLiteral("seq")).toVariant().toULongLong());
    out->groupId = object.value(QStringLiteral("groupId")).toVariant().toUInt();
    out->cardId = object.value(QStringLiteral("cardId")).toString().toStdString();
    out->ok = object.value(QStringLiteral("ok")).toBool();
    out->error = object.value(QStringLiteral("error")).toString().toStdString();
    out->replies.clear();
    const QJsonArray replies = object.value(QStringLiteral("replies")).toArray();
    for (const auto& value : replies) {
        const QJsonObject item = value.toObject();
        PlayerCommandAck ack;
        ack.playerGuid = item.value(QStringLiteral("playerGuid")).toString().toStdString();
        ack.ok = item.value(QStringLiteral("ok")).toBool();
        ack.error = item.value(QStringLiteral("error")).toString().toStdString();
        out->replies.push_back(ack);
    }
    return true;
}

} // namespace spgs::control
