# 播放器状态聚合对象（RoomState / PlayerState）设计

> 状态：设计稿（不含代码改动）
> 日期：2026-12-02
> 范围：客户端 UI、服务端 UI、服务端 HTTP/JSON 管理面；不改动现有二进制控制协议。

## 1. 背景

当前播放器状态分散在协议消息、SDK 运行时、服务端会话表和 UI 视图结构中：

- 二进制协议里同一类状态由多条消息分别承载：
  - `RoomSnapshot`：房间级 phase / playbackId / materialId / positionUs / volume / muted / members 等
    （`protocol/include/syncplayer/protocol/WireTypes.h:576`）
  - `HostPlaybackSnapshot`：主播播放状态、倍率 `speedPermille`、播放模式、帧序号等
    （`WireTypes.h:869`）
  - `Timecode`：采样序号、服务器时钟、位置、首帧 PTS、呈现/丢帧计数
    （`WireTypes.h:766`）
  - `SetPortVolume` / `PortVolumeReport`：逐端音量与静音
    （`WireTypes.h:1307`、`WireTypes.h:1323`）
  - `LightingLibrary`：灯光库明细（v5.2，`WireTypes.h:1295`）；
    服务端另有 `LightingAssetStore` / `LightingBindingStore` 维护灯光文件与
    “素材↔灯光关联表”（`SP-LIGHTING-MAP`）。
- 客户端运行时把状态拆在多个对象里：`QtMultimediaPlayerRuntime`（音量/静音/错误）、
  `sdk::PlayerPortStatus`（位置/首帧/音频/时钟质量/帧统计）、`PlaybackController`
  （phase、播放列表、控制版本）。
- 服务端 UI 使用 `servercore::ServerViewData`（`server/core/ServerViewData.h:68`），
  内部再拆 `RoomView`、`SessionView`；`ServerCore::view()` 负责拼装
  （`server/core/ServerCore.cpp:798`）。
- HTTP 管理面已有极简 JSON 适配器（`server/include/syncplayer/http/HttpServer.h`、
  `server/src/http/HttpServer.cpp:60`），但目前是 404 占位，留给 Web UI 接线
  （`server/core/ServerCore.cpp:762`）。

结果是：同一个“素材名称/时间码/进度/音量/静音/速度/控制状态/动作”在至少三处重复定义，
UI 展示需要多处拼装，JSON 输出没有统一结构，新增字段时容易漏改。

## 2. 目标与非目标

### 目标

1. 定义一个**值语义的聚合对象**，客户端 UI 与服务端（UI + HTTP/JSON）共用。
2. **唯一根对象** `SyncState` 统筹全部数据；房间 `RoomState` 是其子对象，不再是并列根。
   根下按分类聚合：`server / materials / lighting / rooms[]`；房间内再分
   `RoomIdentity / MediaState / TimelineState / ControlState / LightingRef /
   PlayerState（数组） / TransferState`。
3. 可直接 JSON 序列化/反序列化，适合 HTTP 传输；字段自描述、单位写进字段名。
4. **不破坏**现有结构：二进制协议、`ServerViewData`、现有 UI 控件、现有信号槽保持可用，
   新增对象以适配器方式接入，可分批迁移、可回滚。
5. 一个状态只有一个权威来源（服务端权威 / 客户端权威），避免 UI 拼接歧义。

### 非目标

- 不替换现有二进制控制协议（`WireTypes.h` 的帧格式与消息不变）。
- 不改变同步算法、Follow/Sync-Lock 语义、命令处理流程。
- 不把 `RoomState` 做成 Qt `QObject` 或带虚函数的基类（保持纯数据、可拷贝、可序列化）。
- 不做持久化 schema（数据库表结构不在本次范围）。
- 不追求“每帧更新”的实时性；这是 UI/管理面状态对象，按需 1~2 Hz 或变化时推送。

## 3. 设计原则

1. **聚合而非扁平**：按职责分子对象，子对象可独立序列化，支持以后做局部接口
   （如 `GET /api/v1/rooms/{id}/timeline`），避免一个巨大宽表结构。
2. **值语义**：全部为可拷贝的 struct/enum/string/vector，不持有指针、不持有连接、
   不依赖 Qt 类型（JSON 适配层单独实现）。
3. **未知可表达**：用 `*Known` / `*Supported` 布尔或 `has*` 标记区分“值为 0”和“未知”，
   避免 UI 把 0 当真实值。
4. **单位入名**：`positionUs`、`speedPermille`、`sizeBytes`、`serverMonoUs`，
   禁止裸 `position` / `speed`。
5. **时钟域显式**：凡时间字段必须标明所属时钟域（服务器域 / 主播域 / 本地域），
   不允许混用一个 `timestamp`。
6. **枚举字符串化**：JSON 中枚举用稳定字符串（`"playing"`、`"host"`），
   同时保留数值编码表；新枚举值只追加，不改变旧值语义。
7. **追加式演进**：JSON schema 只增字段不改名不删字段；`schemaVersion` 仅在破坏性变更时升级。
8. **全量字段**：任何一片都必须输出该片定义的全部字段，不做“空值省略/裁剪”；
   未知用显式默认值 + `*Known=false` 表达，避免接收方把缺字段误判为 0。
9. **分片自描述**：每片都有 `toJson()`，输出独立可传输的 JSON 对象文本，带 `part`、
   `schemaVersion`；父对象用 `toJsonBody()` 内联组合，避免重复信封。
10. **单一根对象**：全部数据由 `SyncState` 统筹；分层/分类只是使用与传输视角，
    不允许在根之外再定义第二套并列的数据结构。

## 4. 聚合结构

