# 接入服务器聚合 Web/UI 与守护进程优雅退出通讯接口

## 1. 目标与范围

1. **接入服务器聚合控制台**：把当前全部在线接入客户端、客户端/服务器上下线记录与守护进程托管进程启停统一呈现在一个 Web 页面和一个桌面 UI 中。各服务器的 Web 地址统一由守护进程 Web 控制台（`webUrl` 列）提供，接入服务器不再重复嵌入其他服务器链接。
2. **守护进程优雅退出通讯接口**：除 `kill` 外，约定本机带 token 的通讯协议，由守护进程向被托管服务器发送 `shutdown` 指令，服务器收到后自行完成收尾并退出；`kill` 通道保留作为兜底。
3. **守护进程 UI 显隐控制指令**：复用同一控制通道下发 `ui.visibility`，由守护进程管理页面/任务托盘 UI 统一显示或隐藏各服务器桌面 UI（支持全局与单进程），并接收 `ui.visibility.ack` 回执。

## 2. 接入服务器聚合 Web

### 2.1 新增组件

`D:/CodeBudd/SHarePanelServer/apps/sharepanel-admin-web/accessconsolemonitor.h/.cpp`（`AccessConsoleMonitor`）：

- **在线客户端**：定时轮询 `GroupAdminHandle::listGroups()` + `listClients(group.account, &peers)`，过滤 `online=1`，输出 `guid / name / alias / groupId / groupName / roleId / roleName / primary / transport / transportAddress / tcpConnectionId / lastSeenUs`；识别管理端客户端（`kind=server-management`）。
- **上下线事件**：对比相邻轮询快照生成 `client.online` / `client.offline`；执行 `sharepanel-supervisor status --config ...` 对比进程状态生成 `server.online` / `server.offline`；尾读 `access-server.err.log` 中服务器注册/离线行。3 秒内同 `kind+name+source` 去重，持久化到 `access-console-events.jsonl`（上限 2000 条/2MB 轮转）。
- **服务器 Web 地址**：由守护进程 Web 控制台的 `webUrl` 列统一提供，接入服务器不再维护独立链接表、`/api/links` 或端口探测。
- **进程启停**：`/api/process/action` 通过 `sharepanel-supervisor <action> <name> --config ...` 调用守护进程控制 socket；动作白名单 `start / shutdown / stop / kill / restart`，进程名仅允许字母数字及 `_ . -`，非法请求返回 HTTP 400。

### 2.2 接口表（按免登录 / 需登录分级）

| 接口 | 鉴权 | 说明 |
|---|---|---|
| `GET /`、`GET /api/clients` | **免登录** | 首个页面及当前在线客户端列表与 `onlineCount`（连接时间、IP、MAC、ID/GUID、账号等） |
| `GET /api/session`、`GET /login`、`POST /api/login` | 免登录 | 会话状态与超级管理员登录页 / 登录接口 |
| `GET /api/events?limit=&kind=` | 超级管理员登录 | 上下线事件（倒序，`kind` 支持 `all` / `client` / `server` 前缀过滤）与 `total` |
| `GET /api/state` | 超级管理员登录 | 在原有分组/数据库/守护进程状态基础上增加 `onlineClients` |
| `POST /api/process/action` | 超级管理员登录 | `{action, name}`，启动/优雅退出/重启/强杀托管进程 |

> 前后次序规则：**接入服务器第一个页面（客户端连接监控）无需账号密码**；只有点击标题栏右侧「SharePanel 超级管理员控制台」进入 `/super/`（设置数据库、分组、账号、进程启停等）时才需要超级管理员账号密码（`admin/admin`）。未登录访问 `/super/` 显示登录页，登录后跳回 `/super/`；未登录访问管理 API 返回 HTTP 401。

`--supervisor-bin / --supervisor-config / --log-dir` 自动探测 Linux 生产默认路径，Windows 下回退到同级目录，避免尝试执行不存在的 Linux 路径。

### 2.3 Web 页面（接入监控页 + 超级管理员控制台页）

