# TCP 二进制协议 v1.0

本文件冻结 SyncPlayer 通讯服务与主播/分播客户端之间的 TCP 帧格式、消息布局与校验规则。实现位于 `protocol/`（纯 C++17，不依赖 Qt、UI、FFmpeg）。

阶段 1 只交付：帧编解码、流式拆包/粘包、TLV 扩展跳过、消息语义校验、golden vectors 与单元测试。房间状态机、屏障、去重与网络收发不在本阶段。

## 1. 基本约定

| 项目 | 规则 |
| --- | --- |
| 字节序 | 全部小端（little-endian） |
| 整数 | 固定宽度：u8 / u16 / u32 / u64，禁止直接发送 C++ struct |
| 布尔 | 编码为 u8，只允许 0 或 1 |
| 字符串 | u16 字节长度 + UTF-8 字节，长度不含长度字段本身 |
| 数组 | 暂不使用；需要时使用 u16 元素个数 + 定长元素 |
| 最大负载 | 65536 字节（64 KiB），可由接收端配置下调 |
| 魔数 | `0x5053`，线缆字节为 `53 50`（ASCII `SP`） |
| 默认端口 | 由部署配置指定，协议不固定端口 |
| 认证 | 客户端上行控制消息携带认证块；服务端下行广播不携带 token |

标识类型：

| 名称 | 类型 | 说明 |
| --- | --- | --- |
| `roomId` | u64 | 房间标识，不得为 0 |
| `role` | u8 | 0 = 主播，1 = 分播 |
| `sessionId` | u8 | 主播固定 0；分播 0..7；`0xFF` 只用于未分配的 Join |
| `token` | u64 | 会话身份令牌，不得为 0 |
| `epoch` | u64 | 领导任期，用于 fencing |
| `playbackId` | u64 | 素材播放轮次 |
| `controlRev` | u32 | 已提交控制修订号 |
| `operationId` | u64 | 主播命令幂等标识 |
| `hostSeq` | u64 | 主播命令序号，单调递增 |
| `positionUs` | u64 | 素材内位置，微秒 |
| `hostMonoUs` / `t0..t2` | u64 | 单调时钟微秒，禁止使用墙钟 |
| bitmask | u8 | 分播位掩码，`1u << sessionId`，bit 7 合法（`0x80`） |

## 2. 帧格式

固定 12 字节帧头 + 负载：

| 偏移 | 长度 | 字段 | 说明 |
| --- | --- | --- | --- |
| 0 | 2 | magic | 固定 `0x5053` |
| 2 | 1 | versionMajor | v1 固定 `1` |
| 3 | 1 | versionMinor | v1 初始 `0` |
| 4 | 2 | messageType | 见第 4 节 |
| 6 | 2 | flags | 保留；发送端写 0，接收端忽略未知位 |
| 8 | 4 | payloadLength | 负载字节数，0..65536 |
| 12 | N | payload | 消息体 |

规则：

- 一帧必须完整处理；`payloadLength` 与实际剩余字节不一致时按截断或尾随字节报错。
- `versionMajor != 1` 必须报错并关闭连接，禁止猜测兼容。
- `versionMinor > 当前支持` 时，按第 3 节跳过未知 TLV 扩展后继续处理。
- 未知 `messageType` 必须报错并关闭连接。
- `flags` 当前全 0；未知位忽略，不改变消息语义。

## 3. 扩展与版本兼容

消息体 = 已知字段 + 可选 TLV 扩展区。TLV 仅在 `versionMinor > 0` 时解析：

| 字段 | 长度 | 说明 |
| --- | --- | --- |
| tag | u16 | 扩展标识，0 保留，不得使用 |
| length | u16 | value 字节数 |
| value | N | 扩展内容 |

规则：