```
SyncState                              // 唯一根对象：全局统筹，可整包或分片传输
├─ meta      : schemaVersion / revision / generatedAtMs / source
├─ server    : ServerInfo              // 监听、端口、容量、计数（服务端视角）
├─ materials : MaterialLibraryState    // 全局素材库（分类使用）
├─ lighting  : LightingLibraryState    // 全局灯光库 + 素材↔灯光关联表
└─ rooms[]   : RoomState               // 房间分类；每个房间是一个子聚合

RoomState                              // 根下的房间子对象（客户端可用单房间根）
├─ meta      : schemaVersion / revision / generatedAtMs / source
├─ room      : RoomIdentity      // 房间与会话身份
├─ media     : MediaState        // 素材名称、hash、大小、时长、播放列表位置
├─ timeline  : TimelineState     // 时间码、播放进度、速度、播放轮次
├─ control   : ControlState      // 播放模式、循环、自动播放、最近动作
├─ lightingRef : LightingRef     // 当前播放生效的灯光绑定（引用全局关联表）
├─ players[] : PlayerState       // 每个端点的音量/静音/健康/最近动作
└─ transfer  : TransferState     // 素材同步/上传下载进度（可选）
```

> **一个根对象统筹全部数据**：任何使用方只依赖 `SyncState` 及其子结构。
> 灯光库/素材库是全局分类，挂在根下，不在每个 `RoomState` 里重复；
> 房间只记录“当前生效的绑定引用”。客户端同样构造 `SyncState`（`source="client"`，
> `rooms` 只填自己所在房间），与服务端使用同一套结构。

### 4.0 序列化契约（每一片都有 toJson）

所有聚合结构（`SyncState`、`RoomState` 及其全部子结构）统一实现以下方法：

| 方法 | 返回 | 约定 |
|---|---|---|
| `toJson()` | `std::string` | 独立可传输的完整 JSON **对象**文本（UTF-8，无 BOM，以 `{` 开头），含 `part` 与 `schemaVersion` 信封，输出该片**全部字段** |
| `toJsonBody()` | `std::string` | 不含 `part`/`schemaVersion` 的字段体，供父对象内联组合 |
| `fromJson(std::string_view, std::string* error)` | `bool` | 解析完整对象或字段体；未知字段忽略，缺字段按显式默认值处理 |

- 每片都能单独走网络：例如只传 `timeline`、只传 `bindings`，接收方无需依赖其他片。
- 父对象 `toJson()` 等价于把各子片的 `toJsonBody()` 按固定 key 拼装后再加信封，
  保证“分片传输”和“整包传输”字段完全一致。
- 枚举、单位、GUID 编码规则见第 5 节，所有分片一致。
- `players[]` 的每个元素也是独立分片（`part="player"`），可单条推送。

### 4.1 RoomIdentity

| 字段 | 类型 | 说明 |
|---|---|---|
| `roomId` | uint64 | 房间号 |
| `epoch` | uint64 | 服务端轮次纪元 |
| `serverEpoch` | uint64 | 服务端进程启动标识（服务端重启检测） |
| `roomGuid` | string(GUID) | 房间 GUID（若启用） |
| `nodeId` / `host` / `port` | string / string / uint16 | 所在节点与端口（服务端视角） |

### 4.2 MediaState

| 字段 | 类型 | 说明 |
|---|---|---|
| `hasMaterial` | bool | 是否已装载素材 |
| `materialId` | string | 素材标识（本项目通常就是文件名） |
| `materialName` | string | 展示名；缺省时回退 `materialId` |
| `materialHash` | string | 内容 SHA-256 |
| `sizeBytes` | uint64 | 文件大小 |
| `durationUs` | uint64 | 总时长，0=未知 |
| `playlistIndex` | uint32 | 当前播放列表游标 |
| `playlistRevision` | uint32 | 播放列表版本 |
| `playlistEntries` | array<{materialId,materialHash}> | 可选，仅在需要完整列表时下发 |

### 4.3 TimelineState

| 字段 | 类型 | 说明 |
|---|---|---|
| `phase` | enum string | `idle/loaded/playing/paused/preparing/scheduled/stopping` |
| `playing` | bool | 是否正在播放 |
| `playbackId` | uint64 | 播放轮次 id |
| `controlRev` | uint32 | 控制版本，单调递增 |
| `positionUs` | uint64 | 当前播放位置（服务器/主播权威） |
| `durationUs` | uint64 | 冗余自 Media，便于只取 timeline 的消费者 |
| `speedPermille` | uint16 | 倍率，1000=1.0x（仅主播权威） |
| `serverMonoUs` | uint64 | `positionUs` 对应的服务器单调时钟 |
| `hostMonoUs` | uint64 | 主播域时钟（客户端本地上报时使用） |
| `nextKeyframeUs` | uint64 | 下一关键帧位置，0=未知 |
| `lastFramePtsUs` | uint64 | 最近呈现帧 PTS（内容身份） |
| `lastFramePresentServerUs` | uint64 | 该帧呈现时刻（服务器域），0=未知 |
| `sampleSeq` | uint32 | Timecode 采样序号（客户端上报时使用） |
| `presentedFrames` / `droppedFrames` | uint64 | 帧统计 |

### 4.4 ControlState

| 字段 | 类型 | 说明 |
|---|---|---|
| `mode` | enum string | `follow` / `syncLock` |
| `autoPlay` | bool | 自动播放开关 |
| `loopMode` | enum string | `sequential` / `list` / `single` |
| `lastAction` | `PlayerAction` | 最近一次控制动作 |
| `pending` | bool | 是否等待服务端/主播回执 |

`PlayerAction`：

