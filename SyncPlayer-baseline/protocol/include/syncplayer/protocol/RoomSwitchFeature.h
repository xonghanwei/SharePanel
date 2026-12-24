#pragma once

namespace syncplayer {

// 房间切换总开关（服务端与客户端共用）。
// 开启：客户端标签可发起切房；服务端切房请求正常入队并按租约串行执行。
// 关闭时（保留的能力）：客户端标签不再发起切房；服务端切房请求不入队，直接回“未开放”，
// 会话保持原房间不变。
inline constexpr bool kRoomSwitchEnabled = true;

} // namespace syncplayer
