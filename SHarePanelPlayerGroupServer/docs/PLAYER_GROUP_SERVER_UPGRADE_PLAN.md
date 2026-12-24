# 播放器分组服务器能力提升：可行性审核与分阶段方案

> 版本：v1.0（2026-12-23）
> 关联文档：`docs/PLAYER_GROUP_SERVER_PLAN.md`（v1.7，步骤 1–7 已完成）
> 审核对象：`D:/CodeBudd/SHarePanelPlayerGroupServer` 及共享 `SharePanelClientSdk` / `SharePanelServerSdk`
> 目标能力：① 所有播放器（主播 + 分播）状态监控；② 数据转发增强；③ 播放画面显示；④ 内设多个房间管理器（分组）管理不同房间（分组）

---

## 1. 可行性审核结论（先给结论）

| 需求 | 可行性 | 现状定位 | 关键约束 / 条件 |
|---|---|---|---|
| 所有播放器状态监控 | **可行，需新增上报协议与查询面** | 状态字段、两层心跳、ACK、健康判定已具备；无集中查询/告警接口 | 需定义 `player.status.report` 业务载荷与 `PlayerStatusMonitor`；复用现有 `GroupRecoverySession` 心跳和 `player.command.ack` |
| 数据转发增强 | **可行，需扩展消息类型与路由** | `group.data.req/deliver` + `BusinessPayload(Json)` 控制命令与跨组上行已打通 | 现只转发控制命令/ACK；单条数据负荷上限 `maxPayloadBytes=262144`；需新增状态/帧分流、单播与订阅、控制口鉴权 |
| 播放画面显示 | **有条件可行，需新增播放器端画面源** | 目标仓库与 `apps/sharepanel-player` 均无 UI/视频/抓帧能力；`av.cmd.snapshot` 仅为空转命令码 | 分组服务器无法凭空产生画面；播放器必须提供画面源（抓屏/解码首帧/测试卡），经缩略图或视频流回传后在 Web 画面墙显示 |
| 内设多个房间管理器（分组） | **可行，推荐「每房间独立上联句柄」** | 核心 `RoomPlaybackService` / `SessionService` / `SqliteRoomStateStore` 原生按 `RoomId` 支持多房间；生产入口硬编码单 `groupId` + `roomId=1` | 上层 `group_servers` 有 `UNIQUE(group_id)`；**不需要改上层**：每个房间/分组各持一个 `IntermediateServerHandle` 与独立管理端上联连接，仍满足每组仅一个提升连接 |

**总体结论：四项均可落地，无需推翻现有分布式控制架构；建议按「房间管理器 → 状态监控 → 数据转发 → 画面显示 → 多分组同进程」顺序分阶段实施，每阶段独立可测、可回滚。**

---

## 2. 现有资产盘点（复用优先）

### 2.1 已具备、直接复用

