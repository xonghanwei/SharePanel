# 接入服务器聚合 Web/UI 与守护进程优雅退出通讯接口

## 1. 目标与范围

1. **接入服务器聚合控制台**：把当前全部在线接入客户端、客户端/服务器上下线记录、各服务器 Web/UI 入口统一呈现在一个 Web 页面和一个桌面 UI 中，避免记忆大量端口；桌面 UI 同时提供其他服务器桌面 UI 的启动入口。
2. **守护进程优雅退出通讯接口**：除 `kill` 外，约定本机带 token 的通讯协议，由守护进程向被托管服务器发送 `shutdown` 指令，服务器收到后自行完成收尾并退出；`kill` 通道保留作为兜底。

## 2. 接入服务器聚合 Web

### 2.1 新增组件

`D:/CodeBudd/SHarePanelServer/apps/sharepanel-admin-web/accessconsolemonitor.h/.cpp`（`AccessConsoleMonitor`）：

- **在线客户端**：定时轮询 `GroupAdminHandle::listGroups()` + `listClients(group.account, &peers)`，过滤 `online=1`，输出 `guid / name / alias / groupId / groupName / roleId / roleName / primary / transport / transportAddress / tcpConnectionId / lastSeenUs`；识别管理端客户端（`kind=server-management`）。
- **上下线事件**：对比相邻轮询快照生成 `client.online` / `client.offline`；执行 `sharepanel-supervisor status --config ...` 对比进程状态生成 `server.online` / `server.offline`；尾读 `access-server.err.log` 中服务器注册/离线行。3 秒内同 `kind+name+source` 去重，持久化到 `access-console-events.jsonl`（上限 2000 条/2MB 轮转）。
- **服务器 Web/UI 链接**：内置 7 类服务器默认端口表，可由 `--links <server-links.json>` 覆盖；`--link-host` 或 HTTP `Host` 头（自动剥离端口，兼容 IPv6 方括号）生成可点击 URL；每 3 秒 TCP 探测 Web 端口健康；`uiCommand` 支持 `%ACCOUNT%` / `%PASSWORD%` 占位符替换，仅对已登录超级管理员下发。
- **进程启停**：`/api/process/action` 通过 `sharepanel-supervisor <action> <name> --config ...` 调用守护进程控制 socket；动作白名单 `start / shutdown / stop / kill / restart`，进程名仅允许字母数字及 `_ . -`，非法请求返回 HTTP 400。

### 2.2 接口表（均需超级管理员登录）

| 接口 | 说明 |
|---|---|
| `GET /api/clients` | 当前在线客户端列表与 `onlineCount` |
| `GET /api/events?limit=&kind=` | 上下线事件（倒序，`kind` 支持 `all` / `client` / `server` 前缀过滤）与 `total` |
| `GET /api/links` | 7 类服务器的 `webUrl / uiUrl / uiKind / uiCommand / healthy / supervisorName` |
| `GET /api/state` | 在原有分组/数据库/守护进程状态基础上增加 `onlineClients` |
| `POST /api/process/action` | `{action, name}`，启动/优雅退出/重启/强杀托管进程 |

新增 CLI：`--links`、`--link-host`；`--supervisor-bin / --supervisor-config / --log-dir` 自动探测 Linux 生产默认路径，Windows 下回退到同级目录，避免尝试执行不存在的 Linux 路径。

### 2.3 Web 页面

`apps/sharepanel-admin-web/web/admin_console.html` 新增四个板块，每 5 秒与运行状态同步刷新：

- 当前在线客户端表
- 客户端与服务器上下线记录（全部 / 客户端 / 服务器过滤）
- 全部服务器 Web / UI 入口卡片（Web 直达、UI Web 直达、桌面 UI 启动提示、在线状态徽标）
- 守护进程托管与进程启停表（启动 / 退出(指令) / 重启 / 强杀(kill)，展示退出指令通道状态）

## 3. 接入服务器桌面 UI

`D:/CodeBudd/SHarePanelServer/apps/sharepanel-admin-ui` 新增 `AccessConsoleTab.h/.cpp`，在 `AdminConsoleWindow` 中作为首个「聚合监控」页签，与 Web 共用同一 `/api/*` 契约：

- 四个子页签：在线客户端、上下线事件、服务器 Web / UI 入口、进程启停。
- 服务器入口提供「Web」「UI Web」按钮（`QDesktopServices::openUrl`）和「启动桌面 UI」按钮（`QProcess::startDetached` 解析 `uiCommand`）。
- 进程启停按钮与 Web 一致，提供「启动 / 退出(指令) / 重启 / 强杀」。
- 新增 `--console-url`（默认 `http://127.0.0.1:18080/`）与 `--self-test-ms`。
- 修复 Qt 6.4.2 `configureTable()` 在 `columnCount=0` 时调用 `setSectionResizeMode` 导致 Linux 桌面 UI 段错误的问题：先 `setColumnCount` 再配置表头。

## 4. 守护进程优雅退出通讯协议

### 4.1 协议定义

守护进程启动子进程时注入：

```text
SHAREPANEL_SUPERVISOR_CHANNEL=127.0.0.1:<port>
SHAREPANEL_SUPERVISOR_PROCESS=<process name>
SHAREPANEL_SUPERVISOR_TOKEN=<random hex token>
```

子进程连接 `127.0.0.1:<port>` 并注册：

```json
{"kind":"register","process":"<name>","token":"<token>"}
```

