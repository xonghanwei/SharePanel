#pragma once

#include "syncplayer/protocol/WireTypes.h"

namespace syncplayer::fileserver {

class IFileChannelSink {
public:
    virtual ~IFileChannelSink() = default;

    // 已解码的素材消息；在通道门面所属线程回调。
    virtual void onFileChannelMessage(const protocol::Message& message) = 0;
    virtual void onFileChannelState(bool ready) = 0;
    // 连接/握手失败原因（每次重连失败都会回调）；默认忽略，便于上层记日志。
    virtual void onFileChannelError(const std::string& /*message*/) {}
};

// 素材文件通道：独立 socket/线程，只承载素材消息。
class IFileChannel {
public:
    virtual ~IFileChannel() = default;

    virtual void setSink(IFileChannelSink* sink) = 0;
    // 保存控制会话身份；通道发送带 auth 的消息时自动填充。
    virtual void setSession(const protocol::AuthBlock& auth) = 0;
    virtual bool open() = 0;
    virtual void close() = 0;
    virtual bool isReady() const = 0;
    virtual bool send(const protocol::Message& message) = 0;
    virtual protocol::Role role() const = 0;
};

} // namespace syncplayer::fileserver
