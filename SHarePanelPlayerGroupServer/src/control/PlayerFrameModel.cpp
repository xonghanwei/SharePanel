#include "control/PlayerFrameModel.h"

#include <QJsonDocument>

namespace spgs::control {

namespace {

QJsonObject baseFrameObject(const char* kind)
{
    QJsonObject object;
    object.insert(QStringLiteral("schemaVersion"), kFrameSchemaVersion);
    object.insert(QStringLiteral("kind"), QString::fromLatin1(kind));
    return object;
}

bool parseFrameObject(const QByteArray& json, const char* expectedKind,
                      QJsonObject* out, std::string* error)
{
    if (out) {
        *out = QJsonObject{};
    }
    QJsonParseError parseError{};
    const QJsonDocument doc = QJsonDocument::fromJson(json, &parseError);
    if (!doc.isObject()) {
        if (error) *error = "frame json parse failed";
        return false;
    }
    const QJsonObject object = doc.object();
    if (object.value(QStringLiteral("schemaVersion")).toInt() !=
        kFrameSchemaVersion ||
        object.value(QStringLiteral("kind")).toString().toStdString() !=
            expectedKind) {
        if (error) *error = "unexpected frame message kind";
        return false;
    }
    if (out) {
        *out = object;
    }
    return true;
}

} // namespace

QByteArray encodeFrameOffer(const PlayerFrameOffer& offer)
{
    QJsonObject object = baseFrameObject(kKindFrameOffer);
    object.insert(QStringLiteral("guid"), QString::fromStdString(offer.guid));
    object.insert(QStringLiteral("groupId"), static_cast<qint64>(offer.groupId));
    object.insert(QStringLiteral("roomId"), static_cast<qint64>(offer.roomId));
    object.insert(QStringLiteral("frameId"), QString::fromStdString(offer.frameId));
    object.insert(QStringLiteral("width"), offer.width);
    object.insert(QStringLiteral("height"), offer.height);
    object.insert(QStringLiteral("size"), static_cast<qint64>(offer.size));
    object.insert(QStringLiteral("totalChunks"),
                  static_cast<qint64>(offer.totalChunks));
    object.insert(QStringLiteral("sha256"), QString::fromStdString(offer.sha256));
    object.insert(QStringLiteral("mime"), QString::fromStdString(offer.mime));
    object.insert(QStringLiteral("timestampUs"), static_cast<qint64>(offer.timestampUs));
    object.insert(QStringLiteral("primary"), offer.primary);
    return QJsonDocument(object).toJson(QJsonDocument::Compact);
}

bool decodeFrameOffer(const QByteArray& json, PlayerFrameOffer* out,
                      std::string* error)
{
    QJsonObject object;
    if (!parseFrameObject(json, kKindFrameOffer, &object, error) || !out) {
        return false;
    }
    out->guid = object.value(QStringLiteral("guid")).toString().toStdString();
    out->groupId = object.value(QStringLiteral("groupId")).toVariant().toUInt();
    out->roomId = object.value(QStringLiteral("roomId")).toVariant().toUInt();
    out->frameId = object.value(QStringLiteral("frameId")).toString().toStdString();
    out->width = object.value(QStringLiteral("width")).toInt();
    out->height = object.value(QStringLiteral("height")).toInt();
    out->size = object.value(QStringLiteral("size")).toVariant().toULongLong();
    out->totalChunks = object.value(QStringLiteral("totalChunks")).toVariant().toUInt();
    out->sha256 = object.value(QStringLiteral("sha256")).toString().toStdString();
    out->mime = object.value(QStringLiteral("mime")).toString("image/jpeg").toStdString();
    out->timestampUs = object.value(QStringLiteral("timestampUs")).toVariant().toLongLong();
    out->primary = object.value(QStringLiteral("primary")).toBool();
    if (out->guid.empty() || out->frameId.empty() || out->size == 0 ||
        out->totalChunks == 0) {
        if (error) *error = "incomplete frame offer";
        return false;
    }
    return true;
}

QByteArray encodeFrameChunk(const PlayerFrameChunk& chunk)
{
    QJsonObject object = baseFrameObject(kKindFrameChunk);
    object.insert(QStringLiteral("frameId"), QString::fromStdString(chunk.frameId));
    object.insert(QStringLiteral("guid"), QString::fromStdString(chunk.guid));
    object.insert(QStringLiteral("index"), static_cast<qint64>(chunk.index));
    object.insert(QStringLiteral("total"), static_cast<qint64>(chunk.total));
    object.insert(QStringLiteral("data"), QString::fromLatin1(chunk.data.toBase64()));
    return QJsonDocument(object).toJson(QJsonDocument::Compact);
}

bool decodeFrameChunk(const QByteArray& json, PlayerFrameChunk* out,
                      std::string* error)
{
    QJsonObject object;
    if (!parseFrameObject(json, kKindFrameChunk, &object, error) || !out) {
        return false;
    }
    out->frameId = object.value(QStringLiteral("frameId")).toString().toStdString();
    out->guid = object.value(QStringLiteral("guid")).toString().toStdString();
    out->index = object.value(QStringLiteral("index")).toVariant().toUInt();
    out->total = object.value(QStringLiteral("total")).toVariant().toUInt();
    out->data = QByteArray::fromBase64(
        object.value(QStringLiteral("data")).toString().toLatin1());
    if (out->frameId.empty() || out->total == 0 || out->data.isEmpty()) {
        if (error) *error = "incomplete frame chunk";
        return false;
    }
    return true;
}

} // namespace spgs::control
