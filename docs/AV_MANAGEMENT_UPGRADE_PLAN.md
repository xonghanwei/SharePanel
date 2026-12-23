# 播放器分组服务器：音视频管理文件面与监控电视墙升级方案

> 版本：v1.0（2026-12-23）
> 用户确认口径：
> 1. 目标工程为 `SHarePanelPlayerGroupServer / sharepanel-player-group-server`（所有主播与分播均连接到本服务器）。
> 2. 文件推送/拉取采用内嵌 `SharePanelClientSdk::FileTransferService`。
> 3. 电视墙视频来源采用**主播端上报真实视频帧**。
> 4. 服务端专门文件夹 + 房间隔离，每个房间一个文件夹，下设 `音频 / 视频 / 灯光` 三个子文件夹。
> 5. 服务本地创建一个分播副本。

---

## 1. 目录与房间隔离

```text
<dataRoot>/media/
  room-1-1002/                 # roomId=1, groupId=1002
    音频/
    视频/
    灯光/
    incoming/
  room-2-1003/                 # roomId=2, groupId=1003
    音频/
    视频/
    灯光/
    incoming/
```

- 由 `RoomManager::start()` 按房间自动创建；`FileTransferService` 的 `localRoot` 严格限定在本房间目录内。
- `file.command` 强制校验 `category ∈ {音频,视频,灯光}`，路径拒绝 `..`、绝对路径与越界符号；跨房间/跨类别文件不可互访。
- 在线播放器与房间通过 `statusMonitor_` 的 `guid ↔ clientId` 映射绑定，文件帧走既有成员面 `groupServer_.sendTo(clientId, frame)`，不另开端口。

## 2. 步骤 13：内嵌文件推送/拉取

| 项 | 设计 |
|---|---|
| 服务端 | `RoomManager` 内嵌 `sc::filetransfer::FileTransferService`，`sendHandler` 按 `peerGuid → clientId` 单播；`isFileTransferMessage()` 在 `handleBusinessPayload` 最前分流 |
| 播放器端 | `PlayerEndpoint` 内嵌 `FileTransferService`，`sendHandler` 走 `session_->sendBytes()`；`onData` 最前分流文件帧 |
| 控制口 | `file.command`：`push` / `pull` / `list` / `list-local` / `mkdir` / `delete`，返回 `file.command.resp` |
| 测试 | 单元测试目录隔离与路径校验；实启 1 主 + 2 分播 push/pull 并做 SHA256 校验；跨房间拒绝 |

## 3. 步骤 14：主播真实视频帧上报 + 分播副本

| 项 | 设计 |
|---|---|
| 主播帧源 | `IPlaybackFrameSource` + `ScreenCaptureFrameSource`（Windows GDI / Linux X11 / Qt `QScreen::grabWindow`），无显示环境自动降级 `StatusCardFrameSource`；`--preview [screen|status-card|none]`、`--preview-fps`、`--preview-width/height` |
| 帧协议 | JPEG 编码后分片 ≤ 64KB，`player.frame.offer{frameId,width,height,size,sha256,guid,groupId,roomId}` + `player.frame.chunk{frameId,index,total,data}` 经 `BusinessPayload(Json)` 上报 |
| 房间中继 | `FrameRelay` 按 `frameId` 重组并缓存每播放器最新一帧（LRU），供电视墙 HTTP `/api/frame` 与 WebSocket 推送 |
| 本地分播副本 | `LocalReplicaSupervisor` 按房间启动一个本地 `sharepanel-player` 分播副本（独立配置与日志），随房间启停并自动拉起，使用 `--preview screen` 为服务器本地提供同步画面 |

## 4. 步骤 15：监控电视墙 Web 控制台

- `MonitorWeb`（HTTP + WebSocket，`--monitor-web-port` 默认 `19610`）：
  - `/` 电视墙网格布局：逐房间列出在线主播，每格显示实时视频帧 `<img>` + 工作状态（播放/暂停/素材/时间码/epoch/controlRev/applied/rejected/告警）。
  - `/api/rooms`、`/api/players`、`/api/frame?groupId=&guid=`、`/api/files?roomId=&category=`、`/api/file-command`（文件推送/拉取/列表）。
  - `/ws/monitor` 1s 推送 `player.status.view` 与新帧通知。
- 沿用现有 Web 安全约束：仅本机/管理网段访问，路径不越界，接收文件无执行权限。

## 5. 回归与验收

- 单元测试 + 15/15 CTest + 42/42 全模块回归 + 7/7 多房间隔离回归 + 14/14 音视频管理实启 E2E。
- 新增 FM-01~FM-07（文件推拉与房间隔离）、FV-01~FV-04（真实帧上报与电视墙）、LR-01~LR-03（本地分播副本）用例并保存到 `docs/SERVER_REGRESSION_MATRIX.md`。

