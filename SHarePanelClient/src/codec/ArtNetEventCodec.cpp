#include "SharePanel/Codec/ArtNetEventCodec.h"

#include <array>
#include <cstring>
#include <string>

namespace sc::codec {
namespace {

const std::array<const char*, 95> kArtNetApiNames = {{
    nullptr,
    "ans_version", "ans_qt_version", "ans_create", "ans_destroy", "ans_last_error",
    "ans_set_error_callback", "ans_set_message_callback", "ans_add_artnet_target",
    "ans_add_dmx512_target", "ans_add_dmx512_target_ex", "ans_clear_targets",
    "ans_start_outputs", "ans_stop_outputs", "ans_send_dmx", "ans_packets_sent",
    "ans_dmx_port_status", "ans_set_dmx_degrade", "ans_dmx_output_mode",
    "ans_set_dmx_backup_port", "ans_dmx_backup_port", "ans_dmx_degraded_universes",
    "ans_open_recording", "ans_set_timecode", "ans_advance_timecode", "ans_blackout",
    "ans_set_timecode_smpte", "ans_reset_playback", "ans_set_playback_paused",
    "ans_current_frame", "ans_total_frames", "ans_frames_sent", "ans_play",
    "ans_pause", "ans_stop", "ans_seek_frame", "ans_seek_us", "ans_transport_state",
    "ans_transport_position_us", "ans_player_event", "ans_input_timecode",
    "ans_input_timecode_smpte", "ans_input_file_index", "ans_input_file_name",
    "ans_playlist_clear", "ans_playlist_add", "ans_playlist_count",
    "ans_playlist_current", "ans_playlist_select", "ans_playlist_next",
    "ans_playlist_prev", "ans_playlist_insert", "ans_playlist_remove",
    "ans_playlist_remove_name", "ans_playlist_path", "ans_playlist_find",
    "ans_playlist_select_name", "ans_playlist_add_pair", "ans_playlist_add_spec",
    "ans_playlist_insert_pair", "ans_playlist_set_material", "ans_playlist_material",
    "ans_material_map_save", "ans_material_map_load", "ans_bind_trigger",
    "ans_clear_triggers", "ans_trigger_count", "ans_trigger_at",
    "ans_deliver_trigger", "ans_deliver_trigger_name", "ans_start_trigger_listener",
    "ans_stop_trigger_listener", "ans_playback_universes",
    "ans_set_playback_universe_filter", "ans_clear_playback_universe_filter",
    "ans_has_capability", "ans_set_timecode_offset", "ans_set_timecode_string",
    "ans_set_timecode_frame", "ans_playback_state", "ans_playback_info",
    "ans_read_frames", "ans_find_frame_by_timecode", "ans_read_frames_at_timecode",
    "ans_start_timecode_listener", "ans_stop_timecode_listener",
    "ans_submit_timecode_frame", "ans_start_recording", "ans_record_frame",
    "ans_stop_recording", "ans_recorded_frames", "ans_start_recording_ex",
    "ans_record_packet", "ans_selftest", "ans_selftest_result"
}};

bool isSeekApi(int apiIndex) {
    return apiIndex == 35 || apiIndex == 36;
}

bool isLoadFileApi(int apiIndex) {
    return apiIndex == 42 || apiIndex == 48;
}

bool valueAllowed(int apiIndex, int value) {
    if (isSeekApi(apiIndex)) return value >= 0 && value <= 100;
    if (isLoadFileApi(apiIndex)) return value >= 1 && value <= 255;
    return value == 1;
}

std::uint16_t modbusCrc16(const std::uint8_t* data, std::size_t length) {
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

int hexNibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool decodeHexText(const sc::Bytes& input, std::string* out) {
    std::string text;
    for (std::uint8_t byte : input) {
        const char c = static_cast<char>(byte);
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
        text.push_back(c);
    }
    while (text.size() >= 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X'))
        text.erase(0, 2);
    if (text.empty() || text.size() % 2 != 0) return false;

    out->clear();
    for (std::size_t i = 0; i < text.size(); i += 2) {
        const int hi = hexNibble(text[i]);
        const int lo = hexNibble(text[i + 1]);
        if (hi < 0 || lo < 0) return false;
        out->push_back(static_cast<char>((hi << 4) | lo));
    }
    return true;
}

int apiIndexFromName(const std::string& name) {
    for (int i = 1; i <= 94; ++i) {
        if (name == kArtNetApiNames[i]) return i;
    }
    return -1;
}

int apiIndexFromGenericHex(const sc::Bytes& data) {
    if (data.empty()) return -1;
    std::string raw(reinterpret_cast<const char*>(data.data()), data.size());
    const int direct = apiIndexFromName(raw);
    if (direct > 0) return direct;

    std::string decoded;
    if (!decodeHexText(data, &decoded)) return -1;
    return apiIndexFromName(decoded);
}

bool looksLikeModbusTcp(const sc::Bytes& d) {
    if (d.size() < 15) return false;

    const bool standardMbap = d[2] == 0x00 && d[3] == 0x00 &&
                              d[4] == 0x00 && d[5] == 0x09;
    bool legacyHeader = true;
    for (std::size_t i = 0; i < 6; ++i) {
        if (d[i] != 0x00) { legacyHeader = false; break; }
    }
    if (!standardMbap && !legacyHeader) return false;

    return d[7] == 0x10 && d[8] == 0x02 &&
           d[9] >= 1 && d[9] <= 94 &&
           d[10] == 0x00 && d[11] == 0x01 &&
           (d[12] == 0x01 || d[12] == 0x02) &&
           d[13] == 0x00 && valueAllowed(d[9], d[14]);
}

bool looksLikeModbusRtu(const sc::Bytes& d) {
    if (d.size() < 11) return false;
    if (!(d[0] == 0x01 && d[1] == 0x10 && d[2] == 0x02 &&
          d[3] >= 1 && d[3] <= 94 &&
          d[4] == 0x00 && d[5] == 0x01 &&
          (d[6] == 0x01 || d[6] == 0x02) &&
          d[7] == 0x00 && valueAllowed(d[3], d[8]))) return false;

    const std::uint16_t crc = modbusCrc16(d.data(), 9);
    return d[9] == static_cast<std::uint8_t>(crc & 0xFF) &&
           d[10] == static_cast<std::uint8_t>(crc >> 8);
}

bool looksLikeArtNetApi(const sc::Bytes& d) {
    return d.size() >= 3 && d[1] >= 1 && d[1] <= 94 && d[2] == 127;
}

} // namespace

const char* artNetCodecProtocolName(ArtNetCodecProtocol protocol) {
    switch (protocol) {
    case ArtNetCodecProtocol::Auto: return "Auto";
    case ArtNetCodecProtocol::ModbusEvent: return "ModbusEvent";
    case ArtNetCodecProtocol::GenericHex: return "GenericHex";
    case ArtNetCodecProtocol::ArtNet: return "ArtNet";
    case ArtNetCodecProtocol::GenericApiHex: return "GenericApiHex";
    case ArtNetCodecProtocol::ModbusTcp: return "ModbusTcp";
    case ArtNetCodecProtocol::ModbusRtu: return "ModbusRtu";
    }
    return "Unknown";
}

void ArtNetEventCodec::setEncodeOptions(const ArtNetCodecEncodeOptions& options) {
    options_ = options;
}

const ArtNetCodecEncodeOptions& ArtNetEventCodec::encodeOptions() const {
    return options_;
}

sc::Result<sc::Bytes> ArtNetEventCodec::encode(ArtNetCodecProtocol protocol,
                                               int event, int value) const {
    sc::Result<sc::Bytes> result;
    const bool modbusRequest =
        protocol == ArtNetCodecProtocol::Auto ||
        protocol == ArtNetCodecProtocol::ModbusEvent ||
        protocol == ArtNetCodecProtocol::ModbusTcp ||
        protocol == ArtNetCodecProtocol::ModbusRtu;

    if (modbusRequest) {
        if (event < 1 || event > 94) {
            result.error = ErrorCode::InvalidArgument;
            return result;
        }
        if (!valueAllowed(event, value)) {
            result.error = ErrorCode::InvalidArgument;
            return result;
        }

        if (protocol == ArtNetCodecProtocol::ModbusRtu) {
            sc::Bytes frame(11, 0);
            frame[0] = 0x01;
            frame[1] = 0x10;
            frame[2] = 0x02;
            frame[3] = static_cast<std::uint8_t>(event);
            frame[4] = 0x00;
            frame[5] = 0x01;
            frame[6] = 0x02;
            frame[7] = 0x00;
            frame[8] = static_cast<std::uint8_t>(value);
            const std::uint16_t crc = modbusCrc16(frame.data(), 9);
            frame[9] = static_cast<std::uint8_t>(crc & 0xFF);
            frame[10] = static_cast<std::uint8_t>(crc >> 8);
            result.error = ErrorCode::Ok;
            result.value = std::move(frame);
            return result;
        }

        sc::Bytes frame(15, 0);
        frame[0] = static_cast<std::uint8_t>((options_.transactionId >> 8) & 0xFF);
        frame[1] = static_cast<std::uint8_t>(options_.transactionId & 0xFF);
        frame[2] = 0x00;
        frame[3] = 0x00;
        frame[4] = 0x00;
        frame[5] = 0x09;
        frame[6] = options_.unitId;
        frame[7] = 0x10;
        frame[8] = 0x02;
        frame[9] = static_cast<std::uint8_t>(event);
        frame[10] = 0x00;
        frame[11] = 0x01;
        frame[12] = 0x02;
        frame[13] = 0x00;
        frame[14] = static_cast<std::uint8_t>(value);
        result.error = ErrorCode::Ok;
        result.value = std::move(frame);
        return result;
    }

    if (protocol == ArtNetCodecProtocol::GenericApiHex) {
        if (event < 1 || event > 94) {
            result.error = ErrorCode::InvalidArgument;
            return result;
        }
        const std::string name = kArtNetApiNames[event] ? kArtNetApiNames[event] : "";
        sc::Bytes hex;
        hex.reserve(name.size() * 2);
        for (unsigned char c : name) {
            const char* digits = "0123456789abcdef";
            hex.push_back(static_cast<std::uint8_t>(digits[c >> 4]));
            hex.push_back(static_cast<std::uint8_t>(digits[c & 0x0F]));
        }
        result.error = ErrorCode::Ok;
        result.value = std::move(hex);
        return result;
    }

    if (protocol == ArtNetCodecProtocol::ArtNet) {
        if (event < 1 || event > 94 || value != 127) {
            result.error = ErrorCode::InvalidArgument;
            return result;
        }
        result.error = ErrorCode::Ok;
        result.value = sc::Bytes{0x00, static_cast<std::uint8_t>(event), 0x7F};
        return result;
    }

    if (protocol == ArtNetCodecProtocol::GenericHex) {
        const int eventCode = static_cast<int>(ArtNetCodecEvent::LoadFile);
        const int blackout = static_cast<int>(ArtNetCodecEvent::Blackout);
        if (event < eventCode || event > blackout || value < 0 || value > 255) {
            result.error = ErrorCode::InvalidArgument;
            return result;
        }
        result.error = ErrorCode::Ok;
        result.value = sc::Bytes{static_cast<std::uint8_t>(event), static_cast<std::uint8_t>(value)};
        return result;
    }

    result.error = ErrorCode::Unsupported;
    return result;
}

sc::Result<ArtNetCodecDecodedEvent> ArtNetEventCodec::decode(ArtNetCodecProtocol protocol,
                                                             const sc::Bytes& data) const {
    sc::Result<ArtNetCodecDecodedEvent> result;
    if (data.empty()) {
        result.error = ErrorCode::InvalidArgument;
        return result;
    }

    const bool tcp = looksLikeModbusTcp(data);
    const bool rtu = looksLikeModbusRtu(data);
    const int apiChannel = apiIndexFromGenericHex(data);

    ArtNetCodecProtocol actual = protocol;
    if (actual == ArtNetCodecProtocol::Auto) {
        if (rtu) actual = ArtNetCodecProtocol::ModbusRtu;
        else if (tcp) actual = ArtNetCodecProtocol::ModbusTcp;
        else if (apiChannel > 0) actual = ArtNetCodecProtocol::GenericApiHex;
        else if (data.size() == 2) actual = ArtNetCodecProtocol::GenericHex;
        else if (looksLikeArtNetApi(data)) actual = ArtNetCodecProtocol::ArtNet;
        else {
            result.error = ErrorCode::InvalidPayload;
            return result;
        }
    } else if (actual == ArtNetCodecProtocol::ModbusEvent) {
        if (rtu) actual = ArtNetCodecProtocol::ModbusRtu;
        else if (tcp) actual = ArtNetCodecProtocol::ModbusTcp;
        else {
            result.error = ErrorCode::InvalidPayload;
            return result;
        }
    } else if (actual == ArtNetCodecProtocol::GenericHex && apiChannel > 0) {
        actual = ArtNetCodecProtocol::GenericApiHex;
    }

    ArtNetCodecDecodedEvent event;
    event.protocol = actual;

    if (actual == ArtNetCodecProtocol::ModbusTcp) {
        if (!tcp) { result.error = ErrorCode::InvalidPayload; return result; }
        event.event = data[9];
        event.value = data[14];
    } else if (actual == ArtNetCodecProtocol::ModbusRtu) {
        if (!rtu) { result.error = ErrorCode::CrcFailed; return result; }
        event.event = data[3];
        event.value = data[8];
    } else if (actual == ArtNetCodecProtocol::GenericApiHex) {
        if (apiChannel <= 0) { result.error = ErrorCode::InvalidPayload; return result; }
        event.event = apiChannel;
        event.value = 127;
    } else if (actual == ArtNetCodecProtocol::GenericHex) {
        if (data.size() < 2) { result.error = ErrorCode::InvalidArgument; return result; }
        event.event = data[0];
        event.value = data[1];
    } else if (actual == ArtNetCodecProtocol::ArtNet) {
        if (!looksLikeArtNetApi(data)) { result.error = ErrorCode::InvalidPayload; return result; }
        event.event = data[1];
        event.value = data[2];
    } else {
        result.error = ErrorCode::Unsupported;
        return result;
    }

    event.action = isLoadFileApi(event.event) && event.value >= 1
        ? event.value - 1
        : event.value;

    result.error = ErrorCode::Ok;
    result.value = event;
    return result;
}

} // namespace sc::codec