| 能力 | 文件 / 符号 | 说明 |
|---|---|---|
| 多房间核心状态机 | `core/include/syncplayer/room/RoomPlaybackService.h`、`RoomActor.h`、`RoomState.h` | `std::map<RoomId, std::unique_ptr<RoomRuntime>> rooms_`，`roomStatusViews()`、`metrics()`、`ensureRoom()`、`onTick()` 逐房间推进 |
| 多房间会话与心跳 | `core/include/syncplayer/session/SessionService.h`、`SessionRegistry.h`、`HeartbeatScheduler.h` | `SessionKey{roomId,role,sessionId}`，逐房间 `SessionRegistry` + XOR 心跳轮次（legacy 二进制面） |
| 按房间持久化 | `core/src/storage/SqliteRoomStateStore.cpp`、`MemoryRoomStateStore.cpp` | `room_state(room_id PRIMARY KEY, revision, epoch, payload BLOB)`，CAS fencing |
| 房间灯光配置 | `RoomPlaybackService::loadLightingConfigs()` | 已支持配置中 `rooms` 数组，每个条目含 `roomId` |
| SDK 连接状态与心跳 | `SharePanelClient/include/SharePanel/SDK/GroupRecovery.h` | `GroupConnectionStatus{state,failure,error,consecutiveFailures,lastTransitionMs,groupServerHost/Port,reconnectAttempts}`、`GroupRecoverySession`、`group.server.report` |
| 播放器运行态 | `src/player/PlayerEndpoint.h:36-57` | `PlayerPlaybackState{groupId,primaryGuid,epoch,playbackId,controlRev,hostSeq,startAtHostMonoUs,cardId,action,params,avUnitId,avEvent,avValue,avAction,avApiName,prepared,playing,appliedEvents,rejectedEvents,lastError}` |
| 命令模型与编解码 | `src/control/PlayerCommandModel.*`、`PlayerCommandCodec.*`、`CommandArbiter.*`、`AvEventCodec` | 16 张 `av.cmd.*` 卡片，`player.command / event / ack / group.command.ack`，`BusinessPayload(Json)` |
| 分组服务器统计 | `SharePanelServerSdk.h:441-458` | `IntermediateServerStats{groupId,clientCount,memberCount,groupDeliveries/Failures,uplinkConnected,...}`、`IntermediateServerHandle::stats()` |
| 非覆盖式数据观察 | `SharePanelServerSdk.h:464-478` | `setDataObserver()` / `setUplinkDataObserver()` / `sendTo()` / `broadcast()`，保留内置分组协议 |
| Web 控制台骨架 | `SHarePanelLightShowServer/web/WebServer.{h,cpp}` | `QHttpServer` + WebSocket 推送 + 静态页 + `/api/status|state|queues|logs|control`（可移植简化版） |
| 文件/负荷传输 | `SharePanelClient/include/SharePanel/File/FileTransferCodec.h`、`Core/BusinessPayloadCodec.h`、`Net/TcpFrame` | 分片、CRC、位图、断点续传；可作为画面帧分片或媒体文件下发基础 |

### 2.2 明确缺口

1. **状态监控不可查询**：`roomStatusViews()` / `metrics()` / `IntermediateServerStats` 只在进程内与单测中使用；无周期状态上报协议、无 HTTP/WS 查询面、无告警、无主播放器 failover。
2. **数据转发类型单一**：仅 `player.command` 与 ACK；控制口 `--control-port` 明文无鉴权；`main.cpp` 只调用 `broadcast()`，未用 `sendTo()` 定向单播；无状态/帧分流与订阅机制。
3. **画面显示完全空白**：`CMakeLists.txt` 仅 `Qt6 Core Network`，两个入口均 `QCoreApplication`；无 Widgets/QML/Multimedia/截图/帧传输；`av.cmd.snapshot` 无实际抓帧动作。
4. **单进程单分组**：`apps/player-group-server/main.cpp` 只构造一个 `GroupServerEmbedOptions embed`、`CommandArbiter(..., groupId, 1)` 硬编码 `roomId=1`；多分组靠多进程（如 1002/1003 分别启动）。

---

## 3. 目标架构

### 3.1 分层与角色边界（保持分布式控制隔离）

