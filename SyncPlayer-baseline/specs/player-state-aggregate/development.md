# 播放器状态聚合对象开发文档（分片全集）

> 配套设计稿：`specs/player-state-aggregate/design.md`
> 日期：2026-12-02
> 性质：开发实现约定；所有分片统一共用，不写第二套结构。

## 1. 定位与共用方式

- 全局唯一根：`syncplayer::model::SyncState`。
- 所有分片定义在**同一个头文件** `model/include/syncplayer/model/SyncState.h`。
- 所有分片的 JSON 编解码实现在**同一个实现单元** `model/src/SyncStateJson.cpp`，
  共用 `JsonWriter` / `JsonReader` 辅助，不允许各模块自行拼 JSON。
- 枚举字符串表在 `model/include/syncplayer/model/StateEnums.h` 统一维护。
- 使用方（客户端运行时、客户端 UI、服务端 UI、HTTP）只依赖这一套结构：
  - 客户端：构造 `SyncState`（`source="client"`，`rooms` 只填自己房间）。
  - 服务端：构造 `SyncState`（`source="server"`，全部分类）。
  - UI：从根向下按分类/分片取值，不另建视图结构。
  - HTTP：整包或分片直接调用 `toJson()`。

## 2. 公共约定

### 2.1 方法契约

每个结构体（含根与所有子片）统一实现：

```cpp
static constexpr const char* kPart = "<part 名>";
std::string toJson() const;        // 完整对象文本：信封 + 全部字段
std::string toJsonBody() const;    // 不含 part/schemaVersion 的字段体
bool fromJson(std::string_view text, std::string* error = nullptr); // true=成功
```

- `toJson()` 输出 UTF-8、无 BOM、以 `{` 开头的 JSON 对象文本。
- 父对象的 `toJson()` 由子片 `toJsonBody()` 组合，禁止手工拼接字段。
- `fromJson()` 接受完整对象（带 `part`）或字段体（不带 `part`）；
  `part` 存在但类型不匹配时返回 false 并给出 error。
- 解析不抛异常；失败时保持对象原值不变。
- 字段输出顺序固定为本文档表格顺序，便于 golden 文件比对。

### 2.2 全量与默认值

- 输出必须包含该分片定义的全部字段，空数组、空字符串、0、false 均不得省略。
- 未知语义用显式标记表达：`known=false`、`supported=false`、`resolved=false`、
  `detail=""`，而不是删字段。
- 输入缺字段时使用类型默认值；需要区分“未知”的字段以 `*Known` 为准。
- 数组永远输出 `[]`，禁止 `null`。

### 2.3 类型映射

| C++ | JSON | 说明 |
|---|---|---|
| `bool` | boolean | |
| `uint8/16/32` | number | 无符号整数 |
| `uint64` / `int64` | number | 当前业务值均 < 2^53；超过时改用字符串（需要新字段时另行约定） |
| `std::string` | string | UTF-8；GUID 用带连字符小写 |
| `std::vector<T>` | array | 空数组照常输出 |
| 结构体 | object | 通过 `toJsonBody()` 内联 |
| 枚举 | string | 见第 5 节；未知字符串按默认值处理并记录 error 提示 |

### 2.4 单位与时钟

- 时间：`*Us` 微秒，`*Ms` 毫秒；字段名必须带单位。
- 时钟域前缀：`serverMonoUs` / `hostMonoUs` / `lastFramePresentServerUs`；
  禁止出现无域名的 `timestamp`。
- 倍率：`speedPermille`，1000 = 1.0x。
- 音量：`volume` 0..100；槽位 `slot` 0..254，255=未分配。

### 2.5 校验策略