- TLV 的 tag 必须严格递增；重复或倒序即为非法。
- 未知 tag 直接跳过；已知字段不再通过 TLV 重复。
- TLV 长度越界、tag 为 0、重复 tag 均报错。
- 发送端 v1.0 不写 TLV；接收端必须能跳过，以支持向后兼容的 Minor 升级。
- v1.1（minor=1）：Prepare/Ready 在固定字段后追加 `lightingHash`。
- v1.2（minor=2）：Prepare/Ready 继续追加 `lightingId`、`lightingSizeBytes`，并新增 `LightingConfig`（0x0019）。
- 新解码器读取旧 minor 帧时，缺失字段取空字符串/0；`lightingId` 为空即视为未绑定灯光。

## 4. 消息族与消息体布局

所有下表字段按顺序连续编码，未特别说明均为固定宽度小端整数。字符串标注为 `str`。

### 4.1 会话与控制

| 类型值 | 消息 | 方向 | 布局 |
| --- | --- | --- | --- |
| 0x0001 | JoinRequest | 分播/主播 → 服务端 | role u8, roomId u64, sessionId u8(必须 0xFF), mac str, name str |
| 0x0002 | JoinReply | 服务端 → 客户端 | result u8, roomId u64, sessionId u8, token u64, epoch u64 |
| 0x0003 | ResumeRequest | 客户端 → 服务端 | auth, epoch u64, lastControlRev u32 |
| 0x0004 | ResumeReply | 服务端 → 客户端 | result u8, roomId u64, sessionId u8, token u64, epoch u64, controlRev u32, playbackId u64, phase u8 |
| 0x0005 | LeaveRequest | 客户端 → 服务端 | auth |
| 0x0006 | LeaveReply | 服务端 → 客户端 | result u8 |
| 0x0007 | Redirect | 服务端 → 客户端 | nodeId str, host str, port u16, epoch u64 |
| 0x0008 | ErrorReply | 服务端 → 客户端 | code u16, retryable u8, retryAfterMs u32, epoch u64, message str |
| 0x0009 | HeartbeatQuery | 服务端 → 分播 | roundId u32, queryMask u8 |
| 0x000A | HeartbeatReply | 分播 → 服务端 | roundId u32, replyMask u8 |
| 0x000B | ClockSyncRequest | 客户端 → 服务端 | t0 u64 |
| 0x000C | ClockSyncReply | 服务端 → 客户端 | t0 u64, t1 u64, t2 u64 |

认证块 `auth` 固定 18 字节：

| 字段 | 类型 |
| --- | --- |
| roomId | u64 |
| role | u8 |
| sessionId | u8 |
| token | u64 |

认证规则：

- JoinRequest 使用 `sessionId = 0xFF`，不带 token。
- 其余客户端上行消息必须携带 auth，且 `roomId != 0`、`token != 0`。
- 主播 `sessionId` 必须为 0；分播 `sessionId` 必须为 0..7。
- 服务端下行广播使用连接代际绑定身份，不回显 token；携带 `epoch/playbackId/controlRev` 用于 fencing 与控制去重。

### 4.2 快照与帧同步