```text
上层服务器 sharepanel-node (19600, PostgreSQL)
   │  管理端提升注册（每房间/分组各自一条上联，group_servers 绑定）
   │  group.auth.resp → groupServerHost/Port/dispatchToken
   │
┌──┴──────────────────────────────────────────────────────────────────┐
│ sharepanel-player-group-server（可承载 1..N 个 RoomManager）          │
│                                                                      │
│  RoomManagerRegistry（groupId → RoomManager）                         │
│   ├─ RoomManager(1002, roomId=1)                                      │
│   │    ├─ IntermediateServerHandle (clientPort=19604, token=...)      │
│   │    ├─ RoomPlaybackService + SessionService（核心多房间状态机）     │
│   │    ├─ CommandArbiter(1002, roomId) + CommandAckCollector          │
│   │    ├─ PlayerStatusMonitor（主播/分播状态表 + 告警）                │
│   │    ├─ FrameRelay（画面帧缓存 + 订阅分发）                          │
│   │    └─ DataRouter（kind 分流 / 单播 / 跨房间隔离）                  │
│   └─ RoomManager(1003, roomId=2) ...                                  │
│                                                                      │
│  ControlPlane（token 鉴权，player.command / player.status.query /      │
│               player.frame.subscribe，行分隔 JSON）                   │
│  MonitorWeb（HTTP + WebSocket：/api/rooms、/api/players、/画面墙）      │
└───────────────┬──────────────────────────────┬───────────────────────┘
                │ group.data.deliver / broadcast│
     ┌──────────┴──────────┐          ┌─────────┴──────────┐
     │ 主播放器 (primary=1) │  ...     │ 分播放器 (replica)  │
     │ PlayerEndpoint +     │          │ PlayerEndpoint +    │
     │ IPlaybackFrameSource │          │ IPlaybackFrameSource│
     └─────────────────────┘          └────────────────────┘
```

**关键设计决策**

- **D1：不修改上层 `group_servers UNIQUE(group_id)`**。每个 `RoomManager` 使用各自分组的管理端账号上联一条独立连接（如 1002→`player-gs-mgmt`、1003→`player-gs-mgmt-1003`），上层看到的仍是「每组一个提升的分组服务器」。避免侵入公共数据库与注册协议。
- **D2：`groupId` 与 `roomId` 显式映射**。配置 `rooms[]` 中每项含 `groupId`、`roomId`、`clientPort`、`dispatchToken`、`account/password/guid`、`primaryGuid`、`unitId`、`controlToken`；旧单 `groupId` 配置自动转换为 1 项 `rooms[]`（`roomId=1`），100% 向后兼容。
- **D3：核心 `RoomPlaybackService` / `SessionService` 选择「每 RoomManager 独立实例」**。虽然核心库支持多 `RoomId`，但独立实例可直接复用现有 `roomId=1` 单测与 E2E，避免把 legacy 二进制面与 SDK 面混用；`room_state` 按 `roomId` 分表/分库键隔离。
- **D4：控制关系严格隔离**。一个 `RoomManager` 只仲裁本 `groupId` 的 `deviceAddress`；跨组仅允许监控视图经上层管理端权限上报，不允许跨组直接控制设备（延续现有 AV-14 断言）。
- **D5：画面链路插件化**。播放器端定义 `IPlaybackFrameSource`，默认 `StatusCardFrameSource`（生成含素材 ID/时间码/状态的测试卡帧），后续可替换为真实抓屏/解码器实现；Web 画面墙不依赖真实媒体解码即可先跑通。

---

## 4. 分项详细设计

### 4.1 播放器状态监控

**新增模型 `src/control/PlayerStatusModel.h/.cpp`**

```cpp
struct PlayerStatusSnapshot {
    std::string guid, account, name;
    std::uint32_t groupId, roomId;
    bool primary = false;
    std::string connState;        // Ready / Degraded / Connecting / ...
    std::string failure;          // None / Unreachable / Unresponsive
    std::int64_t lastSeenUs = 0;
    bool prepared = false, playing = false;
    std::string cardId, action, materialId, lastError;
    std::uint64_t epoch = 0, playbackId = 0, controlRev = 0, hostSeq = 0;
    std::int64_t positionUs = 0, startAtHostMonoUs = 0;
    int avUnitId = 0, avEvent = 0, avValue = 0;
    std::uint64_t appliedEvents = 0, rejectedEvents = 0;
    std::string frameSource;      // none / status-card / screen / decoder
    double fps = 0.0;
};
```

**协议（均包在 `BusinessPayload(Json)` 内，沿用 `SPGROUP1\n` + 4 字节长度）**