| 字段 | 类型 | 说明 |
|---|---|---|
| `type` | enum string | `none/previous/next/play/pause/stop/seek/mute/volume/playlistLoop` |
| `value` | uint64 | 动作参数（seek 位置、音量、循环模式等） |
| `operationId` | uint64 | 客户端操作 id |
| `hostSeq` | uint64 | 主播指令序号 |
| `commandId` | uint64 | 管家→主播指令标记（v5.7+） |
| `atMs` | uint64 | 动作发生时间（Unix ms，仅用于展示排序） |
| `result` | enum string | `none/committed/rejected/timeout/duplicate` |

### 4.5 PlayerState（数组元素）

| 字段 | 类型 | 说明 |
|---|---|---|
| `sessionId` | string(GUID) | 会话 GUID |
| `slot` | uint8 | 房内槽位，255=未分配 |
| `role` | enum string | `host` / `replica` |
| `endpointGuid` | string(GUID) | 客户端实例 GUID |
| `name` / `mac` | string | 展示名 / MAC |
| `online` | bool | 连接是否在线 |
| `generation` | uint64 | 会话代际（服务端判定重连） |
| `protocolMinor` | uint8 | 协议次版本 |
| `audio.volume` | uint8 | 0..100 |
| `audio.muted` | bool | 静音 |
| `audio.known` / `audio.supported` | bool | 音量是否已知 / 是否支持逐端音量 |
| `ready` / `stopped` | bool | 就绪/停播回执 |
| `readiness.firstFrameReady` | bool | 首帧可显示 |
| `readiness.audioAvailable` | bool | 音频可用 |
| `readiness.clockQualityOk` | bool | 时钟质量合格 |
| `clientState` | enum string | `idle/connecting/handshaking/connected/ready/closing/closed` |
| `lastError` | string | 最近错误文本（无错误为空） |
| `lastAction` | `PlayerAction` | 该端最近动作 |

### 4.6 TransferState（可选聚合）

| 字段 | 类型 | 说明 |
|---|---|---|
| `state` | enum string | `idle/checking/syncing/uploading/ready/error` |
| `bytesDone` / `bytesTotal` | uint64 | 传输进度 |
| `bytesPerSec` | uint64 | 采样速率 |
| `text` | string | 面向 UI 的一句话状态 |

> 该块对应客户端 `StartupPhase`、下载速率采样与上传进度；服务端可不填。

### 4.7 LightingLibraryState（全局灯光库 + 关联表）

来源：`protocol::LightingLibrary`（`WireTypes.h:1295`，v5.2 下发条目）、
`lighting::LightingAssetStore`（`server/include/syncplayer/lighting/LightingAssetStore.h:46`
的 `LightingEntry`）、`lighting::LightingBindingStore`
（`server/include/syncplayer/lighting/LightingBindingStore.h:21` 的 `LightingBinding`）。

| 字段 | 类型 | 说明 |
|---|---|---|
| `revision` | uint64 | 灯光库/关联表版本；任一增删改后递增 |
| `entries[]` | `LightingEntry` | 灯光库列表（`.artrec` 文件及其元数据） |
| `bindings[]` | `MediaLightingBinding` | 素材 ↔ 灯光关联表（持久化 `SP-LIGHTING-MAP`） |

`LightingEntry`：

| 字段 | 类型 | 说明 |
|---|---|---|
| `entryId` | string | 灯光条目主键 |
| `name` | string | 展示名 |
| `lightingId` / `fileName` | string | 灯光文件标识 / `.artrec` 文件名 |
| `lightingHash` | string | 文件 SHA-256 |
| `sizeBytes` | uint64 | 文件大小 |
| `frameRateX100` | uint16 | 灯光帧率 ×100 |
| `universes[]` | array<uint16> | 使用的 DMX 域 |
| `totalFrames` | uint32 | 总帧数 |
| `durationUs` | uint64 | 灯光时长 |
| `mediaMaterialId` / `mediaMaterialHash` | string | 关联素材（一对一，可为空） |
| `mediaFrameRateX100` | uint16 | 关联素材帧率（视频绑定需与灯光一致） |
| `mediaKind` | enum string | `video` / `audio` |
| `timecodeOffsetUs` | int64 | 相对素材的起播点 |
| `stopPointUs` | int64 | 停止点（= 起播点 + 时长） |
| `valid` / `detail` | bool / string | 文件校验结果与说明 |
| `createdAtMs` / `updatedAtMs` | int64 | 创建/更新时间 |

`MediaLightingBinding`（关联表一行 = 一个 cue）：

| 字段 | 类型 | 说明 |
|---|---|---|
| `itemId` | string | 绑定主键 |
| `materialId` / `materialHash` | string | 素材标识与内容哈希 |
| `lightingId` / `lightingHash` | string | 灯光标识与内容哈希 |
| `timecodeOffsetUs` | uint64 | 灯光相对素材的偏移 |
| `mediaKind` | enum string | `video` / `audio` |
| `mediaFrameRateX100` | uint16 | 视频素材帧率（音频忽略） |

> 关联规则沿用现有实现：同一素材可以有多个 cue（不同 `timecodeOffsetUs`）；
> `Prepare` 只接受 `timecodeOffsetUs==0` 且（哈希一致或绑定哈希为空）的唯一绑定，
> 多义时判为歧义。JSON 只做镜像，不改变该校验语义。

### 4.8 LightingRef（房间当前生效绑定）

| 字段 | 类型 | 说明 |
|---|---|---|
| `activeItemId` | string | 当前播放使用的绑定 `itemId`，空=未绑定 |
| `activeLightingId` | string | 当前生效的灯光文件标识 |
| `activeLightingHash` | string | 当前生效的灯光内容哈希 |
| `timecodeOffsetUs` | uint64 | 当前绑定偏移 |
| `resolved` | bool | 是否解析到唯一绑定（对应 `findForPrepare`） |
| `detail` | string | 未解析/歧义/帧率不一致的原因 |

