#pragma once

#include <QByteArray>

#include <string>

#include "SharePanel/Core/Types.h"
#include "control/PlayerCommandModel.h"

namespace spgs::control {

// Unified JSON model codec on top of SharePanel BusinessPayload(PayloadEncoding::Json).
// All player control messages share one model format and one wire envelope.
class PlayerCommandCodec final {
public:
    static sc::Bytes wrapJson(const QByteArray& json, std::string* error = nullptr);
    static bool unwrapJson(const sc::Bytes& wire,
                           QByteArray* json,
                           std::string* error = nullptr);

    static QByteArray encodeRequest(const PlayerCommand& command);
    static bool decodeRequest(const sc::Bytes& wire,
                              PlayerCommand* out,
                              std::string* error = nullptr);

    static QByteArray encodeEvent(const PlayerCommandEvent& event);
    static bool decodeEvent(const sc::Bytes& wire,
                            PlayerCommandEvent* out,
                            std::string* error = nullptr);

    static QByteArray encodeAck(const PlayerCommandAck& ack);
    static bool decodeAck(const sc::Bytes& wire,
                          PlayerCommandAck* out,
                          std::string* error = nullptr);

    static QByteArray encodeGroupAck(const GroupCommandAck& ack);
    static bool decodeGroupAck(const QByteArray& json,
                               GroupCommandAck* out,
                               std::string* error = nullptr);
};

} // namespace spgs::control