| kind | 方向 | 频率 | 内容 |
|---|---|---|---|
| `player.status.report` | 播放器 → 分组服务器 | 2s（可配）+ 状态变化即报 | `PlayerStatusSnapshot` + `schemaVersion=1` |
| `player.status.resp` | 分组服务器 → 播放器 | 每次上报 | `ok` / `serverTimeUs` |
| `player.status.query` | 监控端 → 控制口 / HTTP | 按需 | `groupId` / `roomId` / `guid` |
| `player.status.view` | 分组服务器 → 监控端 | 查询应答 / 1s WebSocket 推送 | `{groupId, roomId, primaryGuid, members:[PlayerStatusSnapshot], stats:IntermediateServerStats, alarms:[...]}` |
| `player.alarm` | 分组服务器 → 控制口/Web | 事件触发 | `code`（`PRIMARY_OFFLINE`/`REPLICA_OFFLINE`/`HEARTBEAT_TIMEOUT`/`ACK_FAIL_RATE`/`UNIT_MISMATCH`）、`severity`、`guid`、`sinceUs` |

**`PlayerStatusMonitor`**（`src/control/PlayerStatusMonitor.h/.cpp`）
- 以 `guid` 为键维护 `PlayerStatusSnapshot` 表；与 `GroupRecoverySession` 心跳、`player.command.ack` 的 `applied/rejected` 关联，超 `statusTimeoutMs`（默认 6s）标为 `offline`。
- 汇总 `RoomPlaybackService::roomStatusViews()` 与 `IntermediateServerHandle::stats()` 生成 `RoomStatusView`。
- **主播下线策略（用户已确认：通知分播 + 等待新主播）**：主播状态上报超时（默认 6s，`--status-timeout-ms`）后，`PlayerStatusMonitor` 边沿触发 `PRIMARY_OFFLINE` 告警并向房间内广播 `player.primary.offline`（`policy="wait-for-new-primary"`）；分播进入等待态，不自动提升，拒绝旧同步事件；房间管理端在等待期间拒绝新的 `player.command`（`primary offline, waiting for new primary`）。当新主播（或原主播恢复）以 `primary=true` 上报状态时，广播 `player.primary.online` 并将 `deviceAddress` 更新为 `groupId/新主播guid`，恢复正常仲裁与同步。不修改上层 `client_accounts.group_role` / `is_primary`。

### 4.2 数据转发增强

**`DataRouter`（每 RoomManager 一个）**

| 消息 kind | 处理路径 |
|---|---|
| `player.command`（JSON / Modbus 十六进制） | `PlayerCommandCodec::decodeRequest` → `CommandArbiter::arbitrate` → `broadcast` 或 `sendTo(targetGuid)`（新增 `scope=single`）→ `CommandAckCollector` |
| `player.command.event` | 播放器接收，校验 `groupId/primaryGuid/controlRev/unitId` → 更新 `PlayerPlaybackState` |
| `player.command.ack` | `PlayerStatusMonitor::noteAck()` + `CommandAckCollector::record()` → `group.command.ack` |
| `player.status.report / resp` | `PlayerStatusMonitor::onReport()`，不广播 |
| `player.frame.offer / request / chunk` | `FrameRelay`：帧元数据 → 订阅端按需拉取；分片复用 `TcpFrame` / `FileBlockCodec` 思路，单块 ≤ 64KB |

- **控制口鉴权**：复用现有 `group_servers` 管理端凭据或新增 `--control-token`（HTTP `Authorization: Bearer` 与控制口首行 `auth` 帧），拒绝未授权连接下发命令；默认仅允许 `127.0.0.1` 与已配置管理网段。
- **跨房间转发**：默认关闭；仅 `player.status.view` 聚合视图可经 `setUplinkDataObserver` 上报上层管理端，不转发设备控制帧。

### 4.3 播放画面显示

**可行性分层（按依赖从轻到重）**

