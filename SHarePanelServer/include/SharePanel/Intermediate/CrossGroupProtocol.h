#pragma once

#include <cstdint>
#include <string>

#include <QByteArray>
#include <QJsonObject>

#include "SharePanel/Core/Types.h"
#include "SharePanel/Group/GroupProtocol.h"
#include "SharePanel/Net/TcpControlChannel.h"

namespace sc::intermediate {

// Cross group forwarding performed entirely by the servers: the client sends
// an ordinary intra group message and never needs to know any group id.
//
//   source group server -> upper server : group.cross.forward.req
//   upper server -> source group server : group.cross.forward.resp
//   upper server -> target group server : group.cross.deliver
inline constexpr const char* kCrossForwardRequestKind =
    "group.cross.forward.req";
inline constexpr const char* kCrossForwardResponseKind =
    "group.cross.forward.resp";
inline constexpr const char* kCrossDeliverKind = "group.cross.deliver";

// Envelope that carries the original client frame plus the group metadata
// needed for routing. `targetGroupId == 0` means "unknown" - the source
// group server only knows its own group, the upper server resolves the
// target group from the database.
struct CrossGroupEnvelope {
    std::uint64_t requestId = 0;
    std::string messageId;
    std::uint32_t sourceGroupId = 0;
    std::uint32_t targetGroupId = 0;
    std::string senderGuid;
    std::string senderName;
    std::string senderAlias;
    std::string targetGuid;
    // Kind of the original frame: group.send.req or group.data.req.
    std::string messageKind;
    // The complete original client frame (group control or group data).
    Bytes originalFrame;
};

inline QJsonObject encodeCrossGroupEnvelope(const CrossGroupEnvelope& value) {
    QJsonObject out;
    out.insert(QStringLiteral("requestId"), static_cast<qint64>(value.requestId));
    out.insert(QStringLiteral("messageId"),
               QString::fromStdString(value.messageId));
    out.insert(QStringLiteral("sourceGroupId"),
               static_cast<int>(value.sourceGroupId));
    out.insert(QStringLiteral("targetGroupId"),
               static_cast<int>(value.targetGroupId));
    out.insert(QStringLiteral("senderGuid"),
               QString::fromStdString(value.senderGuid));
    out.insert(QStringLiteral("senderName"),
               QString::fromStdString(value.senderName));
    out.insert(QStringLiteral("senderAlias"),
               QString::fromStdString(value.senderAlias));
    out.insert(QStringLiteral("targetGuid"),
               QString::fromStdString(value.targetGuid));
    out.insert(QStringLiteral("messageKind"),
               QString::fromStdString(value.messageKind));
    out.insert(QStringLiteral("payload"),
               QString::fromLatin1(bytesToQByteArray(value.originalFrame).toBase64()));
    return out;
}

inline bool decodeCrossGroupEnvelope(const QJsonObject& value,
                                     CrossGroupEnvelope* out) {
    if (!out) {
        return false;
    }
    CrossGroupEnvelope result;
    result.requestId = static_cast<std::uint64_t>(
        value.value(QStringLiteral("requestId")).toVariant().toULongLong());
    result.messageId =
        value.value(QStringLiteral("messageId")).toString().toStdString();
    result.sourceGroupId = static_cast<std::uint32_t>(
        value.value(QStringLiteral("sourceGroupId")).toVariant().toUInt());
    result.targetGroupId = static_cast<std::uint32_t>(
        value.value(QStringLiteral("targetGroupId")).toVariant().toUInt());
    result.senderGuid =
        value.value(QStringLiteral("senderGuid")).toString().toStdString();
    result.senderName =
        value.value(QStringLiteral("senderName")).toString().toStdString();
    result.senderAlias =
        value.value(QStringLiteral("senderAlias")).toString().toStdString();
    result.targetGuid =
        value.value(QStringLiteral("targetGuid")).toString().toStdString();
    result.messageKind =
        value.value(QStringLiteral("messageKind")).toString().toStdString();

    const QByteArray encoded =
        value.value(QStringLiteral("payload")).toString().toLatin1();
    const auto decoded = QByteArray::fromBase64Encoding(
        encoded, QByteArray::Base64Encoding |
                     QByteArray::AbortOnBase64DecodingErrors);
    if (decoded.decodingStatus != QByteArray::Base64DecodingStatus::Ok) {
        return false;
    }
    result.originalFrame = qByteArrayToBytes(decoded.decoded);
    if (result.targetGuid.empty() || result.originalFrame.empty()) {
        return false;
    }
    *out = std::move(result);
    return true;
}

inline bool encodeCrossForward(const CrossGroupEnvelope& value, Bytes* out) {
    if (!out) {
        return false;
    }
    QJsonObject frame = encodeCrossGroupEnvelope(value);
    frame.insert(QStringLiteral("kind"),
                 QString::fromLatin1(kCrossForwardRequestKind));
    return encodeGroupControl(frame, out);
}

inline bool decodeCrossForward(const Bytes& wire, CrossGroupEnvelope* out) {
    if (!isGroupControl(wire)) {
        return false;
    }
    QJsonObject value;
    if (!decodeGroupControl(wire, &value) ||
        value.value(QStringLiteral("kind")).toString() !=
            QLatin1String(kCrossForwardRequestKind)) {
        return false;
    }
    return decodeCrossGroupEnvelope(value, out);
}

inline bool encodeCrossDeliver(const CrossGroupEnvelope& value, Bytes* out) {
    if (!out) {
        return false;
    }
    QJsonObject frame = encodeCrossGroupEnvelope(value);
    frame.insert(QStringLiteral("kind"),
                 QString::fromLatin1(kCrossDeliverKind));
    return encodeGroupControl(frame, out);
}

inline bool decodeCrossDeliver(const Bytes& wire, CrossGroupEnvelope* out) {
    if (!isGroupControl(wire)) {
        return false;
    }
    QJsonObject value;
    if (!decodeGroupControl(wire, &value) ||
        value.value(QStringLiteral("kind")).toString() !=
            QLatin1String(kCrossDeliverKind)) {
        return false;
    }
    return decodeCrossGroupEnvelope(value, out);
}

} // namespace sc::intermediate
