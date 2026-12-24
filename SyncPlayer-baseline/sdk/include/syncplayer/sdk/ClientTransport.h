#pragma once

#include <cstdint>

#include "syncplayer/protocol/WireCodec.h"

namespace syncplayer::sdk {

class IClientTransport;

class IClientTransportSink {
public:
    virtual ~IClientTransportSink() = default;

    virtual void onTransportConnected() = 0;
    virtual void onTransportBytes(protocol::ByteView data) = 0;
    virtual void onTransportClosed(bool peerClosed) = 0;
};

// 客户端字节传输抽象；Qt 适配器只是其中一种实现。
class IClientTransport {
public:
    virtual ~IClientTransport() = default;

    virtual void setSink(IClientTransportSink* sink) = 0;
    virtual bool open() = 0;
    virtual void send(protocol::ByteView data) = 0;
    virtual void close() = 0;
    virtual bool isOpen() const = 0;
};

} // namespace syncplayer::sdk
