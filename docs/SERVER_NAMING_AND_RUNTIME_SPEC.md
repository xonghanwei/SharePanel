# SharePanel 服务器统一命名、启动与鉴权规范

版本：v1.0（2026-12-24）
适用范围：`192.168.1.13` 单机部署的全部服务器进程；后续新增服务器按本规范扩展。

## 1. 统一命名（旧名 → 新名）

| 目录 | 旧称 | **正式名称** | 类型 | 职责 |
|---|---|---|---|---|
| `D:/CodeBudd/SHarePanelServer` | 上层服务器 / 中心服务器 | **接入服务器**（Access Server） | 入口服务器 | 全部客户端统一从本服务器进入；完成账号密码鉴权、角色判定与分组分配，再把客户端分配到对应功能服务器 |
| `D:/CodeBudd/SHarePanelPlayerGroupServer` | 音视频管理平台 / 播放器分组服务器 | **音视频管理服务器** | 功能服务器 | 主播/分播房间管理、同步仲裁、文件推送拉取、画面帧上报与监控电视墙 |
| `D:/CodeBudd/SHarePanelGateway/gateway-server` | 网关管理平台（分组服务器） | **网关管理服务器** | 功能服务器 | 网关客户端接入、协议转换/透传、点表与上端/下端通讯接口 |
| `D:/CodeBudd/SHarePanelLightShowServer` | 灯光秀服务器 / LightShowServer | **表演服务器** | 功能服务器 | 时间轴队列、事件卡片、Modbus/ArtNet 下发、表演控制 |
| `D:/CodeBudd/SHarePanelGroupServer` | 分组服务器 | **分组通讯转接服务器** | 功能服务器 | 承载排除网关客户端与音视频播放客户端以外的其他客户端集合；组内通讯转接与跨组上行 |
| `D:/CodeBudd/SHarePanelFileServer` | 文件服务器 | **文件服务器** | 功能服务器 | 文件推送/拉取、节点管理、目录与传输任务 |
| `D:/CodeBudd/SHarePanelLogServer` | — | **日志服务器** | 功能服务器 | 集中接收、存储、检索全部服务器按统一格式上报的日志 |
| `D:/CodeBudd/SHarePanelSupervisor` | 守护进程 | **守护进程**（Supervisor） | 进程管理 | 按配置拉起、监控、健康探针与异常重启接入服务器及全部功能服务器 |

> 服务器统一运行在单台服务器主机（`192.168.1.13`），**不做跨机部署**。
> 分组通讯转接服务器与其余功能服务器共用同一基类 `SharePanel::GroupServerBase`，但身份与业务实现相互独立。

## 2. 启动与鉴权规则

1. **统一由守护进程启动**：`sharepanel-supervisor` 按 `config/sharepanel-supervisor.json` 拉起接入服务器与全部功能服务器，并负责健康探针、日志轮转与故障重启；守护进程自身由 systemd 单元托管开机自启。各服务器不再各自独立配置 systemd 常驻单元。**守护进程是守护服务器程序，只用于服务器进程管理；客户端不进入守护进程，不向守护进程登录或连接业务流量。**
2. **单机部署**：所有服务器监听在同一主机，进程间通过本机地址 `127.0.0.1` 交互；对外客户端接入统一使用服务器主机局域网 IP `192.168.1.13`。
3. **鉴权职责集中在接入服务器**：
   - 所有客户端的账号密码、角色、分组归属与分配令牌（`dispatchToken`）由**接入服务器**统一鉴权并下发。
   - **功能服务器统一不做客户端账号密码鉴权**；仅校验接入服务器签发的分组分配令牌，防止绕过接入服务器直接加入分组。
   - 功能服务器自身不参与客户端身份判定，也不改写上层 `group_servers` 绑定。
4. **独立监听接口**：每个服务器有独立的监听端口，端口清单见第 3 节，互不复用。
5. **Web 接口为必备能力，且必须与服务器同进程**：每个服务器必须自带 HTTP Web 接口（Web 页面），由服务器进程自身监听并启动，**不允许把 Web 拆成单独的进程**；可观察当前运行状态及各自业务功能，**不再在服务器 Web 页面上显示日志信息**。私网/本机访问控制由各服务器 Web 基类统一处理。
   - 接入服务器 Web `18080` 已内嵌进 `sharepanel-node`（`--web-port 18080`），原独立进程 `access-server-web` / `sharepanel-admin-web` 不再由守护进程托管。
   - 其余功能服务器的 Web 均在各自主进程内启动：网关管理 `19622`、音视频管理 `19610`、表演 `18081`、分组通讯转接 `19612`、文件 `19606`、日志 `19630`，以及守护进程 `19620`。