---

## 6. 实施记录（步骤 13–15 完成）

### 6.1 关键实现文件

| 文件 | 作用 |
|---|---|
| `src/control/RoomMediaLayout.h/.cpp` | 房间目录 `room-<roomId>-<groupId>/{音频,视频,灯光,incoming}` 创建、类别归一化、路径穿越拒绝 |
| `src/control/RoomFileBridge.h/.cpp` | 隔离客户端 SDK 与服务端 SDK 的 `sc::sdk` 头文件重定义，内嵌 `FileTransferService` |
| `src/control/RoomManager.h/.cpp` | 每房间文件面、文件帧分流、`file.command` 控制口、真实帧中继接入、本地分播副本监管接入；异步组回执只回发给发起命令的连接 |
| `src/control/PlayerFrameModel.h/.cpp` | `player.frame.offer` / `player.frame.chunk` JSON 编解码（≤32KB 分片） |
| `src/control/FrameRelay.h/.cpp` | 按 `frameId` 重组、SHA256 校验、每播放器最新帧缓存与元数据 |
| `src/control/MonitorWeb.h/.cpp` | HTTP + WebSocket 监控电视墙（`/`、`/api/rooms`、`/api/players`、`/api/frame`、`/api/frames`、`/api/files`、`/api/file-command`、`/ws/monitor`），仅允许本机/私网访问 |
| `src/control/LocalReplicaSupervisor.h/.cpp` | 每房间启动并监管一个本地 `sharepanel-player` 分播副本，独立配置/日志与自动拉起 |
| `src/player/PlayerEndpoint.h/.cpp` | 播放器端内嵌 `FileTransferService`，文件帧优先分流 |
| `src/player/PlaybackFrameSource.h/.cpp` | 主播端真实画面采集（Windows GDI 抓屏 / 无显示环境降级状态卡）+ JPEG 分片上报；纯 `QImage` 像素渲染，无 `QGuiApplication` 依赖 |
| `tests/unit/control/av_management_tests.cpp` | 目录隔离、路径穿越、帧编解码与重组单元测试 |
| `tests/e2e/av_management_e2e.py` | 14 项实启 E2E（FM/FV/LR） |

### 6.2 运行参数与配置

- 房间服务器新增：`--monitor-web-port`（默认 `19610`，`0` 禁用）、`--monitor-web-ws-port`（默认 HTTP+1）、`--local-replica*`、`localReplica` 房间配置对象。
- 播放器新增：`--media-root`、`--no-file-transfer`、`--preview [screen|status-card|none]`、`--preview-fps`、`--preview-width/height`、`--preview-all-players`。
- 控制口 `file.command`：`push / pull / list / list-local / mkdir / delete`，参数 `category ∈ {音频,视频,灯光}`、`path`、`targetGuid`、`requestId`。
- 生产电视墙访问：`http://192.168.1.13:19610/`，WebSocket `ws://192.168.1.13:19611/ws/monitor`。

### 6.3 验收结果

| 环境 | 测试 | 结果 |
|---|---|---|
| Windows 本机 | CTest | 15/15 PASS |
| Windows 本机 | `av_management_e2e.py` | 14/14 PASS，报告 `docs/AV_MANAGEMENT_E2E_RESULTS.md` |
| 192.168.1.13 Linux | CTest | 15/15 PASS |
| 192.168.1.13 Linux | `multiroom_e2e.py` | 7/7 PASS |
| 192.168.1.13 Linux | `av_management_e2e.py` | 14/14 PASS，报告 `docs/AV_MANAGEMENT_E2E_RESULTS_LINUX.md` |
| 192.168.1.13 Linux | `server_full_regression.py` | 42/42 PASS，报告 `docs/SERVER_REGRESSION_RESULTS_AV_UPGRADE.md` |

生产 `sharepanel-player-group-server` 已重启加载新二进制，电视墙 19610/19611 监听正常，1 主 + 2 分播已恢复在线。

### 6.4 生产局域网访问与托管副本补齐

