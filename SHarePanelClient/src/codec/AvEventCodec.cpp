#include "SharePanel/Codec/AvEventCodec.h"

#include <QJsonDocument>
#include <QJsonObject>

#include <cstring>
#include <string>

namespace sc::codec {
namespace {

struct AvCardInfo {
    const char *cardId;
    const char *apiName;
    const char *name;
};

const AvCardInfo kAvCards[] = {
    {"av.cmd.loadfile",   "load_media",       "加载文件"},
    {"av.cmd.seek",       "seek",             "SEEK"},
    {"av.cmd.play",       "play",             "播放开关"},
    {"av.cmd.pause",      "pause",            "暂停"},
    {"av.cmd.prevnext",   "prevnext",         "上/下一个"},
    {"av.cmd.mute",       "mute",             "静音开关"},
    {"av.cmd.secondary",  "secondary_output", "副屏开关"},
    {"av.cmd.fadein",     "fade_in",          "淡入开关"},
    {"av.cmd.fadeout",    "fade_out",         "淡出开关"},
    {"av.cmd.midi",       "midi",             "MIDI开关"},
    {"av.cmd.timecode",   "timecode",         "时间码开关"},
    {"av.cmd.fullscreen", "fullscreen",       "全屏开关"},
    {"av.cmd.snapshot",   "snapshot",         "快照"},
    {"av.cmd.volume",     "volume",           "音量"},
    {"av.cmd.speed",      "rate",             "变速"},
    {"av.cmd.listmode",   "list_mode",        "列表模式"},
};

const AvCardInfo *cardInfo(int event)
{
    if (event < 1 || event > 16) return nullptr;
    return &kAvCards[event - 1];
}

std::uint16_t modbusCrc16(const std::uint8_t *data, std::size_t length)
{
    std::uint16_t crc = 0xFFFF;
    for (std::size_t i = 0; i < length; ++i) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc & 1u) ? static_cast<std::uint16_t>((crc >> 1) ^ 0xA001u)
                             : static_cast<std::uint16_t>(crc >> 1);
        }
    }
    return crc;
}

bool looksLikeModbusTcp(const sc::Bytes &d)
{
    if (d.size() != 15) return false;
    const bool legacyHeader = d[0] == 0 && d[1] == 0 && d[2] == 0 &&
                              d[3] == 0 && d[4] == 0 && d[5] == 0;
    const bool standardMbap = d[2] == 0 && d[3] == 0 && d[4] == 0 && d[5] == 0x09;
    if (!legacyHeader && !standardMbap) return false;
    return d[7] == 0x10 && d[8] == 0x00 &&
           d[9] >= 1 && d[9] <= 16 &&
           d[10] == 0x00 && d[11] == 0x01 &&
           d[12] == 0x01 && d[13] == 0x00 &&
           avCodecValueAllowed(d[9], d[14]);
}

bool looksLikeModbusRtu(const sc::Bytes &d)
{
    if (d.size() != 11) return false;
    if (!(d[1] == 0x10 && d[2] == 0x00 &&
          d[3] >= 1 && d[3] <= 16 &&
          d[4] == 0x00 && d[5] == 0x01 &&
          d[6] == 0x01 && d[7] == 0x00 &&
          avCodecValueAllowed(d[3], d[8]))) return false;
    const std::uint16_t crc = modbusCrc16(d.data(), 9);
    return d[9] == static_cast<std::uint8_t>(crc & 0xFF) &&
           d[10] == static_cast<std::uint8_t>(crc >> 8);
}

bool looksLikeJson(const sc::Bytes &d)
{
    for (std::uint8_t b : d) {
        if (b == ' ' || b == '\t' || b == '\r' || b == '\n') continue;
        return b == '{';
    }
    return false;
}

int eventFromJsonCardId(const QJsonObject &obj, const QJsonObject &params)
{
    const std::string cardId = obj.value(QStringLiteral("cardId")).toString().toStdString();
    int event = avCodecEventFromCardId(cardId);
    if (event > 0) return event;
    const double raw = params.value(QStringLiteral("event")).toDouble(-1.0);
    if (raw >= 1 && raw <= 16 && raw == static_cast<int>(raw)) {
        return static_cast<int>(raw);
    }
    return 0;
}