接入服务器 Web 拆分为两个同进程页面：

| 路径 | 鉴权 | HTML 文件 | 内容 |
|---|---|---|---|
| `GET /` | **免登录** | `apps/sharepanel-admin-web/web/access_clients.html` | **客户端连接监控**：当前所有在线客户端的连接时间、IP、MAC、ID(GUID)、账号、名称/别名、分组、角色、主/从、传输/地址、在线时长、最近活跃；标题栏右侧嵌入「SharePanel 超级管理员控制台」入口（`href="/super/"`），已登录时显示退出登录 |
| `GET /super/` | 需超级管理员登录 | `apps/sharepanel-admin-web/web/super_admin_console.html` | **SharePanel 超级管理员控制台**：运行状态、客户端与服务器上下线记录、守护进程托管与进程启停、分组管理、程序类型、分组角色、客户端账号管理；标题栏右侧提供返回「接入服务器客户端监控」入口 |

- IP 来源于 TCP 会话 `route.host`（`TcpServerChannel::peerAddress/peerPort`）；MAC 由服务器 ARP 缓存（`/proc/net/arp`、`ip neigh show`、Windows `arp -a`）按 IP 反查，同局域网终端可显示真实 MAC，跨网段/本机回环显示 `-`；连接时间来源于 `GroupSharedState::GroupSessionRecord::connectedAtUs`。
- 超级管理员控制台保留「守护进程托管与进程启停表」（启动 / 退出(指令) / 重启 / 强杀(kill)）；各服务器 Web 地址在守护进程 Web 控制台查看。
- CLI `--html`（默认 `access_clients.html`）与 `--super-html`（默认同目录 `super_admin_console.html`，环境变量 `SHAREPANEL_ADMIN_HTML` / `SHAREPANEL_SUPER_ADMIN_HTML`）可分别指定两个页面路径。

## 3. 接入服务器桌面 UI

`D:/CodeBudd/SHarePanelServer/apps/sharepanel-admin-ui` 新增 `AccessConsoleTab.h/.cpp`，在 `AdminConsoleWindow` 中作为首个「聚合监控」页签，与 Web 共用同一 `/api/*` 契约：

- 三个子页签：在线客户端（免登录显示）、上下线事件与进程启停（需超级管理员登录）。
- 工具栏提供「打开客户端连接监控 Web」与「打开超级管理员控制台 Web」两个入口。
- 服务器 Web 地址统一在守护进程 Web 控制台查看。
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

子进程连接 `127.0.0.1:<port>` 并注册（支持桌面 UI 子进程与服务器进程同时注册同一 `<process>/<token>`）：

```json
{"kind":"register","process":"<name>","token":"<token>","uiCapable":true}
```

守护进程回复 `{"kind":"registered","process":"<name>"}`。要求退出时发送：

```json
{"kind":"shutdown","process":"<name>","reason":"<text>","token":"<token>"}
```

子进程回复 `{"kind":"shutdown.ack","process":"<name>","token":"<token>"}` 并自行退出；超时或未注册时回退 `terminate -> kill`，`kill` 通道保留。仅允许 `QHostAddress::LocalHost` 连接，注册与所有入站指令均严格校验 `process` 与 `token`。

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
| 接入服务器桌面 UI | `SHarePanelServer/apps/sharepanel-admin-ui/main.cpp` | 响应 UI 显隐 `window.setVisible(visible)`（`uiCapable=true`） |

## 5. 守护进程 UI 显隐控制指令

### 5.1 协议与状态

`ProcessControlChannel` 由单 socket 扩展为多连接广播，允许同一进程的服务器主体与独立桌面 UI 子进程同时 attach 同一 channel；`register` 增加 `uiCapable` 字段，`/api/state` 每进程增加 `uiCapable / uiVisible / uiApplied`。

```json
{"kind":"ui.visibility","process":"<name>","token":"<token>","visible":false}
{"kind":"ui.visibility.ack","process":"<name>","token":"<token>","visible":false,"applied":true}
```