| 类型值 | 消息 | 方向 | 布局 |
| --- | --- | --- | --- |
| 0x000D | RoomSnapshot | 服务端 → 客户端 | epoch u64, playbackId u64, phase u8, controlRev u32, materialId str, materialHash str, playlistRevision u32, positionUs u64, playing u8, muted u8, volume u8, expectedMask u8, readyMask u8, stoppedMask u8 |
| 0x000E | ResyncRequest | 客户端 → 服务端 | auth, epoch u64, lastControlRev u32 |
| 0x000F | Prepare | 服务端 → 分播 | epoch u64, playbackId u64, materialId str, materialHash str, playlistRevision u32, startPositionUs u64, expectedMask u8, syncStrictness u8, lightingHash str, lightingId str, lightingSizeBytes u64 |
| 0x0010 | Ready | 分播 → 服务端 | auth, epoch u64, playbackId u64, materialHash str, ready u8, lightingHash str, lightingId str, lightingSizeBytes u64 |
| 0x0011 | AllReady | 服务端 → 客户端 | epoch u64, playbackId u64, readyMask u8 |
| 0x0012 | Scheduled | 服务端 → 分播 | epoch u64, playbackId u64, startAtHostMonoUs u64, startPositionUs u64 |
| 0x0013 | Stopped | 分播 → 服务端 | auth, epoch u64, playbackId u64, reason u8 |
| 0x0014 | Timecode | 服务端 → 分播 | epoch u64, playbackId u64, sampleSeq u32, hostMonoUs u64, positionUs u64, playing u8 |
| 0x0015 | HostCommand | 主播 → 服务端 | auth, epoch u64, playbackId u64, operationId u64, hostSeq u64, command u8, value u64 |
| 0x0016 | HostCommandResult | 服务端 → 主播 | operationId u64, hostSeq u64, result u8, controlRev u32, epoch u64, playbackId u64 |
| 0x0017 | ControlEvent | 服务端 → 分播 | epoch u64, playbackId u64, controlRev u32, operationId u64, hostSeq u64, command u8, value u64 |
| 0x0018 | HostPlaybackSnapshot | 主播 → 服务端 | auth, epoch u64, playbackId u64, controlRev u32, playing u8, positionUs u64, hostMonoUs u64, volume u8, muted u8 |
| 0x0019 | LightingConfig | 服务端 → 主机/分播 | epoch u64, defaultPort u16, allowLocalOverride u8, targetCount u16, targets[targetCount]{host str, port u16} |

### 4.3 枚举

| 枚举 | 取值 |
| --- | --- |
| role | 0 Host / 1 Replica |
| phase | 0 Idle / 1 Preparing / 2 Scheduled / 3 Playing / 4 Paused / 5 Stopping |
| Join result | 0 Ok / 1 RoomNotFound / 2 SessionFull / 3 ResumeRequired / 4 TokenInvalid / 5 NotLeader / 6 Rejected / 7 ProtocolError |
| Leave result | 0 Ok / 1 NotFound / 2 TokenInvalid |
| Error code | 1 BadRequest / 2 Unauthorized / 3 Forbidden / 4 NotFound / 5 Conflict / 6 SessionFull / 7 NotLeader / 8 Unavailable / 9 Timeout / 10 ProtocolError / 11 Internal |
| command | 1 Previous / 2 Next / 3 Play / 4 Pause / 5 Stop / 6 Seek / 7 Mute / 8 Volume |
| commit result | 0 Committed / 1 DuplicateCommitted / 2 Rejected / 3 NotLeader / 4 TimeoutUnknown / 5 Aborted |
| stop reason | 0 Normal / 1 Aborted / 2 HostStopped / 3 Error |

命令 `value` 语义：

| command | value |
| --- | --- |
| Previous / Next / Play / Pause / Stop | 必须为 0 |
| Seek | 目标位置微秒，任意 u64 |
| Mute | 0 取消静音 / 1 静音 |
| Volume | 0..100 |

## 5. 消息校验规则

实现分为两层：

1. `WireCodec`：结构校验。魔数、Major、类型、长度、UTF-8、布尔取值、字段长度上限、尾随字节、TLV 结构。
2. `MessageValidator`：语义校验。标识、角色/会话、枚举范围、跨字段约束。

硬性规则：

| 规则 | 处理 |
| --- | --- |
| magic 非 `0x5053` | BadMagic |
| versionMajor != 1 | UnsupportedMajor |
| messageType 未知 | UnknownMessageType |
| payloadLength > 最大负载 | FrameTooLarge |
| 帧字节数不足 | Truncated / NeedMoreData（流式解码） |
| Minor=0 却有多余负载字节 | TrailingBytes |
| 字符串非 UTF-8 | InvalidUtf8 |
| 布尔字段 > 1 | InvalidField |
| 字符串超过字段上限 | InvalidLength |
| TLV 非法 | InvalidExtension |

语义规则：