| 字段 | 规则 | 越界处理 |
|---|---|---|
| `volume` | 0..100 | 返回 false，保留原值 |
| `slot` | 0..254 或 255 | 返回 false |
| `schemaVersion` | 必须为 1 | 返回 false |
| `part` | 必须与 `kPart` 一致 | 返回 false |
| 枚举字符串 | 必须在字典内 | 未知值用默认值，`error` 追加提示，返回 true |
| `GUID` | 16 字节可解析 | 无法解析返回 false |
| 必填数组 | 允许空 | 输出 `[]` |

## 3. 分片总表（19 个）

| # | part | C++ 结构 | 父对象 | JSON 路径 | 基数 | 权威 |
|---|---|---|---|---|---|---|
| 1 | `syncState` | `SyncState` | — | `/` | 1 | 服务端/客户端各自构建 |
| 2 | `serverInfo` | `ServerInfo` | SyncState | `server` | 1 | 服务端 |
| 3 | `materialLibrary` | `MaterialLibraryState` | SyncState | `materials` | 1 | 服务端 |
| 4 | `materialEntry` | `MaterialEntry` | MaterialLibraryState | `materials.materials[]` | N | 服务端 |
| 5 | `lightingLibrary` | `LightingLibraryState` | SyncState | `lighting` | 1 | 服务端 |
| 6 | `lightingEntry` | `LightingEntry` | LightingLibraryState | `lighting.entries[]` | N | 服务端 |
| 7 | `mediaLightingBinding` | `MediaLightingBinding` | LightingLibraryState | `lighting.bindings[]` | N | 服务端 |
| 8 | `room` | `RoomState` | SyncState | `rooms[]` | N | 服务端/客户端 |
| 9 | `roomIdentity` | `RoomIdentity` | RoomState | `rooms[].room` | 1 | 服务端 |
| 10 | `media` | `MediaState` | RoomState | `rooms[].media` | 1 | 服务端 |
| 11 | `playlistEntry` | `PlaylistEntry` | MediaState | `rooms[].media.playlistEntries[]` | N | 服务端 |
| 12 | `timeline` | `TimelineState` | RoomState | `rooms[].timeline` | 1 | 服务端 |
| 13 | `control` | `ControlState` | RoomState | `rooms[].control` | 1 | 服务端 |
| 14 | `playerAction` | `PlayerAction` | ControlState / PlayerState | `rooms[].control.lastAction`、`rooms[].players[].lastAction` | N | 服务端/客户端 |
| 15 | `lightingRef` | `LightingRef` | RoomState | `rooms[].lightingRef` | 1 | 服务端 |
| 16 | `player` | `PlayerState` | RoomState | `rooms[].players[]` | N | 服务端/客户端 |
| 17 | `audio` | `AudioState` | PlayerState | `rooms[].players[].audio` | 1 | 服务端（客户端上报回执） |
| 18 | `readiness` | `ReadinessState` | PlayerState | `rooms[].players[].readiness` | 1 | 客户端 |
| 19 | `transfer` | `TransferState` | RoomState | `rooms[].transfer` | 1 | 客户端 |

> 分片名一经发布不得修改；新增分片只追加编号与 `part`。

## 4. 分片字段字典

> 所有字段均为“输出必填”。表中“默认/未知”列表示输入缺省时的取值。

### 4.1 syncState（根）

| 字段 | 类型 | 默认/未知 | 说明 |
|---|---|---|---|
| `part` | string | `"syncState"` | 分片标识 |
| `schemaVersion` | uint16 | 1 | JSON schema 版本 |
| `revision` | uint64 | 0 | 根快照版本，单调递增 |
| `generatedAtMs` | uint64 | 0 | 生成时间（Unix ms） |
| `source` | enum | `"server"` | `server` / `client` |
| `server` | object | 空对象全字段 | `ServerInfo` |
| `materials` | object | 空对象全字段 | `MaterialLibraryState` |
| `lighting` | object | 空对象全字段 | `LightingLibraryState` |
| `rooms` | array<object> | `[]` | `RoomState[]` |

### 4.2 serverInfo