- 修复 `MonitorWeb::isAllowedMonitorPeer()`：Linux 双栈监听下 IPv4 客户端的对端地址为 `::ffff:192.168.1.x`，原按点分十进制拆分会返回 `403 Forbidden`；现先通过 `QHostAddress::toIPv4Address()` 还原 IPv4 再校验 RFC1918。单测 `testMonitorPeerAllowlist()` 覆盖 loopback、10/8、172.16/12、192.168/16、IPv4-mapped IPv6 及公网地址拒绝；Windows/Linux CTest 均 15/15。
- 远程 UFW 新增 `[6] 19610,19611/tcp ALLOW IN 192.168.1.0/24`，Windows 局域网访问 `http://192.168.1.13:19610/` 与 `/api/rooms`、`/api/players`、`/api/frames`、`/api/files` 全部 200，主播真实 JPEG 帧正常显示。
- 生产 `player-group-server.local.json` 启用 `localReplica` 配置，将 `guid-replica-2`（`player-replica-2`）改由服务内 `LocalReplicaSupervisor` 托管，配置与日志位于 `/home/xong/spgs-data/replica/room-1-1002/`；与手工启动的 `guid-primary-player`、`guid-replica-1` 一起保持 1 主 + 2 分播在线。
- 主播与另一路分播新增 systemd 服务 `sharepanel-player-primary.service`、`sharepanel-player-replica-1.service`（`Restart=always`，随开机自启），避免 SSH 会话结束导致播放器掉线；与托管本地副本共同保持 1 主 + 2 分播持续在线。
- 复核 Windows 局域网、Windows 托管副本启用后与 192.168.1.13 本机 `server_full_regression.py` 均 **42/42 PASS**；`av_management_e2e.py` 双平台均 **14/14 PASS**。

### 6.5 房间总数与独立分播上限（配置文件约定）

- 配置项（顶层默认，房间条目可覆盖 `maxReplicasPerRoom`）：
  ```json
  "maxRooms": 8,
  "maxReplicasPerRoom": 2
  ```
  - `maxRooms`：房间总数上限，默认 8。`spgs::config::expandRooms()` 与 `RoomManagerRegistry::startAll()` 双重校验，超过直接拒绝启动（`exceeding maxRooms=8`）；`READY` 行输出 `max-rooms=8`。
  - `maxReplicasPerRoom`：每房间最多 2 个独立分播端，默认 2。`PlayerStatusMonitor::onReport()` 按独立 GUID 计数（不含主播），超限分播收到 `player.status.resp` `ok=false` 与 `replica limit reached (max=2)`，不进入状态视图与文件/命令成员表；房间控制口发出 `player.alarm` `REPLICA_LIMIT_REACHED`。已准入 GUID 的重连/重报不占新额度，某个分播超时下线后空出名额。
  - 本地托管副本 `localReplica` 同样计入该房间的独立分播额度（生产 `guid-replica-2` 与 `guid-replica-1` 共 2 个，正好达到上限）。
- 配置模板 `config/player-group-server.multi-room.example.json` 已给出 8 个房间（1002–1009、独立管理账号/GUID/端口/unitId）的完整示例；生产 `player-group-server.local.json` 已设置 `maxRooms=8, maxReplicasPerRoom=2`（当前启用 1002 单房间，扩展房间时直接增加 `rooms[]` 条目即可）。
- 电视墙 `/api/rooms` 暴露 `maxRooms / maxReplicasPerRoom / replicaCount`，`/api/players` 暴露 `maxReplicas / replicaCount`，页面头部显示 `rooms=当前/上限` 与每房间 `replicas=当前/上限`。
- 新增单测 `room_manager_config_tests`（8 房间通过、9 房间拒绝、自定义限额）与 `player_status_tests`（2 分播准入、第 3 个拒绝、重报不占额度、可配置上限）；新增 E2E 用例 `RL-01 / RL-02` 并记录于 `docs/SERVER_REGRESSION_MATRIX.md` §9。
- 验收：Windows/Linux CTest 15/15、Windows/Linux `av_management_e2e.py` 16/16、Linux `multiroom_e2e.py` 7/7、Windows/Linux 42/42 全模块回归均 PASS；生产电视墙 `maxRooms=8, maxReplicasPerRoom=2, replicaCount=2` 已生效。

### 6.6 播放器管理平台 Web + 桌面 UI、WebSocket 与状态卡画面补齐

