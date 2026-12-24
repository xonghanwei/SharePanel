#pragma once

#include "syncplayer/protocol/WireCodec.h"
#include "syncplayer/protocol/WireTypes.h"

namespace syncplayer::protocol {

// 校验帧头：版本、类型与负载长度。
WireStatus validateFrameHeader(const FrameHeader& header);

// 校验消息语义：标识、角色/会话、枚举范围与跨字段约束。
// 结构错误由 WireCodec 负责，本函数假设消息已成功解码。
WireStatus validateMessage(const Message& message);

} // namespace syncplayer::protocol