守护进程回复 `{"kind":"registered","process":"<name>"}`。要求退出时发送：

```json
{"kind":"shutdown","process":"<name>","reason":"<text>","token":"<token>"}
```

子进程回复 `{"kind":"shutdown.ack","process":"<name>"}` 并自行退出；超时或未注册时回退 `terminate -> kill`，`kill` 通道保留。仅允许 `QHostAddress::LocalHost` 连接，注册严格校验 `process` 与 `token`。

### 4.2 实现文件

- `D:/CodeBudd/SHarePanelSupervisor/src/processcontrol.h/.cpp`：`ProcessControlChannel` 本机 TCP 监听与指令下发；修复 `disconnectFromHost()` 同步触发 `disconnected` 回调清空 `socket_` 后再解引用导致的 `QAbstractSocket::state()` 空指针崩溃。
- `D:/CodeBudd/SHarePanelSupervisor/src/processsupervisor.h/.cpp`：`shutdown()` / `killNow()` / `shutdownCapable()`，超时回退 `stop()`。
- `D:/CodeBudd/SHarePanelSupervisor/src/supervisormanager.h/.cpp`：`shutdownProcess()` / `killProcess()`；`stopAll()` 超时从 3000ms 降到 1500ms。
- `D:/CodeBudd/SHarePanelSupervisor/src/controlserver.cpp`：`shutdown <name>` / `kill <name>`，`stop <name>` 映射到 `shutdownProcess()`。
- `D:/CodeBudd/SHarePanelSupervisor/src/main.cpp`：新增 `SIGTERM/SIGINT` 自管道转发，使 `aboutToQuit` 能有序拉起 `stopAll()`，避免 systemd 停止时孤儿进程导致 90 秒超时；CLI 帮助补充 `shutdown` / `kill`。
- `D:/CodeBudd/SHarePanelSupervisor/src/webconsole.cpp`、`webconsole_html.h`、`apps/supervisor-ui/main.cpp`：Web/托盘 UI 按钮改为「退出(指令)」「强杀(kill)」，显示退出通道状态。

### 4.3 公共客户端组件与接入范围

公共头文件 `include/SharePanel/Supervisor/SupervisorControl.h`（header-only，已复制到各独立工程 `include/SharePanel/Supervisor/`）：

| 服务器/进程 | 入口 | 退出处理 |
|---|---|---|
| 接入服务器 | `SHarePanelServer/apps/sharepanel-node/main.cpp` | `app.quit()` |
| 接入服务器 Web | `SHarePanelServer/apps/sharepanel-admin-web/main.cpp` | `app.quit()` |
| 网关管理服务器 | `SHarePanelServer/apps/sharepanel-intermediate/main.cpp` | `drainAndStop()` |
| 音视频管理服务器 | `SHarePanelPlayerGroupServer/apps/player-group-server/main.cpp` | `g_stopRequested = 1`（走排空流程） |
| 音视频管理 UI | `SHarePanelPlayerGroupServer/apps/player-management-ui/main.cpp` | `app.quit()` |
| 主播/分播播放器 | `SHarePanelPlayerGroupServer/apps/sharepanel-player/main.cpp` | `g_stopRequested = 1`（走 stopTimer 排空） |
| 表演服务器 | `SHarePanelLightShowServer/app/main.cpp` | `app.quit()`（触发 `aboutToQuit` 自动保存项目） |
| 分组通讯转接服务器 | `SHarePanelGroupServer/apps/sharepanel-group-server/main.cpp` | `shutdown()`（停止 Web/分组/子进程） |
| 文件服务器 | `SHarePanelFileServer/fileserver/src/main.cpp` | `g_stopRequested = 1`（排空传输任务） |

## 5. 验证结果

| 场景 | 结果 |
|---|---|
| Windows 守护进程 Web/UI E2E（SW-01~SW-10） | 10/10 PASS |
| Linux 守护进程 Web/UI E2E（SW-01~SW-10） | 10/10 PASS |
| 接入服务器聚合监控 E2E（AC-01~AC-06，Windows → 生产 18080） | 13/13 PASS（140 条真实上下线事件、5 在线客户端、7 服务器入口） |
| 接入服务器聚合监控 E2E（Linux 本机 18080） | 13/13 PASS |
| 桌面 UI 自检（Windows / Linux） | `UI_READY ...` 均 PASS |
| 生产真实进程优雅退出（`access-server-web`） | `shutdown_command` → `exitCode=0 status=normal`，随后 `start` 恢复 HTTP 200 |
| 生产 10 个托管进程退出通道 | 10/10 `shutdownCapable=true`、`controlChannel=registered` |
| 生产全模块回归 `server_full_regression.py` | 44/44 PASS |
| Linux 音视频管理 E2E | 24/24 PASS |

## 6. 生产部署要点

- 守护进程 Web 监听 `19620`；接入服务器 Web `18080` 与桌面 UI 均纳入守护进程托管。
- systemd 单元 `/etc/systemd/system/sharepanel-supervisor.service` 增加 `TimeoutStopSec=25`，配合自管道 SIGTERM 处理，重启不再卡在 90 秒。
- 表演服务器可执行文件路径 `/home/xong/SHarePanelLightShowServer/bin/linux-x86-64/lightshow-server` 需以原子 `cp + mv` 方式更新（运行中不可直接覆盖）。
- 全部聚合 API 要求超级管理员会话；进程名与动作白名单校验防止任意命令执行。