`ProcessSupervisor::setUiVisible(bool)` 保持 `desiredUiVisible_`，当连接尚未注册时先记录期望状态，注册信号触发后自动补发（进程重启后仍保持隐藏/显示状态）。`SupervisorManager` 提供 `setAllUiVisible(bool)` / `setUiVisible(name, visible)`，`ControlServer` 提供 `ui-show [name]` / `ui-hide [name]`。

### 5.2 Web / 托盘 UI 入口

- `POST /api/ui/visibility`：`{"visible":false}` 全局操作；`{"name":"av-management-ui","visible":false}` 单进程操作；进程名与参数白名单校验。
- Web 与任务托盘 UI 顶部增加「显示所有 UI」「隐藏所有 UI」，进程表增加每进程「显示 UI」「隐藏 UI」与 UI 显隐徽标、汇总卡片「UI 可见 X / Y」。
- 进程表统一展示：中文名称（配置 `displayName`，按 `SERVER_NAMING_AND_RUNTIME_SPEC.md` 第 7 节登记）、进程名、Web 地址（配置 `webUrl`，可点击直达服务器自带 Web）、在线状态（在线/离线/异常）、状态、健康、PID、启动时间/运行时长（来自 `startedAtMs`）、重启次数、退出码、探针/自启动与退出指令通道、命令、操作；Web 每 2 秒自动刷新，托盘 UI 同步列结构。
- 接入服务器 Web `18080` 已内嵌于 `sharepanel-node`（不再有独立 `access-server-web` 进程）；新增日志服务器 `19630` 由守护进程统一托管，全部服务器日志按 `unified-log-v1` 集中报送，详见 `SERVER_NAMING_AND_RUNTIME_SPEC.md` §2、§9。
- 公共组件 `SupervisorControl::attach(app, onShutdown, onUiVisibility, uiCapable)` 已在 `player-management-ui`、`group-management-ui`、`sharepanel-admin-ui` 中接入，收到指令后调用 `setVisible(visible)` 并回 `ui.visibility.ack`。

## 6. 验证结果

| 场景 | 结果 |
|---|---|
| Linux 守护进程 Web/UI E2E（SW-01~SW-13，192.168.1.13 X11 桌面） | 13/13 PASS |
| 接入服务器聚合监控 E2E（AC-01~AC-07，Windows → 生产 18080） | 13/13 PASS（真实上下线事件、在线客户端、7 服务器入口） |
| 接入服务器聚合监控 E2E（Linux 本机 18080） | 13/13 PASS |
| 桌面 UI 自检（Windows / Linux） | `UI_READY ...` 均 PASS |
| 生产真实进程优雅退出（`access-server-web`） | `shutdown_command` → `exitCode=0 status=normal`，随后 `start` 恢复 HTTP 200 |
| 生产 11 个托管进程退出通道 | 11/11 `shutdownCapable=true`、`controlChannel=registered` |
| 生产 UI 显隐指令（全局隐藏/显示） | `commandCount=11`，3 个 `uiCapable` 进程 `uiVisible=false/true, uiApplied=true`；X11 窗口数 5 → 2 → 5 |
| 生产全模块回归 `server_full_regression.py` | 44/44 PASS |
| Linux 音视频管理 E2E | 24/24 PASS |

## 7. 生产部署要点

- 守护进程 Web 监听 `19620`；接入服务器 Web `18080`、接入服务器桌面 UI `access-server-ui` 与音视频管理 UI `av-management-ui` 均纳入守护进程托管，共 11 个进程。
- systemd 单元 `/etc/systemd/system/sharepanel-supervisor.service` 增加 `TimeoutStopSec=25`，配合自管道 SIGTERM 处理，重启不再卡在 90 秒。
- 表演服务器可执行文件路径 `/home/xong/SHarePanelLightShowServer/bin/linux-x86-64/lightshow-server` 需以原子 `cp + mv` 方式更新（运行中不可直接覆盖）。
- 全部聚合 API 要求超级管理员会话；进程名与动作白名单校验防止任意命令执行；守护进程控制通道仅允许本机连接并校验随机 token。