6. **日志集中管理**：全部服务器与守护进程统一按 `unified-log-v1`（见第 8 节）把日志报送日志服务器 `19630`，由日志服务器集中存储与检索；守护进程自身 stdout/stderr 日志同样报送。所有服务器 Web 页面不再显示日志，日志统一在日志服务器 Web `19630` 查看，并支持按日期筛选某一天的全部日志。

## 3. 监听端口与 Web 接口清单

| 服务器 | 进程/可执行 | 业务监听 | Web 接口 | 状态 API（不含日志查询） |
|---|---|---|---|---|
| 接入服务器 | `sharepanel-node` | `19600/tcp` 客户端接入 | `18080`（**内嵌于 `sharepanel-node`**；`/` 免登录，`/super/` 需超级管理员登录） | `/api/clients`、`/api/session`（免登录）；`/api/state`、`/api/groups`、`/api/client-accounts`、`/api/roles`、`/api/program-types`、`/api/events`、`/api/process/action`（需登录） |
| 网关管理服务器 | `sharepanel-intermediate` | `19601/tcp` 成员接入 | `19622`（内嵌） | `/api/state`、`/api/status` |
| 音视频管理服务器 | `sharepanel-player-group-server` | `19602/tcp` 控制口、`19604/tcp` 成员接入 | `19610`（WS `19611`） | `/api/rooms`、`/api/players`、`/api/frames`、`/api/files`、`/ws/monitor` |
| 表演服务器 | `lightshow-server` | `18081/tcp` Web + 控制 | `18081` | `/api/status`、`/api/state`、`/api/queues`、`/api/control` |
| 分组通讯转接服务器 | `sharepanel-group-server` | `19621/tcp` 成员接入 | `19612`（WS `19613`） | `/api/state`、`/api/groups`、`/api/config`、`/ws/monitor` |
| 文件服务器 | `FileServer` | `19605/tcp` 文件传输 | `19606` | `/api/state`、`/api/nodes`、`/api/tree`、`/api/transfers`、`/api/transfer` |
| 日志服务器 | `sharepanel-log-server` | `19630/tcp` Web + 日志接收 | `19630`（同进程） | `/api/state`、`/api/logs?date=YYYY-MM-DD&limit=0`、`/api/dates`、`/api/servers`、`/api/ingest`、`/api/health` |

> 统一契约：七台服务器均提供 `GET /`（状态/业务页面，**不显示日志**）与 `GET /api/state`（运行状态），且 Web 与服务器同进程，由回归用例 `CM-09`、`CM-10`、`CM-11` 强制校验。**除日志服务器 `19630` 外，任何服务器（含守护进程 `19620`）均不提供 `/api/logs` 日志查询接口，访问返回 404；桌面 UI 与托盘 UI 同样不显示日志。** 其余功能服务器 Web 无登录门槛且仅限本机/私网访问。守护进程 Web `19620` 与任务托盘 UI 的进程表展示每进程 `webUrl`（可点击直达）；**接入服务器 Web 不再重复嵌入其他服务器的 Web 链接**（`AC-04` 校验）。
>
> 接入服务器 `18080` 首个页面 `/`（客户端连接监控）**免登录**，聚焦「当前在线客户端」连接信息（连接时间、IP、MAC、ID/GUID、账号等），标题栏右侧仅嵌入「SharePanel 超级管理员控制台」入口（`href="/super/"`）；只有进入超级管理员控制台 `/super/`（设置服务器数据库、分组/程序类型/角色/账号与进程启停）时才需要超级管理员账号密码（`admin/admin`），未登录访问 `/super/` 显示登录页、管理 API 返回 401（`AC-08`~`AC-10` 校验）。
>
> 主播 / 分播播放器是客户端，不运行在服务器主机上，也不进入守护进程；它们从客户端设备经接入服务器鉴权后连接音视频管理服务器 `19604`。音视频管理服务器的房间内本地分播副本 `localReplica` 已停用，服务器主机不再运行任何播放器客户端或桌面 UI 进程。

## 4. 分组身份与客户端集合

| 分组 | 归属服务器 | 客户端集合 | `program_type_id` | 分配令牌 |
|---|---|---|---|---|
| `1001` 网关域 | 网关管理服务器 | 网关客户端 | 0 | `gateway-gs-token` |
| `1002` 播放域 | 音视频管理服务器 | 主播 / 分播等音视频播放客户端 | 0 | `player-gs-token` |
| `1003` 其他客户端域 | 分组通讯转接服务器 | 排除网关客户端与音视频播放客户端以外的其他客户端 | 2003 其他客户端 | `group-gs-token` |