### 4.9 MaterialLibraryState（全局素材库）

来源：`ServerViewData.materials`（`server/core/ServerViewData.h:20` 的 `MaterialView`）、
`fileServer_.materials()`。

| 字段 | 类型 | 说明 |
|---|---|---|
| `revision` | uint64 | 素材库版本（`materialRevision`） |
| `materials[]` | `MaterialEntry` | 全部素材，不裁剪 |

`MaterialEntry`：

| 字段 | 类型 | 说明 |
|---|---|---|
| `materialId` | string | 素材标识（通常为文件名） |
| `materialName` | string | 展示名，缺省回退 `materialId` |
| `sha256` | string | 内容哈希 |
| `sizeBytes` | uint64 | 文件大小 |
| `durationUs` | uint64 | 时长，0=未知 |
| `inUse` | bool | 是否正被某个房间使用 |
| `online` | bool | 是否在服务端素材库在线 |

### 4.10 ServerInfo（服务端运行信息）

来源：`ServerViewData` 的监听/容量/计数部分（`ServerViewData.h:68`）。

| 字段 | 类型 | 说明 |
|---|---|---|
| `listening` | bool | 控制端口是否监听 |
| `bindAddress` | string | 绑定地址 |
| `controlPort` / `backupPort` / `filePort` / `adminPort` | uint16 | 各端口 |
| `maxRooms` / `maxHostsPerRoom` / `maxReplicasPerRoom` | uint16 | 容量上限 |
| `materialDir` | string | 素材目录 |
| `connectionCount` | uint64 | 当前连接数 |
| `sessionJoins` / `sessionJoinRejected` | uint64 | 进房成功/拒绝计数 |
| `serverEpoch` | uint64 | 服务端进程启动标识 |

## 5. JSON 线格式

### 5.1 编码规则

- 每个分片顶层固定字段：`part`、`schemaVersion`；带 `meta` 的聚合（`SyncState` / `RoomState`）
  另含 `revision`、`generatedAtMs`、`source`。
- **全量输出**：该分片定义的所有字段都必须出现，空数组、空字符串、0、false 照常输出，
  不做省略；未知语义用 `*Known=false` 表达，而不是删字段。
- `source`：`"server"` / `"client"`，标明谁是本次快照的生产者，避免合并歧义。
- GUID 一律用 `xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx` 小写字符串。
- 时间统一用整数：微秒字段以 `Us` 结尾，毫秒字段以 `Ms` 结尾。
- 枚举用字符串；读取方遇到未知字符串按“未知”处理，不报错。
- 未知字段必须忽略；缺省字段按类型零值 + `*Known=false` 处理。
- 不使用浮点数表达精确时间或 id。

### 5.2 RoomState 子对象示例

```json
{
  "part": "room",
  "schemaVersion": 1,
  "revision": 42,
  "generatedAtMs": 1764681600123,
  "source": "server",
  "room": {
    "roomId": 2,
    "epoch": 3,
    "serverEpoch": 17,
    "nodeId": "node-a",
    "host": "192.168.1.10",
    "port": 9500
  },
  "media": {
    "hasMaterial": true,
    "materialId": "demo-4k.mp4",
    "materialName": "demo-4k.mp4",
    "materialHash": "9f86d081884c7d659a2feaa0c55ad015...",
    "sizeBytes": 734003200,
    "durationUs": 60000000,
    "playlistIndex": 0,
    "playlistRevision": 5
  },
  "timeline": {
    "phase": "playing",
    "playing": true,
    "playbackId": 7,
    "controlRev": 12,
    "positionUs": 12345678,
    "durationUs": 60000000,
    "speedPermille": 1000,
    "serverMonoUs": 987654321000,
    "nextKeyframeUs": 13000000,
    "lastFramePtsUs": 12330000,
    "lastFramePresentServerUs": 987654320000,
    "sampleSeq": 128,
    "presentedFrames": 300,
    "droppedFrames": 2
  },
  "control": {
    "mode": "syncLock",
    "autoPlay": false,
    "loopMode": "list",
    "pending": false,
    "lastAction": {
      "type": "seek",
      "value": 12345678,
      "operationId": 31,
      "hostSeq": 9,
      "commandId": 0,
      "atMs": 1764681599000,
      "result": "committed"
    }
  },
  "lightingRef": {
    "activeItemId": "cue-001",
    "activeLightingId": "demo-lights.artrec",
    "activeLightingHash": "3a7bd3e2360a3d29eea436fcfb7e44c7...",
    "timecodeOffsetUs": 0,
    "resolved": true,
    "detail": ""
  },
  "players": [
    {
      "sessionId": "3f2a9c1e-7b4d-4e2a-9f10-6b8d5c2a1e77",
      "slot": 1,
      "role": "host",
      "endpointGuid": "a1b2c3d4-e5f6-4a7b-8c9d-0e1f2a3b4c5d",
      "name": "A1",
      "mac": "aa:bb:cc:dd:ee:ff",
      "online": true,
      "generation": 4,
      "protocolMinor": 9,
      "audio": { "volume": 80, "muted": false, "known": true, "supported": true },
      "ready": true,
      "stopped": false,
      "readiness": {
        "firstFrameReady": true,
        "audioAvailable": true,
        "clockQualityOk": true
      },
      "clientState": "ready",
      "lastError": "",
      "lastAction": { "type": "none", "value": 0, "atMs": 0, "result": "none" }
    }
  ],
  "transfer": {
    "state": "ready",
    "bytesDone": 734003200,
    "bytesTotal": 734003200,
    "bytesPerSec": 0,
    "text": "素材已就绪"
  }
}
```

