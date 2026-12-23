#include "SharePanel/Intermediate/ExchangeHandler.h"

#include <utility>

#include <QByteArray>
#include <QJsonObject>

#include "SharePanel/Intermediate/CenterClient.h"
#include "SharePanel/Intermediate/IntermediateGroupProtocol.h"
#include "SharePanel/Group/GroupProtocol.h"
#include "SharePanel/Net/TcpControlChannel.h"

namespace sc::intermediate {

ExchangeHandler::ExchangeHandler(
    std::shared_ptr<IntermediateGroupProtocol> protocol,
    std::shared_ptr<ExchangeUplink> uplink,
    std::uint32_t groupId)
    : protocol_(std::move(protocol)),
      uplink_(std::move(uplink)),
      groupId_(groupId) {}

void ExchangeHandler::close() {
    if (uplink_) {
        uplink_->close();
    }
}

void ExchangeHandler::answer(std::uint64_t clientId,
                             std::uint64_t requestId,
                             const ExchangePublishResult& result,
                             const ExchangeResponseSink& sink) {
    if (!sink) {
        return;
    }
    QJsonObject value;
    value.insert(QStringLiteral("kind"),
                 QString::fromLatin1(kExchangePublishResponseKind));
    value.insert(QStringLiteral("requestId"), static_cast<qint64>(requestId));
    value.insert(QStringLiteral("ok"), result.ok);
    value.insert(QStringLiteral("error"), QString::fromStdString(result.error));
    value.insert(QStringLiteral("messageId"),
                 QString::fromStdString(result.messageId));
    value.insert(QStringLiteral("onlineTargets"),
                 static_cast<int>(result.onlineTargets));
    value.insert(QStringLiteral("delivered"),
                 static_cast<int>(result.delivered));
    if (!result.reason.empty()) {
        value.insert(QStringLiteral("reason"), QString::fromStdString(result.reason));
    }

    Bytes wire;
    if (!encodeGroupControl(value, &wire)) {
        return;
    }
    sink(clientId, wire);
}

bool ExchangeHandler::handle(std::uint64_t clientId,
                             const Bytes& request,
                             const ExchangeResponseSink& sink) {
    if (!isGroupControl(request)) {
        return false;
    }
    QJsonObject incoming;
    if (!decodeGroupControl(request, &incoming)) {
        return false;
    }
    if (incoming.value(QStringLiteral("kind")).toString() !=
        QLatin1String(kExchangePublishRequestKind)) {
        return false;
    }

    const auto requestId = static_cast<std::uint64_t>(
        incoming.value(QStringLiteral("requestId")).toVariant().toULongLong());

    auto reject = [clientId, requestId, &sink](const char* reason,
                                               const std::string& error) {
        ExchangePublishResult result;
        result.ok = false;
        result.reason = reason;
        result.error = error;
        answer(clientId, requestId, result, sink);
    };

    // The identity of the member comes from the session of the connection:
    // only the members that joined this intermediate server may use the
    // uplink, and the request itself is never trusted.
    IntermediateMember requester;
    if (!protocol_ ||
        !protocol_->registry().findByConnection(clientId, &requester)) {
        reject(kExchangeRejectInvalidRequest,
               "member session is not authenticated");
        return true;
    }

    if (!uplink_) {
        reject(kExchangeRejectNotConnected, "cross group uplink is disabled");
        return true;
    }

    ExchangePublishRequest publish;
    publish.exchangeId =
        incoming.value(QStringLiteral("exchange")).toString().toStdString();
    publish.payloadType =
        incoming.value(QStringLiteral("payloadType")).toString().toStdString();
    publish.selector =
        incoming.value(QStringLiteral("selector")).toString().toStdString();
    publish.sourceGroupId = groupId_;
    publish.targetGroupId = static_cast<std::uint32_t>(
        incoming.value(QStringLiteral("targetGroupId")).toVariant().toUInt());
    publish.requesterGuid = requester.guid;

    if (publish.targetGroupId == 0 || publish.targetGroupId == groupId_) {
        reject(kExchangeRejectInvalidRequest,
               "targetGroupId must be a different group");
        return true;
    }

    const QByteArray encoded =
        incoming.value(QStringLiteral("payload")).toString().toLatin1();
    // The size is estimated on the encoded payload so that an oversized
    // request is rejected before it is decoded.
    const std::size_t estimated = (encoded.size() / 4) * 3;
    if (estimated > uplink_->maxPayloadBytes()) {
        reject(kExchangeRejectPayloadTooLarge, "payload is too large");
        return true;
    }
    const auto decoded = QByteArray::fromBase64Encoding(
        encoded, QByteArray::Base64Encoding | QByteArray::AbortOnBase64DecodingErrors);
    if (decoded.decodingStatus != QByteArray::Base64DecodingStatus::Ok) {
        reject(kExchangeRejectInvalidRequest, "payload is not valid base64");
        return true;
    }
    publish.payload = qByteArrayToBytes(decoded.decoded);

    auto uplink = uplink_;
    uplink->publish(publish, [clientId, requestId, sink](
                                 const ExchangePublishResult& result) {
        answer(clientId, requestId, result, sink);
    });
    return true;
}

} // namespace sc::intermediate