## 5. 新增服务器定义模板

后续新增功能服务器时按以下模板登记，避免命名与端口冲突：

```text
正式名称：<功能>服务器（功能服务器）
目录：D:/CodeBudd/<工程目录>
守护进程名：<function>-server
业务监听端口：196xx/tcp（同主机独立）
Web 接口：196xx+1 或 18xxx/tcp，**内嵌于本服务器进程**，必须提供 /api/state、/api/logs 与页面 /
守护进程配置：displayName（中文名称）+ webUrl（Web 地址），由守护进程页面展示
日志：通过 SharePanel/Logging/LogForwarder.h 统一上报日志服务器 19630
鉴权：不做客户端账号密码鉴权，只校验接入服务器签发的 dispatchToken
基类：继承 SharePanel::GroupServerBase（分组类功能服务器）或独立服务框架
```

## 6. 旧称对照速查

| 原称呼 | 现称呼 |
|---|---|
| 上层服务器 / 中心服务器 | 接入服务器 |
| 网关管理平台 | 网关管理服务器 |
| 音视频管理平台 | 音视频管理服务器 |
| 分组服务器 | 分组通讯转接服务器 |
| 表演 / LightShowServer | 表演服务器 |
| 文件服务器 | 文件服务器 |

## 7. 中文名称登记与展示

守护进程仅托管 7 台服务器进程，每项均须填写 `displayName`（中文名称），并按第 1 节正式名称保持一致；控制指令与进程标识仍使用英文 `name`。桌面 UI 与播放器客户端均不列入守护进程配置。

| 守护进程 `name` | `displayName`（中文名称） | 归类 |
|---|---|---|
| `sharepanel-supervisor` | 守护进程 | 进程管理 |
| `access-server` | 接入服务器 | 入口服务器 |
| `gateway-management-server` | 网关管理服务器 | 功能服务器 |
| `av-management-server` | 音视频管理服务器 | 功能服务器 |
| `packet-relay-server` | 分组通讯转接服务器 | 功能服务器 |
| `show-server` | 表演服务器 | 功能服务器 |
| `file-server` | 文件服务器 | 功能服务器 |
| `log-server` | 日志服务器 | 功能服务器 |

统一契约：
- 守护进程 Web `19620` 与任务托盘 UI 的进程表展示「中文名称 / 进程名 / Web 地址 / 在线状态 / 状态 / 健康 / PID / 启动时间·运行时长 / 重启 / 退出码 / 探针与自启动 / 命令 / 操作」，`webUrl` 可点击直达对应服务器 Web 页面。
- 守护进程 `/api/state` 顶层含 `displayName="守护进程"`，`processes[]` 每项含 `displayName`、`webUrl`、`startedAtMs`、`pid`、`state`、`health`。
- 七台服务器的 `/api/state` 均含 `displayName`，与上表正式名称一致（回归用例 `CM-09`、`CM-10` 强制校验）。

## 8. 统一日志格式（unified-log-v1）

守护进程与全部服务器（含各自 Web/UI）的全部运行日志、上下线事件与事件 `jsonl` 统一使用公共头 `SharePanel/Logging/UnifiedLog.h` 定义的 6 字段格式；各服务原有字段作为兼容项保留：

| 字段 | 含义 | 说明 |
|---|---|---|
| `timestamp` | 时间 | `YYYY-MM-DD HH:mm:ss.zzz` 本地时间 |
| `server` | 来源服务器中文名称 | 按第 1 节正式名称填写（如「守护进程」「接入服务器」「音视频管理服务器」） |
| `object` | 消息对象 | 目标进程名 / 分组 / 客户端 GUID / 文件等；当前服务器无此概念时**省略该字段** |
| `event` | 事件 | 如 `start`、`shutdown`、`client.online`、`group.command.ack`、`process.output`、`file.log`、`show.log` |
| `type` | 消息类型 | `INFO` / `WARN` / `ERROR` / `DEBUG` / `AUDIT` |
| `message` | 消息内容 | 具体日志文本 |

守护进程 `/api/logs` 与接入服务器 `/api/logs` 返回 `format="unified-log-v1"`；日志服务器 Web `19630` 按 `[timestamp] [server] [object] [event] [type] message` 展示统一格式。回归用例 `SW-03`、`CM-09`、`CM-11` 强制校验统一字段。