### 5.3 根对象与灯光/素材分类示例

`SyncState` 是唯一根对象；下图示例展示全局分类（`server / materials / lighting`），
`rooms[]` 的房间结构见 5.2（此处留空表示只展示全局分类，实际输出不省略房间数据）。

```json
{
  "part": "syncState",
  "schemaVersion": 1,
  "revision": 88,
  "generatedAtMs": 1764681600123,
  "source": "server",
  "server": {
    "listening": true,
    "bindAddress": "0.0.0.0",
    "controlPort": 9500,
    "backupPort": 9501,
    "filePort": 9600,
    "adminPort": 9700,
    "maxRooms": 4,
    "maxHostsPerRoom": 1,
    "maxReplicasPerRoom": 8,
    "materialDir": "D:/SyncPlayer/materials",
    "connectionCount": 3,
    "sessionJoins": 12,
    "sessionJoinRejected": 1,
    "serverEpoch": 17
  },
  "materials": {
    "revision": 5,
    "materials": [
      {
        "materialId": "demo-4k.mp4",
        "materialName": "demo-4k.mp4",
        "sha256": "9f86d081884c7d659a2feaa0c55ad015...",
        "sizeBytes": 734003200,
        "durationUs": 60000000,
        "inUse": true,
        "online": true
      }
    ]
  },
  "lighting": {
    "revision": 12,
    "entries": [
      {
        "entryId": "lt-001",
        "name": "开场灯光",
        "lightingId": "demo-lights.artrec",
        "fileName": "demo-lights.artrec",
        "lightingHash": "3a7bd3e2360a3d29eea436fcfb7e44c7...",
        "sizeBytes": 1048576,
        "frameRateX100": 3000,
        "universes": [1, 2],
        "totalFrames": 1800,
        "durationUs": 60000000,
        "mediaMaterialId": "demo-4k.mp4",
        "mediaMaterialHash": "9f86d081884c7d659a2feaa0c55ad015...",
        "mediaFrameRateX100": 3000,
        "mediaKind": "video",
        "timecodeOffsetUs": 0,
        "stopPointUs": 60000000,
        "valid": true,
        "detail": "",
        "createdAtMs": 1764600000000,
        "updatedAtMs": 1764600000000
      }
    ],
    "bindings": [
      {
        "itemId": "cue-001",
        "materialId": "demo-4k.mp4",
        "materialHash": "9f86d081884c7d659a2feaa0c55ad015...",
        "lightingId": "demo-lights.artrec",
        "lightingHash": "3a7bd3e2360a3d29eea436fcfb7e44c7...",
        "timecodeOffsetUs": 0,
        "mediaKind": "video",
        "mediaFrameRateX100": 3000
      }
    ]
  },
  "rooms": []
}
```

> 关联表与灯光库分开列出：`entries[]` 是“灯光库里有什么”，`bindings[]` 是“哪个素材在什么时间点用哪盏灯”。
> 两者都以 `revision` 做版本；UI 可分别缓存，避免每次轮询全量。

### 5.4 分片 toJson 输出示例

每片单独传输时形如（`part` 标明类型，`schemaVersion` 固定）：

```json
{
  "part": "timeline",
  "schemaVersion": 1,
  "phase": "playing",
  "playing": true,
  "playbackId": 7,
  "controlRev": 12,
  "positionUs": 12345678,
  "durationUs": 60000000,
  "speedPermille": 1000,
  "serverMonoUs": 987654321000,
  "nextKeyframeUs": 13000000,
  "lastFramePtsUs": 12330000,
  "lastFramePresentServerUs": 987654320000,
  "sampleSeq": 128,
  "presentedFrames": 300,
  "droppedFrames": 2
}
```

```json
{
  "part": "player",
  "schemaVersion": 1,
  "sessionId": "3f2a9c1e-7b4d-4e2a-9f10-6b8d5c2a1e77",
  "slot": 1,
  "role": "host",
  "endpointGuid": "a1b2c3d4-e5f6-4a7b-8c9d-0e1f2a3b4c5d",
  "name": "A1",
  "mac": "aa:bb:cc:dd:ee:ff",
  "online": true,
  "generation": 4,
  "protocolMinor": 9,
  "audio": { "volume": 80, "muted": false, "known": true, "supported": true },
  "ready": true,
  "stopped": false,
  "readiness": { "firstFrameReady": true, "audioAvailable": true, "clockQualityOk": true },
  "clientState": "ready",
  "lastError": "",
  "lastAction": { "type": "none", "value": 0, "operationId": 0, "hostSeq": 0, "commandId": 0, "atMs": 0, "result": "none" }
}
```

```json
{
  "part": "mediaLightingBinding",
  "schemaVersion": 1,
  "itemId": "cue-001",
  "materialId": "demo-4k.mp4",
  "materialHash": "9f86d081884c7d659a2feaa0c55ad015...",
  "lightingId": "demo-lights.artrec",
  "lightingHash": "3a7bd3e2360a3d29eea436fcfb7e44c7...",
  "timecodeOffsetUs": 0,
  "mediaKind": "video",
  "mediaFrameRateX100": 3000
}
```

分片 `part` 取值表：

