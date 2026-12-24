#pragma once

#include <cstdint>

#include "syncplayer/protocol/WireCodec.h"
#include "syncplayer/protocol/WireTypes.h"

namespace syncplayer::transport {

struct ConnectionIdentity;

// 传输层旁路观察口：仅交付已通过帧头校验的完整帧，不参与解码与业务分发。
// 实现方不得在回调中修改连接状态、发送数据或抛异常。
class IFrameTap {
public:
    virtual ~IFrameTap() = default;

    virtual void onFrame(std::uint64_t connectionId,
                         const ConnectionIdentity& identity,
                         const protocol::FrameHeader& header,
                         protocol::ByteView payload) = 0;
    // 旧路径完成分发后回调；默认空实现，观察者按需覆盖。
    virtual void onFrameHandled(std::uint64_t connectionId, const protocol::FrameHeader& header)
    {
        (void)connectionId;
        (void)header;
    }
    virtual void onConnectionClosed(std::uint64_t connectionId) = 0;
};

} // namespace syncplayer::transport
