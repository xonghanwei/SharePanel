#pragma once

#include <cstdint>

#include "SharePanel/Core/Types.h"

namespace sc::codec {

/**
 * 音视频播放事件线格式，与灯光 ArtNetEventCodec 对称。
 * ModbusTcp 与 ModbusRtu 的帧头与校验不同，不能混用：
 * - ModbusTcp：6 字节 MBAP 帧头（截图固定头 00 00 00 00 00 00 或标准长度 0009）
 *   + 单元标识符 + PDU，共 15 字节，无 CRC；
 * - ModbusRtu：无 MBAP 帧头，单元标识符 + PDU + 2 字节 CRC16（低字节在前），共 11 字节。
 */
enum class AvCodecProtocol : std::uint8_t {
    Auto = 0,
    ModbusTcp = 1,
    ModbusRtu = 2,
    GenericHex = 3,
    PlayerCommandJson = 4
};

/**
 * 16 张 AV 卡片的起始地址（十六进制低字节 0x01..0x10），
 * 与 LightShowServer av_playback_plugin.cpp 的 address 1..16 一一对应：
 * 01 02 03 04 05 06 07 08 09 0A 0B 0C 0D 0E 0F 10。
 */
enum class AvCodecEvent : std::uint8_t {
    LoadFile = 1,
    Seek = 2,
    Play = 3,
    Pause = 4,
    PrevNext = 5,
    Mute = 6,
    Secondary = 7,
    FadeIn = 8,
    FadeOut = 9,
    Midi = 10,
    Timecode = 11,
    Fullscreen = 12,
    Snapshot = 13,
    Volume = 14,
    Speed = 15,
    ListMode = 16
};

struct AvCodecDecodedEvent {
    AvCodecProtocol protocol = AvCodecProtocol::Auto;
    int unitId = 0;       /* 从机地址（对应分组编号，不固定 01） */
    int event = 0;        /* 起始地址 1..16 */
    int value = 0;        /* 寄存器数据低位原始值 */
    int action = 0;       /* 加载文件为 fileId-1，其他为 value */
    const char *cardId = nullptr;   /* av.cmd.* */
    const char *apiName = nullptr;  /* 播放器动作名 */
};

struct AvCodecEncodeOptions {
    std::uint16_t transactionId = 0;
    std::uint8_t unitId = 1;        /* 从机地址：由上层按分组编号设置 */
    bool standardMbap = false;      /* TCP 帧头：false = 截图固定头 00 00 00 00 00 00，true = 标准 MBAP */
};

class AvEventCodec final {
public:
    void setEncodeOptions(const AvCodecEncodeOptions &options);
    const AvCodecEncodeOptions &encodeOptions() const;

    /** LightShowServer 编码：event=1..16，value=寄存器数据低位。 */
    sc::Result<sc::Bytes> encode(AvCodecProtocol protocol, int event, int value) const;

    /** 播放器解码：Auto 自动识别 Modbus TCP / RTU / GenericHex / player.command JSON。 */
    sc::Result<AvCodecDecodedEvent> decode(AvCodecProtocol protocol,
                                           const sc::Bytes &data) const;

    /** 编码为 SharePanel 数据负荷用的 player.command JSON（含设备地址与从机地址）。 */
    sc::Result<sc::Bytes> encodeCommand(const std::string &deviceAddress,
                                        int event, int value,
                                        std::uint64_t seq = 0,
                                        int unitId = -1) const;

    /** 解码 player.command / player.command.event JSON。 */
    sc::Result<AvCodecDecodedEvent> decodeCommand(const sc::Bytes &data) const;

private:
    AvCodecEncodeOptions options_;
};

const char *avCodecProtocolName(AvCodecProtocol protocol);
const char *avCodecEventName(int event);   /* 卡片中文名 */
const char *avCodecCardId(int event);      /* av.cmd.* */
const char *avCodecApiName(int event);     /* load_media / seek / ... */
int avCodecEventFromCardId(const std::string &cardId);
bool avCodecValueAllowed(int event, int value);

/**
 * 管理端分组 ID ↔ Modbus 卡片设备地址（1..255）转换。
 * 卡片设备地址字段只有 1 字节，默认按 groupIdBase=1000 映射：
 *   1001 -> 1、1002 -> 2、...、1255 -> 255；反向 1 -> 1001、2 -> 1002。
 * 超出 [base+1, base+255] 的分组 ID 回退到模 255 映射（可能冲突，
 * 这种场景应改用显式配置指定设备地址）。
 */
std::uint8_t avCodecUnitIdFromGroupId(std::uint32_t groupId,
                                      std::uint32_t groupIdBase = 1000);
std::uint32_t avCodecGroupIdFromUnitId(int unitId,
                                       std::uint32_t groupIdBase = 1000);

} // namespace sc::codec