| 字段 | 类型 | 默认/未知 | 说明 |
|---|---|---|---|
| `part` | string | `"serverInfo"` | |
| `schemaVersion` | uint16 | 1 | |
| `listening` | bool | false | 控制端口是否监听 |
| `bindAddress` | string | `""` | 绑定地址 |
| `controlPort` | uint16 | 0 | 控制端口 |
| `backupPort` | uint16 | 0 | 备用控制端口 |
| `filePort` | uint16 | 0 | 文件端口 |
| `adminPort` | uint16 | 0 | 管理/HTTP 端口 |
| `maxRooms` | uint16 | 0 | 房间上限 |
| `maxHostsPerRoom` | uint16 | 0 | 每房主播上限 |
| `maxReplicasPerRoom` | uint16 | 0 | 每房分播上限 |
| `materialDir` | string | `""` | 素材目录 |
| `connectionCount` | uint64 | 0 | 当前连接数 |
| `sessionJoins` | uint64 | 0 | 进房成功计数 |
| `sessionJoinRejected` | uint64 | 0 | 进房拒绝计数 |
| `serverEpoch` | uint64 | 0 | 服务端进程启动标识 |

### 4.3 materialLibrary

| 字段 | 类型 | 默认/未知 | 说明 |
|---|---|---|---|
| `part` | string | `"materialLibrary"` | |
| `schemaVersion` | uint16 | 1 | |
| `revision` | uint64 | 0 | 素材库版本 |
| `materials` | array<object> | `[]` | `MaterialEntry[]` |

### 4.4 materialEntry

| 字段 | 类型 | 默认/未知 | 说明 |
|---|---|---|---|
| `part` | string | `"materialEntry"` | |
| `schemaVersion` | uint16 | 1 | |
| `materialId` | string | `""` | 素材标识（通常为文件名） |
| `materialName` | string | 回退 `materialId` | 展示名 |
| `sha256` | string | `""` | 内容哈希 |
| `sizeBytes` | uint64 | 0 | 文件大小 |
| `durationUs` | uint64 | 0 | 时长，0=未知 |
| `inUse` | bool | false | 是否被房间使用 |
| `online` | bool | true | 是否在服务端素材库在线 |

### 4.5 lightingLibrary

| 字段 | 类型 | 默认/未知 | 说明 |
|---|---|---|---|
| `part` | string | `"lightingLibrary"` | |
| `schemaVersion` | uint16 | 1 | |
| `revision` | uint64 | 0 | 灯光库/关联表版本 |
| `entries` | array<object> | `[]` | `LightingEntry[]` |
| `bindings` | array<object> | `[]` | `MediaLightingBinding[]` |

### 4.6 lightingEntry

| 字段 | 类型 | 默认/未知 | 说明 |
|---|---|---|---|
| `part` | string | `"lightingEntry"` | |
| `schemaVersion` | uint16 | 1 | |
| `entryId` | string | `""` | 灯光条目主键 |
| `name` | string | `""` | 展示名 |
| `lightingId` | string | `""` | 灯光标识 |
| `fileName` | string | `""` | `.artrec` 文件名 |
| `lightingHash` | string | `""` | 灯光文件 SHA-256 |
| `sizeBytes` | uint64 | 0 | 文件大小 |
| `frameRateX100` | uint16 | 0 | 灯光帧率 ×100 |
| `universes` | array<uint16> | `[]` | DMX 域列表 |
| `totalFrames` | uint32 | 0 | 总帧数 |
| `durationUs` | uint64 | 0 | 灯光时长 |
| `mediaMaterialId` | string | `""` | 关联素材 id |
| `mediaMaterialHash` | string | `""` | 关联素材哈希 |
| `mediaFrameRateX100` | uint16 | 0 | 关联素材帧率 ×100 |
| `mediaKind` | enum | `"video"` | `video` / `audio` |
| `timecodeOffsetUs` | int64 | 0 | 相对素材起播点 |
| `stopPointUs` | int64 | 0 | 停止点 |
| `valid` | bool | false | 文件校验结果 |
| `detail` | string | `""` | 校验说明 |
| `createdAtMs` | int64 | 0 | 创建时间 |
| `updatedAtMs` | int64 | 0 | 更新时间 |

