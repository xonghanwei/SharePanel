# 文件服务器房间分发 Web 页面设计方案

日期：2026-12-24
约束：页面为独立静态文件；文件服务器既有页面与协议保持兼容；主播与分播通过 FileServer 组件直连文件服务器拉取素材，分播不再经主播中转，页面与服务器均不提供「从客户端拉取文件」服务。

## 1. 访问入口与部署方式

| 项 | 值 |
|---|---|
| 页面源码 | `SHarePanelFileServer/fileserver/web/room-dispatch.html` |
| 远程部署路径 | `/home/xong/spgs-data/files/.web/room-dispatch.html` |
| 旧 Qt Web 入口 | `http://192.168.1.13:19606/raw?root=0&path=.web/room-dispatch.html` |
| Drogon 并行入口 | `http://192.168.1.13:19638/raw?root=0&path=.web/room-dispatch.html` |

原理：文件服务器现有 `GET /raw?root=0&path=<相对路径>` 以 `inline` 方式返回 `store-dir` 下文件并按后缀设置 `text/html; charset=utf-8`（`root=0` 走内联 MIME 分支；省略 `root` 会走附件下载分支）。页面放在隐藏目录 `.web/`（文件列表自动跳过隐藏项），旧栈与 Drogon 栈共用同一 dispatcher，两个入口一致。

## 2. 页面结构（三栏 + 顶部状态条 + 底部任务记录）

```
┌────────────────────────────────────────────────────────────────────────────┐
│ 标题 / 服务连接状态(FS·AV·WS) / 数据流说明 / 服务设置 / 全部刷新              │
├────────────────────────────────────────────────────────────────────────────┤
│ 当前房间 [房间 X / 分组 Y ▼] · 根目录 room-X-Y/   │ 文件服务器根目录         │
├───────────────┬──────────────────────────────────┬─────────────────────────┤
│ 左栏           │ 中栏                              │ 右栏                     │
│ 在线终端       │ 房间文件库（单一房间根目录）        │ 分发控制台               │
│               │                                  │                         │
│ 当前房间主播/  │ 音频 / 视频 / 灯光 分类 Tab         │ 已选文件(可移除)         │
│ 分播与身份详情 │ 仅显示 <storeDir>/room-X-Y/<分类>  │ 已选终端(可移除)         │
│ 复选框多选     │ 上传本地 / 初始化房间目录            │ 推送按钮 + 进度          │
│ 全选/仅主播/   │ 下载到本地 / 删除选中 / 刷新         │ 文件服务器节点状态        │
│ 仅分播/清空    │ 文件列表 · 大小                    │ 任务与事件日志           │
└───────────────┴──────────────────────────────────┴─────────────────────────┘
```

- 顶部「当前房间」下拉是**唯一房间切换入口**，一次切换同时决定左栏在线终端、中栏房间根目录文件库与右栏推送目标；切换时重置已选文件与终端，避免跨房间误推。
- 中栏只有一个来源：文件服务器上的该房间根目录（无「音视频房间媒体目录」tab，无中转上传）。

## 3. 模块交互关系与数据流向

### 3.1 终端状态流（左栏，当前房间终端 + 身份融合）

```
主播 / 分播客户端 ──注册/心跳──▶ 接入服务器 (18080 · 19636)
   │                              │ GET /api/clients（免登录 + CORS）
   │ 状态上报 / 心跳 / 视频帧      │ 提供 IP / MAC / 账号 / 名称 / 连接时间 / 在线时长
   ▼                              ▼
音视频管理服务器 (19610 控制面 · 19611 WS)      ──按 GUID 关联──┐
   │ GET /api/rooms, GET /api/players                            │
   │ WS /ws/monitor -> monitor.tick                              │
   ▼                                                            ▼
新 Web 页面左栏：显示当前房间（顶部统一房间下拉所选）的主播/分播
   · 房间标题：房间号 / 分组号 / 在线数
   · 终端卡片：名称、ID(GUID)、账号、IP、MAC、连接时间、在线时长、角色/状态（不显示视频画面/缩略图）
```
- `/api/players` 提供房间号、GUID、名称、账号、主播/分播与播放状态；`/api/clients` 提供 IP、MAC、GUID、账号、名称、连接时间、在线时长；页面按 `guid` 关联两处数据，任一来源缺失时以 `-` 占位。
- WS `monitor.tick` 与 5 秒轮询刷新终端状态与在线时长；顶部房间下拉变化立即驱动终端、文件库与推送目标同步切换。

### 3.2 房间文件库流（中栏，单一根目录）