| 层 | 方案 | 依赖 | 画面来源 | 建议 |
|---|---|---|---|---|
| P1 | 缩略图快照 + Web 画面墙 | 仅 Qt6 Core/Network（JPEG 编码可用轻量库或 Qt6 Gui `QImage`） | `IPlaybackFrameSource` 默认 `StatusCardFrameSource`；可选平台抓屏/解码首帧 | **第一阶段实现** |
| P2 | 真机画面抓取 | Windows GDI/PrintWindow、Linux X11/Wayland、Android MediaProjection（需前台服务与用户授权） | 真实播放器窗口/屏幕 | 按平台逐一接入 |
| P3 | 实时视频流（RTSP/HLS/WebRTC） | ffmpeg / GStreamer / 媒体播放器 SDK（此前排除的 SuperPlayer Engine） | 解码帧推流 | 后续评估，不在本期 |

**P1 链路设计**
1. 播放器 `apps/sharepanel-player` 新增可选 `--preview [status-card|screen|decoder]`、`--preview-fps`（默认 1）、`--preview-width/height`（默认 320×180）。
2. `IPlaybackFrameSource::grab()` 返回 `{width, height, format, bytes, capturedUs}`；编码为 JPEG（单帧约 10–30KB，远低于 262144 字节负荷上限），封装 `player.frame.offer{frameId,width,height,size,sha256,groupId,roomId,guid}` + `player.frame.chunk{frameId,index,total,data}` 上报。
3. `FrameRelay` 按 `frameId` 缓存最新一帧（每播放器 1 帧，LRU 上限可配），Web 订阅端通过 `player.frame.subscribe` 接收 `player.frame.deliver` 并以 `<img>`/Canvas 展示，形成「房间画面墙」。
4. 无真实媒体时显示状态卡（素材 ID、房间/分组、播放状态、时间码、音量、unitId），用于全链路验证与无头服务器验收。

**风险与边界**：Android 后台截图权限与 Privacy 限制、Linux headless 无 DISPLAY、带宽与帧率必须严格限流、真实媒体解码器许可待确认。

### 4.4 多房间管理器（分组）

**配置示例（向后兼容旧单 `groupId`）**

```json
{
  "rooms": [
    {
      "roomId": 1, "groupId": 1002, "clientPort": 19604, "controlPort": 19602,
      "dispatchToken": "player-gs-token",
      "account": "player-gs-mgmt", "password": "player-gs-secret", "guid": "guid-player-gs-mgmt",
      "centerHost": "127.0.0.1", "centerPort": 19600, "centerClientHost": "192.168.1.13",
      "dbDriver": "postgres", "pgDb": "sharepanel", "stateDb": "/home/xong/spgs-data/state-1002.db",
      "primaryGuid": "guid-primary-player", "unitId": 2,
      "controlToken": "..."
    },
    {
      "roomId": 2, "groupId": 1003, "clientPort": 19614, "controlPort": 19612,
      "dispatchToken": "player-gs-token-1003",
      "account": "player-gs-mgmt-1003", "password": "player-gs-secret-1003",
      "guid": "guid-player-gs-mgmt-1003",
      "stateDb": "/home/xong/spgs-data/state-1003.db",
      "primaryGuid": "guid-primary-player-1003", "unitId": 3
    }
  ],
  "monitor": { "webPort": 19610, "statusIntervalMs": 2000, "frameMaxFps": 1 }
}
```

- `RoomManagerRegistry` 按 `groupId` 与 `roomId` 双索引；启动时为每个房间创建独立 `IntermediateServerHandle`、`ControlPlane`、`CommandArbiter`、`PlayerStatusMonitor`、`FrameRelay`。
- `MonitorWeb`（HTTP/WebSocket）聚合所有房间视图，提供 `/api/rooms`、`/api/rooms/{groupId}/players`、`/api/rooms/{groupId}/status`、`/ws/monitor`（1s 推送）、`/` 画面墙页面。
- 停止时按逆序 `notifyOffline()` → 关闭控制口/Web → 停房间 handle，确保上层停止派发。