| part | 对应结构 |
|---|---|
| `syncState` | 唯一根对象 |
| `room` | 根下的房间子对象 |
| `serverInfo` | `ServerInfo` |
| `materialLibrary` | `MaterialLibraryState` |
| `materialEntry` | `MaterialEntry` |
| `roomIdentity` | `RoomIdentity` |
| `media` | `MediaState` |
| `timeline` | `TimelineState` |
| `control` | `ControlState` |
| `playerAction` | `PlayerAction` |
| `lightingRef` | `LightingRef` |
| `player` | `PlayerState` |
| `transfer` | `TransferState` |
| `lightingLibrary` | `LightingLibraryState` |
| `lightingEntry` | `LightingEntry` |
| `mediaLightingBinding` | `MediaLightingBinding` |

## 6. 生产与消费

### 6.1 归属

| 数据块 | 权威来源 | 说明 |
|---|---|---|
| `room` / `media` / `timeline` | 服务端（房间镜像） | 客户端本地视图可复用同一结构，但 `source="client"` |
| `control.lastAction` | 服务端命令处理 | 客户端本地动作可先乐观写入，收到回执后覆盖 |
| `players[].audio` | 服务端会话表 | 客户端上报 `PortVolumeReport` 后刷新 |
| `players[].readiness/health` | 客户端 | 客户端自报；服务端只透传 |
| `transfer` | 客户端 | 服务端不填 |
| `lighting.entries` | 服务端（灯光库） | `LightingAssetStore`（`lighting/index.json` v2）；客户端只读 |
| `lighting.bindings` | 服务端（关联表） | `LightingBindingStore`（`SP-LIGHTING-MAP`）；客户端只读 |
| `room.lightingRef` | 服务端 | 按当前素材/hash 解析绑定，与 `Prepare` 校验语义一致 |

### 6.2 适配器（新增，不改旧结构）

- 客户端：`PlayerStateSnapshotBuilder` 从
  `QtMultimediaPlayerRuntime`（音量/静音/错误/传输）
  + `playerStatus()`（`PlayerPortStatus`）
  + `controller()`（phase / playlist / 控制版本）
  组装 `RoomState`。
- 服务端：`RoomStateMapper` 从 `ServerViewData` + `RoomSnapshot` + `ServerSessionInfo`
  组装 `RoomState`；`LightingStateMapper` 从 `LightingAssetStore` + `LightingBindingStore`
  组装 `LightingLibraryState` 并解析 `room.lightingRef`；均为纯函数，不持有服务器对象。
- UI：
  - 服务端 UI 逐步以 `RoomState` 作为表格数据源，替代 `ServerViewData` 的分散字段。
  - 客户端 UI（Android/桌面）用 `RoomState.timeline` + 自己的 `players` 条目渲染状态文本。
- HTTP：
  - 新增 `/api/v1/state`（完整 `SyncState` 根对象）、
    `/api/v1/rooms`（房间列表 + 每房 `RoomState` 摘要）、
    `/api/v1/rooms/{roomId}`（完整 `RoomState`）、
    `/api/v1/rooms/{roomId}/players`（仅 `players`）、
    `/api/v1/materials`（`MaterialLibraryState`）、
    `/api/v1/lighting`（`LightingLibraryState`：灯光库条目 + 素材关联表）。
  - 仅替换 `ServerCore.cpp:762` 的占位 handler 中匹配 `/api/v1/` 的分支，
    其余路径仍返回 404，行为不变。

### 6.3 更新方式

- **整包也是全量**：`SyncState`/`RoomState::toJson()` 必须包含全部分片与全部字段，
  不因值为 0/空就省略；接收方可直接落库或渲染。
- **分片可独立推送**：每个分片带 `part` + `revision`，可单独传输与合并；
  合并键为 `(roomId, sessionId, part, revision)`。
- 体积参考：单玩家 ~0.6KB、房间 ~2KB；灯光库随条目数增长，
  首次按 `revision` 全量拉取，之后按分片增量刷新（分片内容仍是全量字段）。
- 推送频率 1~2 Hz 或“变化时”，不跟随视频帧。
- 局部更新只是传输粒度，不引入第二套字段定义。

### 6.4 分层 / 分类使用

- **根层（全局把控）**：`SyncState` 是唯一入口；服务端与客户端各构建一份，
  `revision` 单调递增，UI 页面持有根或根引用。
- **分类层**：`server / materials / lighting / rooms` 四类，分别服务设置页、
  素材库、灯光页、房间页；分类之间不交叉读取。
- **分片层**：房间子对象、`players[]`、`lighting.entries[]`、`lighting.bindings[]`
  可单独渲染或单独请求。
- **读取规则**：只允许“自根向下取值”；控制写入仍走现有命令/消息，不通过状态对象回写。
- **传输规则**：整包用 `syncState.toJson()`；任一层/片用各自 `toJson()`；
  接收端按 `part` 合并到根上对应的位置。
- **客户端**：只填自己所在房间与本地 `transfer`，其余分类给出空数组/默认值，
  结构保持全量一致。

## 7. 兼容性策略（不破坏现有结构）

1. **协议层零改动**：`WireTypes.h` 的消息、字段、版本号不动；JSON 只用于管理面/UI。
2. **新增独立模型库**：建议 `model/`（纯 C++，仅依赖 `protocol` 的类型别名与枚举），
   JSON 编解码放在 `model/` 内的 Qt 适配文件，避免让 `protocol` 依赖 Qt，也避免
   `server` 反向依赖 `sdk`。
3. **`ServerViewData` 不动**：映射器只读它；UI 迁移完成前两套并存。
4. **UI 控件不动**：只替换数据来源；旧的 `updateVolumeCell`、状态文本函数等可以保留，
   后续按需删除。
5. **信号槽兼容**：新增 `void playerStateChanged(const RoomState&)`，
   现有 `clientStateChanged` / `playbackStateChanged` / `portVolumeChanged` 保持不变。