int valueFromJson(const QJsonObject &params, int event)
{
    const QJsonValue raw = params.value(QStringLiteral("value"));
    if (!raw.isUndefined() && !raw.isNull()) {
        const double number = raw.toDouble(-1.0);
        if (number >= 0 && number <= 255 && number == static_cast<int>(number)) {
            return static_cast<int>(number);
        }
    }
    // 开关类卡片不带 value 时缺省为「开」。
    if (event >= 3 && event <= 13) return 1;
    return 0;
}

int unitIdFromJson(const QJsonObject &params)
{
    for (const char *key : {"unitId", "slave"}) {
        const QJsonValue raw = params.value(QString::fromLatin1(key));
        if (!raw.isUndefined() && !raw.isNull()) {
            const double number = raw.toDouble(-1.0);
            if (number >= 0 && number <= 255 && number == static_cast<int>(number)) {
                return static_cast<int>(number);
            }
        }
    }
    return 0;
}

} // namespace

std::uint8_t avCodecUnitIdFromGroupId(std::uint32_t groupId,
                                      std::uint32_t groupIdBase)
{
    if (groupId == 0) return 0;
    if (groupId > groupIdBase && groupId <= groupIdBase + 255u) {
        return static_cast<std::uint8_t>(groupId - groupIdBase);
    }
    return static_cast<std::uint8_t>((groupId - 1u) % 255u + 1u);
}

std::uint32_t avCodecGroupIdFromUnitId(int unitId,
                                       std::uint32_t groupIdBase)
{
    if (unitId < 1 || unitId > 255) return 0;
    return groupIdBase + static_cast<std::uint32_t>(unitId);
}

const char *avCodecProtocolName(AvCodecProtocol protocol)
{
    switch (protocol) {
    case AvCodecProtocol::Auto: return "Auto";
    case AvCodecProtocol::ModbusTcp: return "ModbusTcp";
    case AvCodecProtocol::ModbusRtu: return "ModbusRtu";
    case AvCodecProtocol::GenericHex: return "GenericHex";
    case AvCodecProtocol::PlayerCommandJson: return "PlayerCommandJson";
    }
    return "Unknown";
}

const char *avCodecEventName(int event)
{
    const AvCardInfo *info = cardInfo(event);
    return info ? info->name : nullptr;
}

const char *avCodecCardId(int event)
{
    const AvCardInfo *info = cardInfo(event);
    return info ? info->cardId : nullptr;
}

const char *avCodecApiName(int event)
{
    const AvCardInfo *info = cardInfo(event);
    return info ? info->apiName : nullptr;
}

int avCodecEventFromCardId(const std::string &cardId)
{
    for (int event = 1; event <= 16; ++event) {
        if (cardId == kAvCards[event - 1].cardId) return event;
    }
    return 0;
}

bool avCodecValueAllowed(int event, int value)
{
    if (!cardInfo(event) || value < 0 || value > 255) return false;
    if (event >= 3 && event <= 13) return value == 0 || value == 1;  // 开关类
    if (event == 14) return value >= 0 && value <= 99;               // 音量 0~99
    if (event == 15) return value >= 5 && value <= 30;               // 倍速 ×10
    if (event == 16) return value >= 0 && value <= 3;                // 列表模式 0~3
    return true;                                                     // 加载文件 / SEEK
}

void AvEventCodec::setEncodeOptions(const AvCodecEncodeOptions &options)
{
    options_ = options;
}

const AvCodecEncodeOptions &AvEventCodec::encodeOptions() const
{
    return options_;
}