### 4.7 mediaLightingBinding

| 字段 | 类型 | 默认/未知 | 说明 |
|---|---|---|---|
| `part` | string | `"mediaLightingBinding"` | |
| `schemaVersion` | uint16 | 1 | |
| `itemId` | string | `""` | 绑定主键（cue） |
| `materialId` | string | `""` | 素材 id |
| `materialHash` | string | `""` | 素材哈希 |
| `lightingId` | string | `""` | 灯光标识 |
| `lightingHash` | string | `""` | 灯光哈希 |
| `timecodeOffsetUs` | uint64 | 0 | 相对素材偏移 |
| `mediaKind` | enum | `"video"` | `video` / `audio` |
| `mediaFrameRateX100` | uint16 | 0 | 视频素材帧率 ×100 |

### 4.8 room

| 字段 | 类型 | 默认/未知 | 说明 |
|---|---|---|---|
| `part` | string | `"room"` | |
| `schemaVersion` | uint16 | 1 | |
| `revision` | uint64 | 0 | 房间快照版本 |
| `generatedAtMs` | uint64 | 0 | 生成时间 |
| `source` | enum | `"server"` | `server` / `client` |
| `room` | object | 全字段默认 | `RoomIdentity` |
| `media` | object | 全字段默认 | `MediaState` |
| `timeline` | object | 全字段默认 | `TimelineState` |
| `control` | object | 全字段默认 | `ControlState` |
| `lightingRef` | object | 全字段默认 | `LightingRef` |
| `players` | array<object> | `[]` | `PlayerState[]` |
| `transfer` | object | 全字段默认 | `TransferState` |

### 4.9 roomIdentity

| 字段 | 类型 | 默认/未知 | 说明 |
|---|---|---|---|
| `part` | string | `"roomIdentity"` | |
| `schemaVersion` | uint16 | 1 | |
| `roomId` | uint64 | 0 | 房间号 |
| `epoch` | uint64 | 0 | 轮次纪元 |
| `serverEpoch` | uint64 | 0 | 服务端启动标识 |
| `roomGuid` | string | 全 0 GUID | 房间 GUID |
| `nodeId` | string | `""` | 节点标识 |
| `host` | string | `""` | 节点地址 |
| `port` | uint16 | 0 | 节点端口 |

### 4.10 media

| 字段 | 类型 | 默认/未知 | 说明 |
|---|---|---|---|
| `part` | string | `"media"` | |
| `schemaVersion` | uint16 | 1 | |
| `hasMaterial` | bool | false | 是否已装载素材 |
| `materialId` | string | `""` | 素材标识 |
| `materialName` | string | 回退 `materialId` | 展示名 |
| `materialHash` | string | `""` | 内容哈希 |
| `sizeBytes` | uint64 | 0 | 文件大小 |
| `durationUs` | uint64 | 0 | 总时长，0=未知 |
| `playlistIndex` | uint32 | 0 | 当前游标 |
| `playlistRevision` | uint32 | 0 | 播放列表版本 |
| `playlistEntries` | array<object> | `[]` | `PlaylistEntry[]` |

### 4.11 playlistEntry

| 字段 | 类型 | 默认/未知 | 说明 |
|---|---|---|---|
| `part` | string | `"playlistEntry"` | |
| `schemaVersion` | uint16 | 1 | |
| `materialId` | string | `""` | 素材标识 |
| `materialHash` | string | `""` | 素材哈希 |

### 4.12 timeline