---

## 5. 分阶段实施步骤（续现有方案步骤 7）

| 步骤 | 名称 | 交付内容 | 验收标准 |
|---|---|---|---|
| **8** | 房间管理器抽象与多房间配置（**已完成**） | `RoomManager`、`RoomManagerRegistry`、`rooms[]` 配置解析（兼容旧单组）、逆序优雅退出 | 旧单组配置行为不变；13/13 ctest + 42/42 现有回归通过；2 个房间可同时启动并互不干扰 |
| **9** | 播放器状态监控 | `PlayerStatusModel`、`player.status.report/resp/view/alarm`、`PlayerStatusMonitor`、控制口 `player.status.query` | 1 主 2 分播上报周期状态；Web/控制口可查所有播放器在线、角色、epoch/rev、applied/rejected；分播掉线 6s 内告警 |
| **10** | 数据转发增强与安全 | `DataRouter` 多 kind 分流、`scope=single` 单播、帧分片、控制口 `--control-token` 与来源 allowlist | 单播仅目标播放器收到；未授权控制口被拒绝；跨组控制命令仍被拒绝；状态/命令互不串扰 |
| **11** | 播放画面显示（P1） | `IPlaybackFrameSource`、`StatusCardFrameSource`、`FrameRelay`、Web 画面墙（HTTP + WebSocket） | 3 个播放器缩略图在画面墙实时显示；帧大小 ≤ 262144 或分片重组一致；无媒体环境可验证 |
| **12** | 多分组同进程与全量回归 | 1002/1003 同进程双房间、上层 2 条提升上联、跨房间隔离、回归矩阵扩展 | 双分组同时在线；16 张 AV 卡片在两分组分别 10 轮通过；全平台（Windows/Linux/RK3576/Android）客户端测试通过 |

---

## 6. 测试矩阵扩展（合入 `docs/SERVER_REGRESSION_MATRIX.md`）

| 用例组 | 覆盖内容 |
|---|---|
| RM-01~RM-06 | 房间配置加载、单/多房间启动、房间间状态与端口隔离、优雅退出与上层摘除 |
| PS-01~PS-08 | 主/分播状态周期上报、状态查询、掉线/恢复、心跳超时告警、ACK 失败统计、primary 掉线告警、跨房间查询隔离 |
| DR-01~DR-06 | 多 kind 路由、单播、广播、订阅、帧分片重组、控制口鉴权与跨组拒绝 |
| FR-01~FR-06 | 状态卡帧生成、抓取频率限制、帧缓存 LRU、画面墙展示、断帧重拉、无画面源降级 |
| RG-01~RG-04 | 多分组同进程 16 张 AV 卡片回归、192.168.1.13 本机/局域网/跨平台客户端回归 |

---

## 7. 风险与待确认项

| # | 风险 / 待确认 | 影响 | 建议 |
|---|---|---|---|
| R1 | **画面来源未定**：播放器是否需要真实媒体画面？用抓屏、ffmpeg 解码还是状态卡？ | 决定 P1/P2/P3 范围与外部依赖 | 先按 P1 状态卡打通链路；确认真实播放器 SDK 后再接 P2 |
| R2 | **平台覆盖**：Windows / Linux / RK3576 / Android 的画面抓取能力差异大，Android 需前台服务与授权 | P2 平台适配工作量 | P1 全平台一致；P2 按平台独立开关与降级 |
| R3 | **主播放器 failover 策略**：已确认「通知分播 + 等待新主播」，不自动提升 | 新主播需由上层 `group_role` 指定并鉴权上联，房间管理端只做动态 `deviceAddress` 更新 | 已按用户决策落地，详见 §4.1 与 §10 |
| R4 | **单进程多分组的故障域**：一个进程承载多个分组，崩溃影响多个房间 | 可用性 | 每房间独立线程/事件循环隔离 + 进程看门狗；高危场景仍可回退「一进程一分组」 |
| R5 | **数据负荷 262144 字节上限**与画面帧带宽 | 帧分辨率/帧率 | 缩略图 JPEG ≤ 30KB、≤ 1–2 fps；超限时分片或独立媒体端口 |
| R6 | **控制口与管理 Web 鉴权** | 暴露面 | 引入 `--control-token` + 管理网段 allowlist，与上层管理端凭据一致 |
| R7 | **核心多房间线程归属**（现有方案 §5 第 5 条） | 并发风险 | 每 RoomManager 固定单事件线程调用 `RoomPlaybackService` / `SessionService`，跨线程仅投递消息 |