## 9. 日志服务器与日志集中管理

- 统一由 `sharepanel-log-server`（日志服务器，Web `19630`）接收、存储与检索全部服务器及守护进程的 `unified-log-v1` 日志。**只有日志服务器提供日志查看与 `/api/logs` 查询；其余服务器与守护进程既不在 Web/桌面 UI 显示日志，也不提供 `/api/logs` 查询接口（404），本地输出文件仅作为上报缓冲，不作为查询入口。**
- 所有进程通过公共头 `SharePanel/Logging/LogForwarder.h` 批量异步上报 `POST /api/ingest`；上报地址由环境变量 `SHAREPANEL_LOG_SERVER_URL` 覆盖，默认 `http://127.0.0.1:19630/api/ingest`（设为 `0/off/none` 可关闭）。发送失败时本地缓存重试，不丢日志。
- 日志服务器按来源中文名称分目录落盘 `<storageDir>/<server>/YYYY-MM-DD.jsonl`，同时维护内存环形缓冲；Web `19630` 提供**日期选择（今天 / 全部日期 / 指定日期）**、服务器、消息类型、事件、关键字过滤与自动刷新；`/api/logs?date=YYYY-MM-DD&limit=0` 直接从磁盘读取该日期所有服务器的全量日志，不受内存环形缓冲上限影响；`/api/dates` 返回可用日期列表，`/api/state`、`/api/logs`、`/api/servers` 均返回统一格式。
- 接入来源合并点：守护进程事件 `jsonl`、托管进程 stdout/stderr 尾读、**守护进程自身 systemd stdout/stderr（`supervisor-daemon.log`，`object=supervisor-daemon`）**、分组类基类 `GroupServerLogBase::append()`、接入服务器聚合上下线事件、表演服务器 `WebServer::logMessage`、文件服务器 `Log::appendRingLocked`。
- 回归用例 `CM-11` 校验日志服务器集中收录 ≥5 类服务器的统一格式日志、按日期筛选全量日志与守护进程自身日志上报；`CM-09` / `CM-10` / `SW-13` 校验各服务器 Web 页面不含日志面板。各服务器本地仍保留日志文件作为兜底，日常查询统一在日志服务器完成。

## 10. 软件看门狗（全服务器强制）

所有服务器进程（接入服务器、网关管理服务器、音视频管理服务器、表演服务器、分组通讯转接服务器、文件服务器、日志服务器）与守护进程均必须内嵌公共头 `SharePanel/Runtime/ProcessWatchdog.h` / `SoftwareWatchdog.h` 提供的软件看门狗，防止任一线程卡住、死锁或事件循环停止推进后进程仍保留 PID 与监听端口而无法退出。

- **实现原理**：独立 `std::thread`（线程名 `sharepanel-watchdog`）只读取原子心跳计数，不获取业务层任何锁；心跳由所在事件循环的 `QTimer` 定期刷新。事件循环阻塞超过阈值即判定卡死，先向 stderr 输出一条 `unified-log-v1` 的 `watchdog.timeout` ERROR 日志（由守护进程尾读转发日志服务器），再写线程状态诊断，最后以退出码 `70` 调用 `std::_Exit()` 强制结束进程，由守护进程/systemd 重启恢复。
- **统一参数**（CLI 与环境变量等价，默认启用）：
  - `--watchdog-timeout-ms` / `SHAREPANEL_WATCHDOG_TIMEOUT_MS`：静默超时阈值，默认 `30000` ms，`0` 关闭。
  - `--watchdog-heartbeat-ms` / `SHAREPANEL_WATCHDOG_HEARTBEAT_MS`：心跳间隔，默认 `1000` ms。
  - `--watchdog-dump` / `SHAREPANEL_WATCHDOG_DUMP`：诊断文件路径，默认写 stderr。
  - `--watchdog-self-test-ms` / `SHAREPANEL_WATCHDOG_SELF_TEST_MS`：阻塞事件循环以验证看门狗，预期以 `70` 退出。
- **多线程保护**：分组通讯转接服务器除主事件循环看门狗外，每个分组工作线程还各自持有一个独立 `ProcessWatchdog`（`object=group-<groupId>`），任一分组线程卡死同样触发进程退出。
- **与优雅退出并存**：`shutdown` 指令通道与 `kill` 兜底保持不变；看门狗只处理「连优雅退出指令都无法处理」的卡死场景。回归用例 `WD-01`、`WD-02`、`CM-12`、`SW-14` 强制校验。