| 字段 | 类型 | 默认/未知 | 说明 |
|---|---|---|---|
| `part` | string | `"timeline"` | |
| `schemaVersion` | uint16 | 1 | |
| `phase` | enum | `"idle"` | 见 5.2 |
| `playing` | bool | false | 是否播放中 |
| `playbackId` | uint64 | 0 | 播放轮次 |
| `controlRev` | uint32 | 0 | 控制版本 |
| `positionUs` | uint64 | 0 | 当前播放位置 |
| `durationUs` | uint64 | 0 | 总时长（冗余） |
| `speedPermille` | uint16 | 1000 | 倍率 ×1000 |
| `serverMonoUs` | uint64 | 0 | 位置对应的服务器时钟 |
| `hostMonoUs` | uint64 | 0 | 主播域时钟（客户端上报） |
| `nextKeyframeUs` | uint64 | 0 | 下一关键帧，0=未知 |
| `lastFramePtsUs` | uint64 | 0 | 最近呈现帧 PTS |
| `lastFramePresentServerUs` | uint64 | 0 | 该帧呈现时刻（服务器域） |
| `sampleSeq` | uint32 | 0 | Timecode 采样序号 |
| `presentedFrames` | uint64 | 0 | 累计呈现帧数 |
| `droppedFrames` | uint64 | 0 | 累计丢弃帧数 |

### 4.13 control

| 字段 | 类型 | 默认/未知 | 说明 |
|---|---|---|---|
| `part` | string | `"control"` | |
| `schemaVersion` | uint16 | 1 | |
| `mode` | enum | `"syncLock"` | `follow` / `syncLock` |
| `autoPlay` | bool | false | 自动播放 |
| `loopMode` | enum | `"list"` | `sequential` / `list` / `single` |
| `pending` | bool | false | 是否等待回执 |
| `lastAction` | object | 全字段默认 | `PlayerAction` |

### 4.14 playerAction

| 字段 | 类型 | 默认/未知 | 说明 |
|---|---|---|---|
| `part` | string | `"playerAction"` | |
| `schemaVersion` | uint16 | 1 | |
| `type` | enum | `"none"` | 见 5.6 |
| `value` | uint64 | 0 | 动作参数 |
| `operationId` | uint64 | 0 | 客户端操作 id |
| `hostSeq` | uint64 | 0 | 主播指令序号 |
| `commandId` | uint64 | 0 | 管家→主播指令标记 |
| `atMs` | uint64 | 0 | 动作时间（Unix ms） |
| `result` | enum | `"none"` | 见 5.7 |

### 4.15 lightingRef

| 字段 | 类型 | 默认/未知 | 说明 |
|---|---|---|---|
| `part` | string | `"lightingRef"` | |
| `schemaVersion` | uint16 | 1 | |
| `activeItemId` | string | `""` | 当前绑定 itemId，空=未绑定 |
| `activeLightingId` | string | `""` | 当前灯光标识 |
| `activeLightingHash` | string | `""` | 当前灯光哈希 |
| `timecodeOffsetUs` | uint64 | 0 | 当前绑定偏移 |
| `resolved` | bool | false | 是否解析到唯一绑定 |
| `detail` | string | `""` | 未解析/歧义/帧率不一致原因 |

### 4.16 player

| 字段 | 类型 | 默认/未知 | 说明 |
|---|---|---|---|
| `part` | string | `"player"` | |
| `schemaVersion` | uint16 | 1 | |
| `sessionId` | string | 全 0 GUID | 会话 GUID |
| `slot` | uint8 | 255 | 房内槽位，255=未分配 |
| `role` | enum | `"replica"` | `host` / `replica` |
| `endpointGuid` | string | 全 0 GUID | 客户端实例 GUID |
| `name` | string | `""` | 展示名 |
| `mac` | string | `""` | MAC |
| `online` | bool | false | 是否在线 |
| `generation` | uint64 | 0 | 会话代际 |
| `protocolMinor` | uint8 | 0 | 协议次版本 |
| `audio` | object | 全字段默认 | `AudioState` |
| `ready` | bool | false | 就绪回执 |
| `stopped` | bool | false | 停播回执 |
| `readiness` | object | 全字段默认 | `ReadinessState` |
| `clientState` | enum | `"idle"` | 见 5.8 |
| `lastError` | string | `""` | 最近错误 |
| `lastAction` | object | 全字段默认 | `PlayerAction` |