| 字段 | 规则 |
| --- | --- |
| roomId | 非 0 |
| token | auth 中非 0 |
| role | Host 或 Replica |
| 主播 sessionId | 必须 0 |
| 分播 sessionId | 0..7 |
| JoinRequest.sessionId | 必须 0xFF |
| bitmask | u8 全范围合法；bit 7（0x80）必须被接受 |
| mac / name | 非空、≤64 字节、无控制字符 |
| nodeId / host | 非空、≤64 字节 |
| materialId | 非空且 ≤256 字节（Preparing 及之后） |
| materialHash | 非空时必须为 64 个十六进制字符；Prepare 必须非空 |
| lightingHash | 可空；非空时必须为 64 个十六进制字符。Ready 与 Prepare 均非空且不一致时拒绝 Ready（`LightingMismatch`） |
| lightingId | 可空、≤128 字节、无控制字符。Ready 与 Prepare 均非空且不一致时拒绝 Ready（`LightingMismatch`） |
| lightingSizeBytes | 0 表示未知；非 0 时客户端校验文件大小 |
| LightingConfig | epoch 非 0；defaultPort 与每个 target.port 非 0；target 数 ≤32；target.host 非空且 ≤64 字节 |
| error message | ≤256 字节 |
| volume | 0..100 |
| phase / result / command / reason | 必须在枚举范围内 |
| epoch / playbackId | Prepare、Ready、AllReady、Scheduled、Stopped、Timecode、HostCommand、ControlEvent、HostPlaybackSnapshot 非 0；RoomSnapshot 只要求 epoch 非 0，Idle 时 playbackId 可为 0；HostCommandResult 不强制 |
| controlRev | ControlEvent 非 0 |
| operationId / hostSeq | HostCommand、HostCommandResult、ControlEvent 非 0 |
| HeartbeatQuery.roundId | 非 0 |
| HeartbeatReply.replyMask | 非 0 |
| ClockSyncReply | t2 >= t1 |
| Redirect.port | 非 0 |
| RoomSnapshot | Idle 允许 playbackId=0；非 Idle 必须有 playbackId 与素材哈希 |
| Ready | ready=1 时 materialHash 必须为 64 位十六进制 |

错误语义：

- 解码/校验失败时，服务端记录错误并关闭该连接；不尝试从错误帧中恢复。
- `NeedMoreData` 不是错误，保留缓冲继续等待。
- 同 `operationId + hostSeq` 的不同负载视为协议错误；去重由房间状态机在阶段 2 实现，本阶段只提供字段与校验。

## 6. 错误返回

| 内部错误 | 含义 | 行为 |
| --- | --- | --- |
| Ok | 成功 | 继续 |
| NeedMoreData | 缓冲不足 | 等待更多字节 |
| BadMagic | 魔数错误 | 关闭连接 |
| UnsupportedMajor | 版本不兼容 | 关闭连接 |
| UnknownMessageType | 类型未知 | 关闭连接 |
| FrameTooLarge | 负载超限 | 关闭连接 |
| Truncated | 负载或 TLV 被截断 | 关闭连接 |
| TrailingBytes | 存在未声明的尾随字节 | 关闭连接 |
| InvalidField | 字段取值非法 | 关闭连接 |
| InvalidUtf8 | 字符串非 UTF-8 | 关闭连接 |
| InvalidLength | 字段或字符串超长 | 关闭连接 |
| PayloadTooLarge | 编码后负载超过 64 KiB | 调用方修正 |
| InvalidExtension | TLV 结构非法 | 关闭连接 |

## 7. 黄金向量

`tests/golden/protocol_frames.txt` 保存手算 golden 帧，供跨语言实现核对。格式：

```text
# 名称|十六进制
JoinRequest|53 50 01 02 ...
```

单元测试同时验证：

- 编码字节与 golden 完全一致；
- 解码后字段与构造值一致；
- 全部 24 种消息往返一致；
- 粘包、逐字节拆包、非法帧、UTF-8、TLV、bit 7 掩码与边界长度。
