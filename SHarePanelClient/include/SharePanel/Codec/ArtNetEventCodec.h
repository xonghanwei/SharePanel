#pragma once

#include <cstdint>

#include "SharePanel/Core/Types.h"

namespace sc::codec {

enum class ArtNetCodecProtocol : std::uint8_t {
    Auto = 0,
    ModbusEvent = 1,
    GenericHex = 2,
    ArtNet = 3,
    GenericApiHex = 4,
    ModbusTcp = 5,
    ModbusRtu = 6
};

enum class ArtNetCodecEvent : std::uint8_t {
    LoadFile = 1,
    Seek = 2,
    Play = 3,
    Pause = 4,
    NextPrev = 5,
    Midi = 6,
    Timecode = 7,
    Blackout = 8
};

struct ArtNetCodecDecodedEvent {
    ArtNetCodecProtocol protocol = ArtNetCodecProtocol::Auto;
    int event = 0;      /* API 编号 1..94, 或旧通用帧事件码 1..8 */
    int value = 0;      /* 原始 1 字节值 */
    int action = 0;     /* 加载文件为 fileId-1, 其他为 value */
};

struct ArtNetCodecEncodeOptions {
    std::uint16_t transactionId = 0;
    std::uint8_t unitId = 1;
};

class ArtNetEventCodec final {
public:
    void setEncodeOptions(const ArtNetCodecEncodeOptions& options);
    const ArtNetCodecEncodeOptions& encodeOptions() const;

    sc::Result<sc::Bytes> encode(ArtNetCodecProtocol protocol, int event, int value) const;
    sc::Result<ArtNetCodecDecodedEvent> decode(ArtNetCodecProtocol protocol,
                                               const sc::Bytes& data) const;

private:
    ArtNetCodecEncodeOptions options_;
};

const char* artNetCodecProtocolName(ArtNetCodecProtocol protocol);

} // namespace sc::codec