---

## 8. 实施前需要用户确认的 4 个问题

1. **多房间管理器的粒度**：确认采用「单进程内多个 RoomManager，每个分组各自一条提升上联」（推荐，不改上层 `UNIQUE(group_id)`）？
2. **播放画面的来源**：先做「状态卡缩略图 + Web 画面墙」（P1），还是直接接入真实播放器窗口抓屏/视频流（P2/P3）？目标平台是否包含 Android 真机画面？
3. **状态监控的呈现**：只在播放器分组服务器自带 Web 监控页查看，还是需要上送到上层超管 Web（`18080`）与 `LightShowServer` 控制中心？
4. **主播放器掉线策略**：✅ **已确认**「通知房间内的其他分播，主播下线，等待新主播上线」——不自动提升分播，不改写上层 `group_role`；实现见 §10。

---

## 10. 步骤 9 核心：状态监控与主播下线策略实施记录（2026-12-23）

### 10.1 新增 / 修改文件

| 文件 | 说明 |
|---|---|
| `src/control/PlayerStatusModel.h/.cpp` | `PlayerStatusSnapshot` / `PlayerAlarm` / `PlayerStatusView` 与 `player.status.report/resp/query/view`、`player.alarm`、`player.primary.offline/online` JSON 编解码；离线通知固定 `policy="wait-for-new-primary"` |
| `src/control/PlayerStatusMonitor.h/.cpp` | 每房间状态表（`guid` ↔ `clientId`）、`statusTimeoutUs`（默认 6s）超时检测、边沿触发 `PRIMARY_OFFLINE` / `PRIMARY_ONLINE` / `REPLICA_OFFLINE` 告警与视图 |
| `src/control/RoomManager.h/.cpp` | 集成 `PlayerStatusMonitor` + 500ms 巡检定时器；控制口 `player.status.query`；等待期间拒绝 `player.command`；新主播上线动态更新 `deviceAddress`；广播离线/在线通知与告警 |
| `src/player/PlayerEndpoint.h/.cpp` | 周期 `player.status.report`（默认 2s，`--status-report-interval-ms`）；处理 `player.primary.offline/online` 与 `player.status.resp`；等待态拒绝旧事件、不自提升 |
| `apps/player-group-server/main.cpp` | 新增 `--status-timeout-ms`（默认 6000） |
| `apps/sharepanel-player/main.cpp` | 新增 `--status-report-interval-ms`（默认 2000）与 `PRIMARY_WAIT` 日志 |
| `tests/unit/control/player_status_tests.cpp` | 编解码往返、主播下线等待与新主播上线、无主播时无误报、分播掉线不影响主播共 4 组断言 |

### 10.2 验收结果

| 项目 | 结果 |
|---|---|
| Windows 本机 `ctest` | **14/14 PASS** |
| `192.168.1.13` Linux 重编 + `ctest` | **14/14 PASS**，0 error / 0 warning |
| 192.168.1.13 全模块回归 | **42/42 PASS**（`docs/SERVER_REGRESSION_RESULTS_PRIMARY_WAIT.md`） |
| PO-01~PO-05 实启验证 | **全部 PASS**，证据见 `docs/PRIMARY_OFFLINE_E2E_RESULTS.md` |