sc::Result<sc::Bytes> AvEventCodec::encode(AvCodecProtocol protocol,
                                           int event, int value) const
{
    sc::Result<sc::Bytes> result;
    if (!avCodecValueAllowed(event, value)) {
        result.error = ErrorCode::InvalidArgument;
        return result;
    }

    const auto byte = [](int v) { return static_cast<std::uint8_t>(v & 0xFF); };

    if (protocol == AvCodecProtocol::ModbusTcp || protocol == AvCodecProtocol::Auto) {
        sc::Bytes frame(15, 0);
        frame[0] = byte(options_.transactionId >> 8);
        frame[1] = byte(options_.transactionId);
        frame[5] = options_.standardMbap ? 0x09 : 0x00;
        frame[6] = options_.unitId;
        frame[7] = 0x10;
        frame[8] = 0x00;
        frame[9] = byte(event);
        frame[10] = 0x00;
        frame[11] = 0x01;
        frame[12] = 0x01;
        frame[13] = 0x00;
        frame[14] = byte(value);
        result.error = ErrorCode::Ok;
        result.value = std::move(frame);
        return result;
    }

    if (protocol == AvCodecProtocol::ModbusRtu) {
        sc::Bytes frame(11, 0);
        frame[0] = options_.unitId;
        frame[1] = 0x10;
        frame[2] = 0x00;
        frame[3] = byte(event);
        frame[4] = 0x00;
        frame[5] = 0x01;
        frame[6] = 0x01;
        frame[7] = 0x00;
        frame[8] = byte(value);
        const std::uint16_t crc = modbusCrc16(frame.data(), 9);
        frame[9] = byte(crc);
        frame[10] = byte(crc >> 8);
        result.error = ErrorCode::Ok;
        result.value = std::move(frame);
        return result;
    }

    if (protocol == AvCodecProtocol::GenericHex) {
        result.error = ErrorCode::Ok;
        result.value = sc::Bytes{byte(event), byte(value)};
        return result;
    }

    result.error = ErrorCode::Unsupported;
    return result;
}

sc::Result<sc::Bytes> AvEventCodec::encodeCommand(const std::string &deviceAddress,
                                                  int event, int value,
                                                  std::uint64_t seq,
                                                  int unitId) const
{
    sc::Result<sc::Bytes> result;
    const AvCardInfo *info = cardInfo(event);
    if (!info || deviceAddress.empty() || !avCodecValueAllowed(event, value) ||
        unitId < -1 || unitId > 255) {
        result.error = ErrorCode::InvalidArgument;
        return result;
    }

    const auto slash = deviceAddress.find('/');
    std::uint32_t groupId = 0;
    if (slash != std::string::npos && slash > 0) {
        try {
            const unsigned long parsed = std::stoul(deviceAddress.substr(0, slash));
            groupId = static_cast<std::uint32_t>(parsed);
        } catch (...) {
            result.error = ErrorCode::InvalidArgument;
            return result;
        }
    }

    QJsonObject params;
    params.insert(QStringLiteral("event"), event);
    params.insert(QStringLiteral("value"), value);
    // 保留寄存器原始值供 decodeCommand 解码，同时补齐播放器动作所需语义参数。
    if (event == 1) {
        params.insert(QStringLiteral("materialId"),
                      QStringLiteral("av-material-%1").arg(value));
    } else if (event == 2) {
        params.insert(QStringLiteral("positionUs"), static_cast<qint64>(value));
    } else if (event == 15) {
        params.insert(QStringLiteral("rate"), value / 10.0);
    }
    const int resolvedUnit = unitId >= 0 ? unitId : static_cast<int>(options_.unitId);
    params.insert(QStringLiteral("unitId"), resolvedUnit);
    params.insert(QStringLiteral("slave"), resolvedUnit);

    QJsonObject obj;
    obj.insert(QStringLiteral("kind"), QStringLiteral("player.command"));
    obj.insert(QStringLiteral("schemaVersion"), 1);
    obj.insert(QStringLiteral("seq"), static_cast<qint64>(seq));
    obj.insert(QStringLiteral("deviceAddress"),
               QString::fromStdString(deviceAddress));
    obj.insert(QStringLiteral("groupId"), static_cast<qint64>(groupId));
    obj.insert(QStringLiteral("cardId"), QString::fromLatin1(info->cardId));
    obj.insert(QStringLiteral("action"), QString::fromLatin1(info->apiName));
    obj.insert(QStringLiteral("scope"), QStringLiteral("all"));
    obj.insert(QStringLiteral("params"), params);
    obj.insert(QStringLiteral("issuedAtUs"), 0);

    const QByteArray json = QJsonDocument(obj).toJson(QJsonDocument::Compact);
    result.error = ErrorCode::Ok;
    result.value = sc::Bytes(json.constBegin(), json.constEnd());
    return result;
}