### 4.17 audio

| 字段 | 类型 | 默认/未知 | 说明 |
|---|---|---|---|
| `part` | string | `"audio"` | |
| `schemaVersion` | uint16 | 1 | |
| `volume` | uint8 | 100 | 0..100 |
| `muted` | bool | false | 静音 |
| `known` | bool | false | 音量是否已知 |
| `supported` | bool | false | 是否支持逐端音量 |

### 4.18 readiness

| 字段 | 类型 | 默认/未知 | 说明 |
|---|---|---|---|
| `part` | string | `"readiness"` | |
| `schemaVersion` | uint16 | 1 | |
| `firstFrameReady` | bool | false | 首帧可显示 |
| `audioAvailable` | bool | false | 音频可用 |
| `clockQualityOk` | bool | false | 时钟质量合格 |

### 4.19 transfer

| 字段 | 类型 | 默认/未知 | 说明 |
|---|---|---|---|
| `part` | string | `"transfer"` | |
| `schemaVersion` | uint16 | 1 | |
| `state` | enum | `"idle"` | 见 5.9 |
| `bytesDone` | uint64 | 0 | 已完成字节 |
| `bytesTotal` | uint64 | 0 | 总字节，0=未知 |
| `bytesPerSec` | uint64 | 0 | 采样速率 |
| `text` | string | `""` | 面向 UI 的状态文本 |

## 5. 枚举字典

### 5.1 source

| 字符串 | 说明 |
|---|---|
| `server` | 服务端快照 |
| `client` | 客户端快照 |

### 5.2 phase（对应 `protocol::Phase`）

| 字符串 | 数值 |
|---|---|
| `idle` | 0 |
| `loaded` | 1 |
| `playing` | 2 |
| `paused` | 3 |
| `preparing` | 4 |
| `scheduled` | 5 |
| `stopping` | 6 |

### 5.3 role（`protocol::Role`）

| 字符串 | 数值 |
|---|---|
| `host` | 0 |
| `replica` | 1 |

### 5.4 mediaKind（`lighting::MediaKind`）

| 字符串 | 数值 |
|---|---|
| `video` | 0 |
| `audio` | 1 |

### 5.5 loopMode

| 字符串 | 数值 |
|---|---|
| `sequential` | 0 |
| `list` | 1 |
| `single` | 2 |

### 5.6 playerAction.type（对应 `CommandType`）

| 字符串 | 数值 |
|---|---|
| `none` | 0 |
| `previous` | 1 |
| `next` | 2 |
| `play` | 3 |
| `pause` | 4 |
| `stop` | 5 |
| `seek` | 6 |
| `mute` | 7 |
| `volume` | 8 |
| `playlistLoop` | 9 |

### 5.7 playerAction.result（对应 `CommitResult`）

| 字符串 | 数值 |
|---|---|
| `none` | 255（本地未提交） |
| `committed` | 0 |
| `duplicateCommitted` | 1 |
| `rejected` | 2 |
| `notLeader` | 3 |
| `timeoutUnknown` | 4 |
| `aborted` | 5 |

### 5.8 clientState（对应 `sdk::ClientState`）

| 字符串 | 数值 |
|---|---|
| `idle` | 0 |
| `connecting` | 1 |
| `handshaking` | 2 |
| `connected` | 3 |
| `ready` | 4 |
| `closing` | 5 |
| `closed` | 6 |

### 5.9 transfer.state

| 字符串 | 说明 |
|---|---|
| `idle` | 未开始 |
| `checking` | 本地文件检查 |
| `syncing` | 下载缺失素材 |
| `uploading` | 上传中 |
| `ready` | 已就绪 |
| `error` | 失败 |