```
浏览器本地文件
   │ POST /upload?dir=room-<roomId>-<groupId>/<音频|视频|灯光>&name=<file>
   ▼
文件服务器 store-dir (/home/xong/spgs-data/files)
   │ GET /api/tree?root=0&path=room-<roomId>-<groupId>/<分类>
   │ GET /download?path=... / POST /api/fs/mkdir / POST /api/fs/delete
   ▼
新 Web 页面中栏（仅显示当前房间 + 当前分类的文件）
```
- 每个房间只有一个根目录 `room-<roomId>-<groupId>/`，下设 `音频`、`视频`、`灯光` 三个子目录分别存放对应类型素材；命名与音视频管理服务器 `mediaRoot` 保持一致。
- 「一键初始化房间目录」调用 `POST /api/fs/mkdir` 创建房间根目录与三类子目录。
- 文件行与旧文件服务器页面一致显示**大小、修改时间（`mtime`）**，并提供**下载 / 推送 / 重命名 / 删除**四项单文件操作；「推送」按当前左栏勾选终端直接发起真实进度浮动卡片。
- 上传支持一次选择多个文件（`multiple`），每个文件独立生成一张**上传浮动卡片**，按文件大小自动分级放大每包负荷：`<1MB` 单次发送、`1~8MB` 2MB/包、`8~50MB` 4MB/包、`>=50MB` 8MB/包；统一使用 `offset`/`total` 续传，每包前先查 `/api/upload/status` 获取 `.part` 实际长度，网络中断（浏览器 `Failed to fetch`）自动重试续传 3 次，失败时保留断点并给出明确中文错误，重新选择同一文件即可从断点继续。上传进度、成功与失败信息均在浮动卡片上显示，不再只依赖中栏进度条；「下载」仅指操作员把文件下载到浏览器本地，不提供任何从客户端拉取文件的服务。

### 3.3 多终端素材分发流（右栏，仅推送通知，直连拉取）

```
中栏选中文件（位于文件服务器房间根目录）
        │
        ▼
音视频管理服务器 /api/file-command
   POST {kind:"file.command", op:"fileserver-pull", batchId, groupId, roomId, roomDir,
         targetGuid, fileserverHost, fileserverPort, fileserverGuid, files}
   （对左栏勾选的每个主播/分播逐一发送轻量通知；不中转文件二进制）
        ▼
播放器 FileServerPullClient（SharePanelClientSdk: TcpClientChannel + FileTransferService）
   ├─ 主播：直连文件服务器 19605 → pullFile(fileserverGuid, roomDir/分类/文件)
   └─ 分播：直连文件服务器 19605 → pullFile(fileserverGuid, roomDir/分类/文件)
        ▼
文件服务器 InboundSession（SDK 文件传输帧）→ 各自本地 player-media/<分类>/
        ▼
SDK FileTransferEvent(Progress/Completed/Failed/Cancelled)
   → fileserver.pull.progress {batchId, guid, category, path, state, ratio, error}
        ▼
RoomManager 按 batchId|guid|category|path 聚合 →
   GET /api/dispatch-progress?batchId=  +  WS monitor.tick.dispatchProgress
        ▼
页面浮动卡片：每个「文件 × 终端」一张，显示真实进度与成功/失败信息
```
- 通知由音视频管理服务器 `RoomManager::handleFileCommand` 通过分组会话定向发给在线目标，校验 `roomDir`、`category`、`path` 后返回逐目标 `file.command.resp`（含 `batchId`），并为每个「文件 × 终端」预置 `pending` 初始进度。
- 主播与分播**各自独立**通过 FileServer 组件直连文件服务器拉取素材，分播不再经过主播中转；音视频管理服务器不再承担素材中转与拉取服务。
- 文件服务器 `/api/state` 返回 `sdkGuid`（`SdkFileTransport::defaultLocalGuid()`）与 `ports.proto`，供页面组装通知，避免硬编码 GUID。
- 推送拉取包按文件大小自动分级：播放器 `FileServerPullClient::chunkSizeFor` 与文件服务器 `InboundSession::tieredPullChunk` 统一为 `<512KB` 64KB/包、`512KB~4MB` 256KB/包、`4~32MB` 512KB/包、`>=32MB` 1MB/包（SDK `kMaxChunkBytes` 上限），服务端 `ready` 帧与 `serveLoop` 使用同一分级块大小，避免固定 64KB 小包导致大文件分片过多、传输慢；文件服务器 HTTP 读缓冲同步放大至 1MB。

### 3.4 文件级进度与浮动卡片

