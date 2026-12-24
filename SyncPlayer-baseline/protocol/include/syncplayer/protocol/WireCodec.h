#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "syncplayer/protocol/WireTypes.h"

namespace syncplayer::protocol {

enum class WireError {
    Ok,
    NeedMoreData,
    BadMagic,
    UnsupportedMajor,
    UnknownMessageType,
    FrameTooLarge,
    Truncated,
    TrailingBytes,
    InvalidField,
    InvalidUtf8,
    InvalidLength,
    PayloadTooLarge,
    InvalidExtension,
};

struct WireStatus {
    WireError code = WireError::Ok;
    std::string detail;

    bool ok() const noexcept { return code == WireError::Ok; }
    bool needMoreData() const noexcept { return code == WireError::NeedMoreData; }
};

struct ByteView {
    const std::uint8_t* data = nullptr;
    std::size_t size = 0;

    ByteView() = default;
    ByteView(const std::uint8_t* bytes, std::size_t length)
        : data(bytes)
        , size(length)
    {
    }
    explicit ByteView(const std::vector<std::uint8_t>& bytes)
        : data(bytes.data())
        , size(bytes.size())
    {
    }
    explicit ByteView(std::string_view text)
        : data(reinterpret_cast<const std::uint8_t*>(text.data()))
        , size(text.size())
    {
    }
};

// 判断类型值是否属于 v1 已定义的消息族。
bool isKnownMessageType(std::uint16_t raw) noexcept;

class PayloadWriter {
public:
    void writeU8(std::uint8_t value);
    void writeU16(std::uint16_t value);
    void writeU32(std::uint32_t value);
    void writeU64(std::uint64_t value);
    void writeBool(bool value);
    void writeString(std::string_view value);
    void writeBytes(const std::vector<std::uint8_t>& value);

    const WireStatus& status() const noexcept { return status_; }
    std::size_t size() const noexcept { return data_.size(); }
    std::vector<std::uint8_t> take();

private:
    void fail(WireError code, std::string detail);

    std::vector<std::uint8_t> data_;
    WireStatus status_;
};

class PayloadReader {
public:
    explicit PayloadReader(ByteView payload);

    WireStatus readU8(std::uint8_t& out);
    WireStatus readU16(std::uint16_t& out);
    WireStatus readU32(std::uint32_t& out);
    WireStatus readU64(std::uint64_t& out);
    WireStatus readBool(bool& out);
    WireStatus readString(std::string& out, std::size_t maxBytes = kMaxPayloadBytes);
    // 读取 u32 长度前缀的原始字节块；超过 maxBytes 报 InvalidLength。
    WireStatus readBytes(std::vector<std::uint8_t>& out, std::size_t maxBytes);
    WireStatus skipExtensions();

    std::size_t remaining() const noexcept { return size_ - offset_; }
    bool empty() const noexcept { return remaining() == 0; }

private:
    WireStatus ensure(std::size_t bytes) const;

    const std::uint8_t* data_ = nullptr;
    std::size_t size_ = 0;
    std::size_t offset_ = 0;
};

struct FrameDecodeResult {
    WireStatus status;
    Frame frame;
};

struct MessageDecodeResult {
    WireStatus status;
    std::optional<Message> message;
};

// 编码一个完整帧。payload 超过最大负载或类型未知时返回错误。
WireStatus encodeFrame(MessageType type,
                       ByteView payload,
                       std::uint16_t flags,
                       std::uint8_t minor,
                       std::vector<std::uint8_t>& out);

// 编码一个带 v1.0 帧头的完整消息。
WireStatus encodeMessage(const Message& message, std::vector<std::uint8_t>& out);

// 解码恰好一帧；不足或多余字节均报错。
FrameDecodeResult decodeFrame(ByteView frame);

// 解码恰好一帧并解析为具体消息；结构非法时返回错误。
MessageDecodeResult decodeMessage(ByteView frame);

// 解析已拆出的帧头与负载，避免流式解码后重新拼帧。
MessageDecodeResult decodeFramePayload(const FrameHeader& header, ByteView payload);

// 处理 TCP 流的粘包/拆包。
class FrameDecoder {
public:
    explicit FrameDecoder(std::uint32_t maxPayloadBytes = kMaxPayloadBytes);

    void append(ByteView data);
    void append(const std::uint8_t* data, std::size_t size);
    FrameDecodeResult nextFrame();
    std::size_t bufferedBytes() const noexcept { return buffer_.size() - offset_; }
    void reset();

private:
    void compact();

    std::vector<std::uint8_t> buffer_;
    std::size_t offset_ = 0;
    std::uint32_t maxPayloadBytes_ = kMaxPayloadBytes;
};

} // namespace syncplayer::protocol