6. **JSON 演进**：只追加字段；`schemaVersion` 仅在破坏性变更时 +1；读取方忽略未知字段。
7. **回滚开关**：编译期或环境变量开关（如 `SYNC_PLAYER_STATE_JSON=0/1`）控制新对象是否
   参与 UI/HTTP；关闭即回到现有路径。

## 8. 修改步骤

### P0 字段字典与枚举约定（文档）

- 固化第 4 节的字段、单位、枚举字符串与映射表。
- 输出“旧字段 → 新字段”对照（见第 9 节），确认没有语义丢失。
- 验收：评审通过，字段命名不再变动。

### P1 模型与 JSON 编解码（新增，不改旧代码）

- 新增 `model/include/syncplayer/model/RoomState.h`：第 4 节的值对象（纯 C++），
  **每个结构**声明 `toJson()` / `toJsonBody()` / `fromJson()`。
- 新增 `model/include/syncplayer/model/JsonWriter.h` + `model/src/RoomStateJson.cpp`：
  提供分片信封与字段输出；`toJson()` = 信封 + `toJsonBody()`，
  父对象通过子片 `toJsonBody()` 组合。
- CMake：新增 `sp_model`（INTERFACE）与 `sp_model_json`（STATIC，链接 Qt5::Core）；
  现有 target 只在需要处 `target_link_libraries` 追加，不改源文件。
- 验收：每个分片单独 `toJson`→`fromJson` 往返一致；全量字段（含 0/false/空数组）均出现；
  未知字段忽略、未知枚举不失败；父对象整包与分片组合结果一致。

### P2 服务端适配器与 HTTP v1

- 新增 `server/core/RoomStateMapper.h/.cpp`：`RoomState mapRoomState(const ServerViewData&, roomId)`。
- 新增 `server/core/LightingStateMapper.h/.cpp`：
  `LightingLibraryState mapLighting(const LightingAssetStore&, const LightingBindingStore&)`，
  并按当前素材解析 `room.lightingRef`。
- 新增 `server/core/SyncStateMapper.h/.cpp`：把 `ServerViewData`、素材库、灯光库组装成
  唯一根 `SyncState`（`server / materials / lighting / rooms`）。
- 新增 `server/core/RoomStateJsonEndpoint`（或直接在 Web UI handler 中调用 mapper）。
- 在 `ServerCore.cpp:762` 的 handler 中增加 `/api/v1/...` 分支；其它路径保持 404。
- 验收：`GET /api/v1/state`、`/api/v1/rooms/2`、`/api/v1/materials`、`/api/v1/lighting`
  返回第 5 节结构；旧路径行为不变；现有 Qt UI 不受影响。

### P3 客户端适配器

- 新增 `player/src/SyncStateSnapshot.cpp`：
  从 `QtMultimediaPlayerRuntime` 组装客户端 `SyncState`（`source="client"`）：
  `materials` 来自 `FileClient`，`lighting` 来自已缓存的 `LightingLibrary`，
  `rooms` 只填自己所在房间，`server` 用默认/未知值。
- 在运行时增加只读接口（不改变现有信号）：`SyncState snapshot() const`。
- 客户端状态文本改为读 `SyncState.rooms[0]` 的字段；旧的拼接逻辑保留到最后一步删除。
- 验收：Android 真机状态文本、音量/静音显示与现有行为一致；JSON 与界面一致。

### P4 UI 迁移

- 服务端 `ServerWindow` 持有根 `SyncState`，按分类分发：设置页读 `server`，
  房间/会话表读 `rooms`；先迁移音量列、静音列、状态列。
- 服务端素材库/灯光页：`AssetLibraryPage`、`LightingStudioController` 的灯光列表与
  “素材↔灯光关联”改读 `LightingLibraryState`，逐步替换直接访问 store 的展示逻辑。
- 客户端 `AndroidPlayerWindow`：状态条改读 `RoomState.timeline` 与 `players[0]`；
  灯光状态只需展示 `room.lightingRef`（当前绑定/未绑定/歧义）。
- 验收：所有列/文本与迁移前逐项对比一致；删除已无引用的旧拼装函数。

### P5 校验、性能与回滚

- 增加 golden JSON 快照测试（服务端/客户端各一份）。
- 兼容性测试：旧读取方忽略新字段；新读取方对缺省字段使用 `*Known=false`。
- 性能：单分片序列化 < 1ms、单分片 < 1KB；房间整包 < 4KB；1~2 Hz 推送无抖动。
- 回滚：关闭开关即恢复旧路径；新旧双写对比一周无差异后移除旧路径。

## 9. 字段映射表（现有 → 聚合）