- 新增 `src/control/ManagementLog.h/.cpp`（进程内 1000 条环形日志缓冲），Web 与 Qt Widgets UI 共用；`MonitorWeb` 新增 `/api/logs`、`/api/command`、`/api/upload`，保留 `/api/file-command`、`/api/rooms`、`/api/players`、`/api/frames`、`/api/frame`、`/api/files`、`/ws/monitor`。
- Web 页面按用户截图重构为完整管理平台：左侧素材库（全部/视频/音频/灯光、搜索、添加素材、推送主播）、中间 4×4 监控电视墙与播放工具栏、右侧播放器连接、底部全部运行日志；新增 `apps/player-management-ui/main.cpp`（Qt Widgets 桌面应用），与 Web 同时运行，支持 `--host/--port/--self-test-ms`。
- 修复 Web 页面右上角 `WS 断开`：`MonitorWeb` 的 WebSocket 监听在 `port+1`（生产 `19611`），而页面 `connectWs()` 原使用 `location.host`（`19610`）。现 `renderWall()` 将实际 `wsPort_` 注入页面，前端改为 `location.hostname+':'+WS_PORT+'/ws/monitor'`；同时调整 `header/.toolbar/.row` 允许换行并给按钮/徽标加 `white-space:nowrap`，窄屏不再挤压标题与按钮。新增 E2E `UI-06` 校验页面注入端口与实际监听一致且可完成 101 握手。
- 修复 `PlaybackFrameSource.cpp` 状态卡文字不可见：`kFont` 位图以 `'0'/'1'` 定义，但 `drawText()` 误按 `'#'` 判断点亮，导致状态卡只有深色背景与蓝色顶栏；改为 `'1'` 后文字正常显示（JPEG 从 4889 字节增至 21802 字节）。
- 打通 `previewAllPlayers` 配置项（播放器 `--preview-all-players` 的 JSON 等价项），`LocalReplicaSupervisor` 透传给生成的 `player.json`；生产房间服务器 `localReplica` 与主播/分播 systemd 单元配置均启用 `preview/status-card` + `previewAllPlayers=true`，电视墙 3 个在线成员全部显示可读工作状态卡。新增 E2E `FV-05` 校验三路 JPEG 帧存在且包含文字。
- 验收：Windows/Linux CTest 15/15、Windows/Linux `av_management_e2e.py` 23/23（UI-01..UI-06、FV-05）、192.168.1.13 `server_full_regression.py` 42/42 全模块回归均 PASS；生产浏览器核对 `WS 已连接`、`rooms=1/8 players=3`、3 路状态卡文字清晰、工具栏与标题无挤压。

### 6.7 `player-management-ui` 同时启动内嵌 Web 服务与桌面界面

- 新增 `apps/player-management-ui/management_web_proxy.h/.cpp`（`ManagementWebProxy`）：`player-management-ui` 启动时一并拉起本地 Web 控制台与 WebSocket 服务，桌面窗口与浏览器打开本地地址看到完全相同的管理界面。
  - 默认 `--web-port 19710`、`--web-ws-port 0`（自动 `web-port+1`）；`--web-port 0` 可只启动桌面端。
  - `GET /` 从上游房间服务器（`--host/--port`）实时取回真实页面，仅把页面中的 WS 端口替换为本地内嵌 WS 端口；所有 `/api/*`（GET/POST，含 `/api/frame` 二进制 JPEG、`/api/upload`、`/api/command`、`/api/logs`）异步代理到上游，上行目标固定为 `--host/--port`，不接受客户端传入 URL。
  - 仅允许本机/私网访问（复用 `spgs::control::isAllowedMonitorPeer()`），内嵌 WS 每秒广播 `monitor.tick`；请求体上限 256MB；启动打印 `[player-ui] web=http://127.0.0.1:19710/ ws=19711 upstream=...`，自检 `UI_READY` 增加 `web-port / web-ws-port / web-requests`。
- 使用方式：启动 `player-management-ui --host 192.168.1.13 --port 19610` 后，桌面窗口即显示管理平台，同时浏览器访问 `http://<本机IP>:19710/` 可看到相同布局与实时数据；两路操作均落到同一房间服务器。
- 新增 E2E `UI-07` 验证内嵌 Web 与桌面同启、页面标记与 WS 端口注入、代理 `/api/rooms` 与上游一致、WS 101 握手。
- 验收：Windows/Linux CTest 15/15、Windows/Linux `av_management_e2e.py` 24/24（UI-01..UI-07、FV-05）均 PASS。

#### Linux 生产部署（192.168.1.13）

- 192.168.1.13 为 GNOME Wayland + XWayland（`:0`），桌面会话持续运行；UFW 放行 `19710,19711/tcp` 给 `192.168.1.0/24`。
- 新增 systemd 服务 `sharepanel-player-management-ui.service`（`User=xong`、`Restart=always`、开机自启）：自动探测 `/run/user/1000/.mutter-Xwaylandauth.*` 并以 `QT_QPA_PLATFORM=xcb` 启动桌面窗口；无 X 授权时降级 `offscreen` 保证 Web 控制台仍可用。启动参数 `--host 127.0.0.1 --port 19610 --web-port 19710 --web-ws-port 19711`，日志 `/home/xong/spgs-data/player-management-ui.log`。
- 已核对 X11 窗口 `_NET_CLIENT_LIST` 存在 `播放器管理平台 · SharePanel Player Management`（PID 与 systemd 服务一致），且局域网浏览器访问 `http://192.168.1.13:19710/` 显示 `WS 已连接`、`rooms=1/8 players=3`、3 路状态卡与播放工具栏，与桌面窗口界面一致。