### 5.10 control.mode

| 字符串 | 数值 |
|---|---|
| `follow` | 0 |
| `syncLock` | 1 |

## 6. 组装树与 key 路径

```
SyncState
├─ server                          ServerInfo
├─ materials                       MaterialLibraryState
│  └─ materials[]                  MaterialEntry
├─ lighting                        LightingLibraryState
│  ├─ entries[]                    LightingEntry
│  └─ bindings[]                   MediaLightingBinding
└─ rooms[]                         RoomState
   ├─ room                         RoomIdentity
   ├─ media                        MediaState
   │  └─ playlistEntries[]         PlaylistEntry
   ├─ timeline                     TimelineState
   ├─ control                      ControlState
   │  └─ lastAction                PlayerAction
   ├─ lightingRef                  LightingRef
   ├─ players[]                    PlayerState
   │  ├─ audio                     AudioState
   │  ├─ readiness                 ReadinessState
   │  └─ lastAction                PlayerAction
   └─ transfer                     TransferState
```

- 整包：`SyncState::toJson()` 输出以上全部节点。
- 分片：任一节点调用自身 `toJson()`，接收端按 `part` 与路径合并。
- 客户端单房间根：`rooms` 长度为 1，其余分类可空但字段完整。

## 7. 统一实现约定

### 7.1 文件布局（新增，不改旧代码）

```
model/
├─ include/syncplayer/model/
│  ├─ SyncState.h        // 19 个结构体，唯一共享头
│  ├─ StateEnums.h       // 枚举字符串表与转换
│  └─ JsonWriter.h       // 通用输出辅助（不依赖业务）
└─ src/
   └─ SyncStateJson.cpp  // 19 个结构的 toJson/toJsonBody/fromJson
```

- `sp_model`：INTERFACE，只依赖 `protocol` 的类型别名/枚举。
- `sp_model_json`：STATIC，链接 Qt5::Core（仅此库用 Qt JSON）。
- 使用方按需链接，不改变现有 target 的源文件。

### 7.2 编解码实现要点

- `JsonWriter` 提供：`field(name, value)`、`object(name, body)`、`array(name, bodies)`、
  `enumField(name, value)`；自动处理逗号与转义。
- `JsonReader` 提供：`getString`、`getUint64`、`getBool`、`getEnum`、`getArray`；
  统一记录未知字段并跳过。
- 每片的 `toJsonBody()` 只写字段体；`toJson()` = 信封（part/schemaVersion）+ body。
- 每片的 `fromJson()` 先可选校验 `part`，再逐字段读取；失败返回 false 并写 error。
- 枚举转换集中在 `StateEnums.h`，禁止在业务代码里散落字符串常量。

### 7.3 测试基线

- `tests/golden/syncstate.full.json`：完整根对象。
- 每个分片一份 `tests/golden/<part>.json`，与 `toJson()` 逐字节比对。
- 每个分片一组往返用例：默认值、边界值、未知枚举、未知字段、空数组。
- 组合一致性：整包解析结果 = 各分片解析后按路径合并结果。

## 8. 使用方式（统一共用）

### 8.1 服务端

1. `ServerCore` 收集 `ServerViewData`、素材库、灯光库。
2. `SyncStateMapper` 一次性构建根 `SyncState`（`source="server"`）。
3. Qt UI 从根取分类：设置页 `server`、素材页 `materials`、灯光页 `lighting`、房间页 `rooms`。
4. HTTP 直接输出整包或分片：

| 接口 | 输出 |
|---|---|
| `GET /api/v1/state` | `syncState.toJson()` |
| `GET /api/v1/rooms/{roomId}` | 对应 `RoomState::toJson()` |
| `GET /api/v1/rooms/{roomId}/players` | `players` 数组 |
| `GET /api/v1/materials` | `MaterialLibraryState::toJson()` |
| `GET /api/v1/lighting` | `LightingLibraryState::toJson()` |