- 上传与推送共用同一组浮动卡片（`kind=upload|push`），显示上传/推送进度、成功/失败及错误原因，支持关闭按钮，终态 15 秒后自动收起。
- 一次推送由页面生成唯一 `batchId`；勾选的「N 个终端 × M 个文件」生成 N×M 张浮动卡片，状态为 `pending`（等待下发）。
- `FileServerPullClient` 用 `transferId` 关联每个 `pullFile` 的 `(batchId, category, path)`，按 SDK 真实字节数上报 `running` 进度（≥2% 变化节流）、`done`（100%）或 `failed`（含错误原因）；连接失败、路径非法或拉起失败也会逐文件上报 `failed`。
- `PlayerEndpoint` 将进度封装为 `fileserver.pull.progress` 经分组会话返回音视频管理服务器；`RoomManager::updateDispatchProgress` 按 `batchId|guid|category|path` 保存最近 30 分钟记录，并通过 `MonitorWeb` 的 `/api/dispatch-progress` 与 WS `monitor.tick` 同步给页面。
- 推送卡片显示终端名称（主播/分播）、分类与文件名、进度条、百分比、成功/失败状态及失败原因；WS 不可用时 3 秒轮询 `/api/dispatch-progress` 兜底。
- **已关闭卡片不会重现**：点击卡片 `×` 时按 `kind|batchId|guid|category|path` 写入页面 `dismissedCards` 黑名单，并立刻从 `S.cards` 移除；`upsertCard()` 与 `applyProgress()` 在重建前统一拦截该黑名单，因此服务端 30 分钟内仍保留的 `dispatchProgress` 经 WS `monitor.tick` 或轮询返回时不会把已关闭卡片重新刷出来，上传中的 `setCard()` 也不会复活已关闭的上传卡片。黑名单条目超过 40 分钟（长于服务端 30 分钟保留期）或超过 1000 条时回收；新批次因 `batchId` 不同不受影响。

## 4. 已用 API 清单

| 服务 | 方法 | 路径 | 用途 |
|---|---|---|---|
| 接入服务器 | GET / OPTIONS | `/api/clients` | 免登录查询全部接入客户端的 IP/MAC/ID/账号/连接时间/在线时长；仅 `adminwebserver.h` 增加 CORS 响应头 |
| 文件服务器 | GET | `/api/state` | 根目录索引、节点名、存储路径、`sdkGuid` 与 `ports.proto` |
| 文件服务器 | GET | `/api/nodes` | 集群节点在线状态 |
| 文件服务器 | GET | `/api/tree?root=&path=` | 房间分类目录文件清单 |
| 文件服务器 | POST | `/api/fs/mkdir` | 初始化房间与音频/视频/灯光目录 |
| 文件服务器 | POST | `/api/fs/delete` | 删除选中文件 |
| 文件服务器 | POST | `/upload?dir=&name=&offset=&total=` | 本地上传（按文件大小分级 2/4/8MB 包 + 续传） |
| 文件服务器 | GET | `/api/upload/status?dir=&name=` | 查询 `.part` 断点续传位置 |
| 文件服务器 | GET | `/download?path=` | 操作员下载文件到本地 |
| 文件服务器 | POST | `/api/fs/rename` | 单文件重命名 |
| 音视频管理 | GET | `/api/state`、`/api/rooms` | 房间清单与限额 |
| 音视频管理 | GET | `/api/players` | 在线主播/分播与状态 |
| 音视频管理 | GET | `/api/frame?groupId=&guid=` | 终端实时画面缩略图 |
| 音视频管理 | POST | `/api/file-command`（`op=fileserver-pull`） | 向指定终端下发直连拉取轻量通知（含 `batchId`） |
| 音视频管理 | GET | `/api/dispatch-progress?batchId=` | 查询每个「文件 × 终端」的真实进度与成功/失败信息 |
| 音视频管理 | WS | `19611/ws/monitor` | 实时 tick 驱动刷新并携带 `dispatchProgress` |

## 5. 配置项与容错

- 顶部「服务设置」可调整文件服务器地址（默认 `location.origin`）、音视频管理服务器地址（默认 `http://192.168.1.13:19610`）、接入服务器地址（默认 `http://192.168.1.13:18080`）与 WS 端口（默认 `19611`），保存在 `localStorage`，便于局域网其他 PC 直接打开。
- 跨域说明：页面同源访问文件服务器，音视频管理服务器与接入服务器为不同端口，故在**公共分组 Web 基类** `GroupServerWebBase` 与接入服务器 `AdminWebServer` 补充 `Access-Control-Allow-Origin: *` 与 `OPTIONS` 预检响应（旧 Qt Web 与 Drogon 并行端口均生效）。
- 文件传输方向修复：`SdkFileTransport` 对 SDK `TransferFlagPull` 与 v3 `op=pull` 做双向映射，并确保 pull 会话所有帧携带 `TransferFlagPull`；`/api/state.sdkGuid` 与 `InboundSession` 的 GUID 推导一致。
- 所有请求设置超时与错误提示；连接失败显示状态灯与可重试提示，不影响另一数据源独立使用。
- 房间号、分类、文件名均做转义与路径白名单校验（仅允许房间目录与音频/视频/灯光三类），禁止路径穿越。
- 页面无第三方依赖、无前端构建链，与项目其余 Web 页面技术栈一致。