sc::Result<AvCodecDecodedEvent> AvEventCodec::decode(AvCodecProtocol protocol,
                                                     const sc::Bytes &data) const
{
    sc::Result<AvCodecDecodedEvent> result;
    if (data.empty()) {
        result.error = ErrorCode::InvalidArgument;
        return result;
    }

    const bool tcp = looksLikeModbusTcp(data);
    const bool rtu = looksLikeModbusRtu(data);
    const bool json = looksLikeJson(data);

    AvCodecProtocol actual = protocol;
    if (actual == AvCodecProtocol::Auto) {
        if (json) actual = AvCodecProtocol::PlayerCommandJson;
        else if (rtu) actual = AvCodecProtocol::ModbusRtu;
        else if (tcp) actual = AvCodecProtocol::ModbusTcp;
        else if (data.size() == 2 && data[0] >= 1 && data[0] <= 16 &&
                 avCodecValueAllowed(data[0], data[1])) {
            actual = AvCodecProtocol::GenericHex;
        } else {
            result.error = ErrorCode::InvalidPayload;
            return result;
        }
    }

    AvCodecDecodedEvent event;
    event.protocol = actual;
    if (actual == AvCodecProtocol::ModbusTcp) {
        if (!tcp) { result.error = ErrorCode::InvalidPayload; return result; }
        event.unitId = data[6];
        event.event = data[9];
        event.value = data[14];
    } else if (actual == AvCodecProtocol::ModbusRtu) {
        if (!rtu) { result.error = ErrorCode::CrcFailed; return result; }
        event.unitId = data[0];
        event.event = data[3];
        event.value = data[8];
    } else if (actual == AvCodecProtocol::GenericHex) {
        if (data.size() != 2 || !avCodecValueAllowed(data[0], data[1])) {
            result.error = ErrorCode::InvalidPayload;
            return result;
        }
        event.event = data[0];
        event.value = data[1];
    } else if (actual == AvCodecProtocol::PlayerCommandJson) {
        return decodeCommand(data);
    } else {
        result.error = ErrorCode::Unsupported;
        return result;
    }

    const AvCardInfo *info = cardInfo(event.event);
    event.cardId = info->cardId;
    event.apiName = info->apiName;
    event.action = event.event == 1 && event.value >= 1 ? event.value - 1 : event.value;
    result.error = ErrorCode::Ok;
    result.value = event;
    return result;
}

sc::Result<AvCodecDecodedEvent> AvEventCodec::decodeCommand(const sc::Bytes &data) const
{
    sc::Result<AvCodecDecodedEvent> result;
    if (data.empty()) {
        result.error = ErrorCode::InvalidArgument;
        return result;
    }
    QJsonParseError parseError{};
    const QByteArray json(reinterpret_cast<const char *>(data.data()),
                          static_cast<int>(data.size()));
    const QJsonDocument doc = QJsonDocument::fromJson(json, &parseError);
    if (parseError.error != QJsonParseError::NoError || !doc.isObject()) {
        result.error = ErrorCode::InvalidPayload;
        return result;
    }
    const QJsonObject obj = doc.object();
    const QString kind = obj.value(QStringLiteral("kind")).toString();
    if (kind != QStringLiteral("player.command") &&
        kind != QStringLiteral("player.command.event")) {
        result.error = ErrorCode::InvalidPayload;
        return result;
    }
    const QJsonObject params = obj.value(QStringLiteral("params")).toObject();
    const int event = eventFromJsonCardId(obj, params);
    const int value = valueFromJson(params, event);
    if (!avCodecValueAllowed(event, value)) {
        result.error = ErrorCode::InvalidPayload;
        return result;
    }

    const AvCardInfo *info = cardInfo(event);
    AvCodecDecodedEvent decoded;
    decoded.protocol = AvCodecProtocol::PlayerCommandJson;
    decoded.unitId = unitIdFromJson(params);
    decoded.event = event;
    decoded.value = value;
    decoded.cardId = info->cardId;
    decoded.apiName = info->apiName;
    decoded.action = event == 1 && value >= 1 ? value - 1 : value;
    result.error = ErrorCode::Ok;
    result.value = decoded;
    return result;
}

} // namespace sc::codec