### 8.2 客户端

1. 运行时构建 `SyncState`（`source="client"`）：
   - `materials` 来自 `FileClient`；
   - `lighting` 来自已缓存的 `LightingLibrary`；
   - `rooms` 只填自己房间，`players` 含自己；
   - `transfer` 填同步/上传状态；
   - `server` 用默认值。
2. UI 从 `rooms[0]` 读取时间码、进度、音量、静音、控制状态。
3. 服务端下发分片时，按 `part` 合并进本地根。

### 8.3 读取规则

- 只读：全部字段为快照值，UI 不得回写状态对象。
- 写入：继续走现有命令/消息（`HostCommand`、`ControlEvent`、`SetPortVolume` 等）。
- 任何页面不得自行拼接 JSON 或定义私有状态结构。

## 9. 兼容与版本

- `schemaVersion` 只在破坏性变更时 +1；新增字段不升级。
- 新增分片：追加 `part` 编号与结构，不改旧分片字段。
- 读取方必须忽略未知字段与未知枚举；未知枚举保留默认值并在 error 中提示。
- 删除字段视为破坏性变更，禁止在 v1 内发生。
- 整包与分片必须能互相还原；golden 测试校验。

## 10. 开发任务清单与验收

### 10.1 分片实现清单（逐项打勾）

| 分片 | 结构 | toJson | toJsonBody | fromJson | golden | 往返 |
|---|---|---|---|---|---|---|
| syncState | ☐ | ☐ | ☐ | ☐ | ☐ | ☐ |
| serverInfo | ☐ | ☐ | ☐ | ☐ | ☐ | ☐ |
| materialLibrary | ☐ | ☐ | ☐ | ☐ | ☐ | ☐ |
| materialEntry | ☐ | ☐ | ☐ | ☐ | ☐ | ☐ |
| lightingLibrary | ☐ | ☐ | ☐ | ☐ | ☐ | ☐ |
| lightingEntry | ☐ | ☐ | ☐ | ☐ | ☐ | ☐ |
| mediaLightingBinding | ☐ | ☐ | ☐ | ☐ | ☐ | ☐ |
| room | ☐ | ☐ | ☐ | ☐ | ☐ | ☐ |
| roomIdentity | ☐ | ☐ | ☐ | ☐ | ☐ | ☐ |
| media | ☐ | ☐ | ☐ | ☐ | ☐ | ☐ |
| playlistEntry | ☐ | ☐ | ☐ | ☐ | ☐ | ☐ |
| timeline | ☐ | ☐ | ☐ | ☐ | ☐ | ☐ |
| control | ☐ | ☐ | ☐ | ☐ | ☐ | ☐ |
| playerAction | ☐ | ☐ | ☐ | ☐ | ☐ | ☐ |
| lightingRef | ☐ | ☐ | ☐ | ☐ | ☐ | ☐ |
| player | ☐ | ☐ | ☐ | ☐ | ☐ | ☐ |
| audio | ☐ | ☐ | ☐ | ☐ | ☐ | ☐ |
| readiness | ☐ | ☐ | ☐ | ☐ | ☐ | ☐ |
| transfer | ☐ | ☐ | ☐ | ☐ | ☐ | ☐ |

### 10.2 验收

1. 19 个分片全部具备 `toJson` / `toJsonBody` / `fromJson`，且只依赖同一套结构定义。
2. 每个分片单独往返一致；全量字段（0/false/空数组/空字符串）均输出。
3. 整包解析 = 分片按路径合并；整包与分片可互相还原。
4. 未知字段/未知枚举不导致失败；非法 `part`、`schemaVersion`、越界音量/槽位被拒绝。
5. 服务端 UI、客户端 UI、HTTP 均从 `SyncState` 向下取值，无第二套状态结构。
6. 现有二进制协议、`ServerViewData`、现有 UI 行为在迁移前保持不变。