| 聚合字段 | 现有来源（客户端） | 现有来源（服务端） |
|---|---|---|
| `media.materialId` | `FileClient` 素材条目 / 当前播放素材 | `MaterialView.materialId`、`RoomSnapshot.materialId` |
| `media.materialName` | 本地素材文件名 | `MaterialView.materialId`（缺省回退） |
| `media.materialHash` | `FileClient` 条目 | `MaterialView.sha256`、`RoomSnapshot.materialHash` |
| `media.sizeBytes` | `FileClient` 条目 | `MaterialView.sizeBytes`、`RoomView.materialSizeBytes` |
| `media.durationUs` | `PlayerPortStatus.durationUs` | 由 `RoomSnapshot` + 素材信息推导（可为 0） |
| `timeline.phase/playing/playbackId/controlRev` | `PlaybackController.phase()`、`PlayerPortStatus.state` | `RoomView.phase/playing`、`RoomSnapshot` |
| `timeline.positionUs` | `PlayerPortStatus.positionUs` | `RoomSnapshot.positionUs` |
| `timeline.speedPermille` | 主播本地倍率（`HostPlaybackSnapshot` 同源） | `HostPlaybackSnapshot.speedPermille` |
| `timeline.serverMonoUs` | `Timecode.serverMonoUs` | `RoomSnapshot.serverMonoUs` |
| `timeline.*Frames` | `PlayerPortStatus.presented/droppedFrames` | `Timecode.presented/droppedFrames` |
| `control.mode` | `PlaybackController` 播放模式 | `HostPlaybackSnapshot.playbackMode` |
| `control.loopMode` | `PlaybackController.mirrorPlaylistLoop()` | `RoomSnapshot.playlistLoop` |
| `control.autoPlay` | 控制器配置 | `RoomSnapshot.autoPlay` |
| `control.lastAction` | 本地命令（`CommandType` + `operationId/hostSeq`） | `ControlEvent` / `HostCommand` |
| `players[].audio` | `QtMultimediaPlayerRuntime.volume()/muted()` | `SessionView.volume/muted/volumeKnown/volumeSupported` |
| `players[].ready/stopped` | `Ready`/`Stopped` 回执 | `RoomMemberInfo.ready/stopped` |
| `players[].readiness` | `PlayerPortStatus.firstFrameReady/audioAvailable/clockQualityOk` | 透传客户端上报 |
| `players[].online/generation` | 连接状态 | `SessionView.online/generation` |
| `transfer.*` | `StartupPhase`、下载速率、上传进度 | 不填 |
| `server.*` | 不填 | `ServerViewData` 监听/容量/计数 |
| `materials.*` | `FileClient` 素材库 | `MaterialView` / `fileServer_.materials()` |
| `lighting.revision` | 灯光库/关联表本地缓存版本 | `LightingAssetStore` / `LightingBindingStore` 变更计数 |
| `lighting.entries[]` | `protocol::LightingLibrary` 缓存 | `LightingAssetStore::entries()`（`LightingEntry`） |
| `lighting.bindings[]` | 不填（只读缓存） | `LightingBindingStore::entries()`（`LightingBinding`） |
| `room.lightingRef` | 当前素材对应的本地绑定缓存 | `findForPrepare` / 绑定表解析结果 |

## 10. 风险与待确认

1. **双权威**：服务端镜像与客户端上报可能短暂不一致。约定 `source` + `revision`，
   控制类字段以服务端为准，音量以服务端会话表为准，健康类以客户端为准。
2. **时钟域**：`serverMonoUs` / `hostMonoUs` / 本地 steady 必须分开命名，
   禁止在 UI 中相互比较；展示时统一换算到服务器域。
3. **素材名称**：当前服务端 `MaterialView` 没有独立展示名，短期回退 `materialId`；
   若后续需要中文展示名，只追加字段，不改已有字段。
4. **速度**：只有主播有权威倍率，分播本地倍率不参与同步；JSON 中仍输出分播自己的值，
   但消费方须结合 `role` 判断。
5. **UI 类型**：服务端 UI 是 Qt Widgets，Web UI 走 HTTP；两者共用同一 JSON/结构，
   Qt 侧直接复用结构体，Web 侧用 JSON，不重复定义字段。
6. **性能**：全量对象 1~2 Hz 足够；若未来需要更高频，仅推送 `timeline` 子对象。
7. **灯光关联多义**：同一素材可有多个 cue；JSON 只镜像关联表，`Prepare` 仍按
   `timecodeOffsetUs==0` + 哈希匹配做唯一性校验，歧义时 `lightingRef.resolved=false`
   并在 `detail` 给出原因，不在展示层“猜”绑定。
8. **帧率一致性**：视频素材与灯光帧率不一致的绑定在现有实现中保留但会被拒绝；
   JSON 原样输出 `mediaFrameRateX100` / `frameRateX100`，不在序列化时过滤。
9. **灯光库的全局性**：不要塞进每个 `RoomState`，否则 N 个房间重复 N 份；
   统一走 `SyncState.lighting` 或 `/api/v1/lighting`，用 `revision` 做增量。

待确认：

- 是否需要在 `RoomState` 中内置完整播放列表（P1 先只放游标与版本）。
- 客户端 UI 是否需要显示 `transfer`（素材同步进度）在同一个对象里，还是独立状态。
- 灯光库是否需要在房间级接口内联完整 `entries`（当前设计为全局接口 + 房间只带 `lightingRef`）。
- HTTP v1 的鉴权方式是否沿用现有管理端口策略（本次不改变）。

## 11. 验收标准

1. `RoomState` 一份定义同时被客户端与服务端引用，且不依赖 Qt（JSON 适配除外）。
2. 第 9 节映射表中的每个字段都有唯一来源，无重复权威。
3. 每个分片都具备 `toJson()` / `toJsonBody()` / `fromJson()`；单独传输与整包传输字段一致；
   全量字段（含 0/false/空数组/空字符串）均输出；往返结果与原对象一致；
   未知字段/未知枚举不导致失败。
4. 现有二进制协议、`ServerViewData`、Qt UI 行为在迁移前保持不变。
5. `/api/v1/rooms/{roomId}` 返回第 5 节结构，旧 404 路径行为不变。
6. Android 真机与服务端 UI 的素材名、时间码、进度、音量、静音、速度、控制状态与动作
   均从该对象读取，逐项与迁移前一致。
7. `SyncState.lighting` 能完整表达灯光库列表与“素材↔灯光关联表”（含 cue 偏移、
   媒体类型、帧率、哈希），关联校验语义与现有 `Prepare` 行为一致。
8. 全局只有 `SyncState` 一个根对象；所有 UI 页面与接口从根向下按分类取值，
   根之外不存在并列的数据结构；整包与分片传输可互相还原。