> 待确认的剩余 2 项：播放画面来源（§8 第 2 题）、状态监控呈现范围（§8 第 3 题）。

---

## 9. 步骤 8 实施记录（2026-12-23）

按推荐默认决策 **D1 / D2 / D3** 先行落地步骤 8（不依赖 §8 其余 3 个问题的答案，且完全向后兼容旧单分组配置）：

### 9.1 新增 / 修改文件

| 文件 | 说明 |
|---|---|
| `src/config/RoomManagerConfig.h/.cpp` | `expandRooms()` / `applyAliases()`：解析 `rooms[]`，由顶层默认项合并每房间覆盖项；自动派生多房间端口与分房间 `stateDb`；校验 `groupId / roomId / clientPort / controlPort` 唯一性 |
| `src/config/JsonConfig.h` | 将 `optionValue / optionPortStrict / optionUInt / optionUIntStrict` 提升为公共内联函数，供主入口与 `RoomManager` 共用 |
| `src/control/RoomManager.h/.cpp` | 每房间独立 `IRoomStateStore`、`RoomPlaybackService`、`SessionService`、`CommandArbiter`、`CommandAckCollector`、`IntermediateServerHandle` 与 `QTcpServer` 控制口；完整迁移原控制口 JSON / Modbus 十六进制解码、AV 编解码、ACK 汇总与观察者逻辑 |
| `src/control/RoomManagerRegistry.h/.cpp` | 按配置顺序启动、逆序 `notifyOffline` + `close`；单房间保留 CLI/env 全量覆盖，多房间禁用全局端口覆盖避免冲突 |
| `apps/player-group-server/main.cpp` | 重构为加载配置 → `expandRooms()` → `registry.startAll()` → 看门狗 → 可选 legacy TCP 面 → `app.exec()`；`READY` 行输出各房间摘要 |
| `CMakeLists.txt` / `tests/CMakeLists.txt` | 新增 `spgs_room_config` 与 `spgs_room_manager_config_tests`；房间管理器源码编入 `sharepanel-player-group-server` |
| `config/player-group-server.multi-room.example.json` | 1002 / 1003 双房间示例配置（PostgreSQL 上联、独立端口与主键） |
| `tests/unit/config/room_manager_config_tests.cpp` | 单房间兼容、多房间继承与派生、非法/重复配置拒绝共 3 组 16 项断言 |

### 9.2 验收结果

| 项目 | 结果 |
|---|---|
| Windows 本机单元测试 `ctest` | **13/13 PASS**（含新增 `spgs_room_manager_config_tests`） |
| 192.168.1.13 Linux 重编与 `ctest` | **13/13 PASS**，0 error / 0 warning |
| 本机双房间冒烟（1002/1003，端口 29604/29605、29602/29603） | 4 个端口正常监听；两房间各自 `av.cmd.play` 仲裁 `ok=true`；1003 控制口收到 `1002/guid-primary-player` 设备地址被拒（`device address does not resolve to a primary player in this group`） |
| 192.168.1.13 全模块回归 `server_full_regression.py` | **42/42 PASS**（含 16 张 AV 卡片、1 主 2 分播同步与 3 份 ACK 汇总）；报告 `docs/SERVER_REGRESSION_RESULTS_STEP8.md` |
| 单房间生产配置 `player-group-server.local.json` | `READY legacy-player-port=0 rooms=1 [1002(room=1,client=19604,control=19602,uplink=1)]`，行为与步骤 7 一致 |

### 9.3 对应测试矩阵基线

`RM-01`（配置加载）、`RM-02`（单房间启动）、`RM-03`（房间间端口/状态隔离）已通过；`RM-04~RM-06`（多房间上联、优雅退出与上层摘除、故障域）待步骤 12 与真实 1003 分组一起验证。
