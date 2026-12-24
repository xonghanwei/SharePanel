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
│ 当前操作房间：房间 X / 分组 Y · 根目录 room-X-Y/   │ 文件服务器根目录         │
├───────────────┬──────────────────────────────────┬─────────────────────────┤
│ 左栏           │ 中栏                              │ 右栏                     │
│ 在线终端       │ 房间文件库（单一房间根目录）        │ 分发控制台               │
│               │                                  │                         │
│ 按房间号分组   │ 音频 / 视频 / 灯光 分类 Tab         │ 已选文件(可移除)         │
│ 全部在线房间   │ 仅显示 <storeDir>/room-X-Y/<分类>  │ 已选终端(可移除)         │
│ 终端身份详情   │ 上传本地 / 初始化房间目录            │ 推送按钮 + 进度          │
│ 复选框多选     │ 下载到本地 / 删除选中 / 刷新         │ 文件服务器节点状态        │
│ 全选/仅主播/   │ 文件列表 · 大小                    │ 任务与事件日志           │
│ 仅分播/清空    │                                  │                         │
└───────────────┴──────────────────────────────────┴─────────────────────────┘
```

- 左栏按房间号分组展示**所有房间**的在线主播/分播，不设独立的「客户端房间号」下拉；点击房间组头即选中该房间作为当前操作房间，中栏文件库与右栏推送目标同步切换，并重置已选文件与终端，避免跨房间误推。
- 中栏只有一个来源：文件服务器上的该房间根目录（无「音视频房间媒体目录」tab，无中转上传）。

## 3. 模块交互关系与数据流向

### 3.1 终端状态流（左栏，按房间号分组 + 身份融合）

```
主播 / 分播客户端 ──注册/心跳──▶ 接入服务器 (18080 · 19636)
   │                              │ GET /api/clients（免登录 + CORS）
   │ 状态上报 / 心跳 / 视频帧      │ 提供 IP / MAC / 账号 / 名称 / 连接时间 / 在线时长
   ▼                              ▼
音视频管理服务器 (19610 控制面 · 19611 WS)      ──按 GUID 关联──┐
   │ GET /api/rooms, GET /api/players, GET /api/frame            │
   │ WS /ws/monitor -> monitor.tick                              │
   ▼                                                            ▼
新 Web 页面左栏：按房间号分组展示所有房间的主播/分播
   · 房间标题：房间号 / 分组号 / 在线数（点击组头切换当前操作房间）
   · 终端卡片：名称、ID(GUID)、账号、IP、MAC、连接时间、在线时长、角色/状态、实时画面
   · 非主播/分播的其他接入客户端单列展示
```
- `/api/players` 提供房间号、GUID、名称、账号、主播/分播与播放状态；`/api/clients` 提供 IP、MAC、GUID、账号、名称、连接时间、在线时长；页面按 `guid` 关联两处数据，任一来源缺失时以 `-` 占位。
- 非当前房间的终端复选框禁用；WS `monitor.tick` 与 5 秒轮询刷新终端状态与在线时长。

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
- 上传支持大文件分片续传（`offset`/`total`、409 续传协商）与进度条；「下载」仅指操作员把文件下载到浏览器本地，不提供任何从客户端拉取文件的服务。

### 3.3 多终端素材分发流（右栏，仅推送通知，直连拉取）

```
中栏选中文件（位于文件服务器房间根目录）
        │
        ▼
音视频管理服务器 /api/file-command
   POST {kind:"file.command", op:"fileserver-pull", groupId, roomId, roomDir,
         targetGuid, fileserverHost, fileserverPort, fileserverGuid, files}
   （对左栏勾选的每个主播/分播逐一发送轻量通知；不中转文件二进制）
        ▼
播放器 FileServerPullClient（SharePanelClientSdk: TcpClientChannel + FileTransferService）
   ├─ 主播：直连文件服务器 19605 → pullFile(fileserverGuid, roomDir/分类/文件)
   └─ 分播：直连文件服务器 19605 → pullFile(fileserverGuid, roomDir/分类/文件)
        ▼
文件服务器 InboundSession（SDK 文件传输帧）→ 各自本地 player-media/<分类>/
```
- 通知由音视频管理服务器 `RoomManager::handleFileCommand` 通过分组会话定向发给在线目标，校验 `roomDir`、`category`、`path` 后返回逐目标 `file.command.resp`。
- 主播与分播**各自独立**通过 FileServer 组件直连文件服务器拉取素材，分播不再经过主播中转；音视频管理服务器不再承担素材中转与拉取服务。
- 文件服务器 `/api/state` 返回 `sdkGuid`（`SdkFileTransport::defaultLocalGuid()`）与 `ports.proto`，供页面组装通知，避免硬编码 GUID。

## 4. 已用 API 清单

| 服务 | 方法 | 路径 | 用途 |
|---|---|---|---|
| 接入服务器 | GET / OPTIONS | `/api/clients` | 免登录查询全部接入客户端的 IP/MAC/ID/账号/连接时间/在线时长；仅 `adminwebserver.h` 增加 CORS 响应头 |
| 文件服务器 | GET | `/api/state` | 根目录索引、节点名、存储路径、`sdkGuid` 与 `ports.proto` |
| 文件服务器 | GET | `/api/nodes` | 集群节点在线状态 |
| 文件服务器 | GET | `/api/tree?root=&path=` | 房间分类目录文件清单 |
| 文件服务器 | POST | `/api/fs/mkdir` | 初始化房间与音频/视频/灯光目录 |
| 文件服务器 | POST | `/api/fs/delete` | 删除选中文件 |
| 文件服务器 | POST | `/upload?dir=&name=&offset=&total=` | 本地上传（含分片续传） |
| 文件服务器 | GET | `/download?path=` | 操作员下载文件到本地 |
| 音视频管理 | GET | `/api/state`、`/api/rooms` | 房间清单与限额 |
| 音视频管理 | GET | `/api/players` | 在线主播/分播与状态 |
| 音视频管理 | GET | `/api/frame?groupId=&guid=` | 终端实时画面缩略图 |
| 音视频管理 | POST | `/api/file-command`（`op=fileserver-pull`） | 向指定终端下发直连拉取轻量通知 |
| 音视频管理 | WS | `19611/ws/monitor` | 实时 tick 驱动刷新 |

## 5. 配置项与容错

- 顶部「服务设置」可调整文件服务器地址（默认 `location.origin`）、音视频管理服务器地址（默认 `http://192.168.1.13:19610`）、接入服务器地址（默认 `http://192.168.1.13:18080`）与 WS 端口（默认 `19611`），保存在 `localStorage`，便于局域网其他 PC 直接打开。
- 跨域说明：页面同源访问文件服务器，音视频管理服务器与接入服务器为不同端口，故在**公共分组 Web 基类** `GroupServerWebBase` 与接入服务器 `AdminWebServer` 补充 `Access-Control-Allow-Origin: *` 与 `OPTIONS` 预检响应（旧 Qt Web 与 Drogon 并行端口均生效）。
- 文件传输方向修复：`SdkFileTransport` 对 SDK `TransferFlagPull` 与 v3 `op=pull` 做双向映射，并确保 pull 会话所有帧携带 `TransferFlagPull`；`/api/state.sdkGuid` 与 `InboundSession` 的 GUID 推导一致。
- 所有请求设置超时与错误提示；连接失败显示状态灯与可重试提示，不影响另一数据源独立使用。
- 房间号、分类、文件名均做转义与路径白名单校验（仅允许房间目录与音频/视频/灯光三类），禁止路径穿越。
- 页面无第三方依赖、无前端构建链，与项目其余 Web 页面技术栈一致。
