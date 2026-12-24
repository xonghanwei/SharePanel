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
| `D:/CodeBudd/SHarePanelSupervisor` | 守护进程 | **守护进程**（Supervisor） | 进程管理 | 按配置拉起、监控、健康探针与异常重启接入服务器及全部功能服务器 |

> 服务器统一运行在单台服务器主机（`192.168.1.13`），**不做跨机部署**。
> 分组通讯转接服务器与其余功能服务器共用同一基类 `SharePanel::GroupServerBase`，但身份与业务实现相互独立。

## 2. 启动与鉴权规则

1. **统一由守护进程启动**：`sharepanel-supervisor` 按 `config/sharepanel-supervisor.json` 拉起接入服务器与全部功能服务器，并负责健康探针、日志轮转与故障重启；守护进程自身由 systemd 单元托管开机自启。各服务器不再各自独立配置 systemd 常驻单元。
2. **单机部署**：所有服务器监听在同一主机，进程间通过本机地址 `127.0.0.1` 交互；对外客户端接入统一使用服务器主机局域网 IP `192.168.1.13`。
3. **鉴权职责集中在接入服务器**：
   - 所有客户端的账号密码、角色、分组归属与分配令牌（`dispatchToken`）由**接入服务器**统一鉴权并下发。
   - **功能服务器统一不做客户端账号密码鉴权**；仅校验接入服务器签发的分组分配令牌，防止绕过接入服务器直接加入分组。
   - 功能服务器自身不参与客户端身份判定，也不改写上层 `group_servers` 绑定。
4. **独立监听接口**：每个服务器有独立的监听端口，端口清单见第 3 节，互不复用。
5. **Web 接口为必备能力**：每个服务器必须提供 HTTP Web 接口，可观察当前运行状态、运行日志及各自业务功能；私网/本机访问控制由各服务器 Web 基类统一处理。

## 3. 监听端口与 Web 接口清单

| 服务器 | 进程/可执行 | 业务监听 | Web 接口 | 状态/日志 API |
|---|---|---|---|---|
| 接入服务器 | `sharepanel-node` | `19600/tcp` 客户端接入 | `18080`（`sharepanel-admin-web`，需超级管理员登录） | `/api/state`、`/api/logs`、`/api/session`、`/api/groups`、`/api/client-accounts`、`/api/roles`、`/api/program-types` |
| 网关管理服务器 | `sharepanel-intermediate` | `19601/tcp` 成员接入 | `19622`（内嵌） | `/api/state`、`/api/status`、`/api/logs` |
| 音视频管理服务器 | `sharepanel-player-group-server` | `19602/tcp` 控制口、`19604/tcp` 成员接入 | `19610`（WS `19611`）；配套桌面+Web `19710`（WS `19711`） | `/api/rooms`、`/api/players`、`/api/frames`、`/api/files`、`/api/logs`、`/ws/monitor` |
| 表演服务器 | `lightshow-server` | `18081/tcp` Web + 控制 | `18081` | `/api/status`、`/api/state`、`/api/queues`、`/api/logs`、`/api/control` |
| 分组通讯转接服务器 | `sharepanel-group-server` | `19621/tcp` 成员接入 | `19612`（WS `19613`） | `/api/state`、`/api/groups`、`/api/config`、`/api/logs`、`/ws/monitor` |
| 文件服务器 | `FileServer` | `19605/tcp` 文件传输 | `19606` | `/api/state`、`/api/nodes`、`/api/tree`、`/api/transfers`、`/api/logs`、`/api/transfer` |

> 统一契约：六台服务器均提供 `GET /`（状态/日志/业务页面）、`GET /api/state`（运行状态）与 `GET /api/logs?limit=N`（运行日志），由回归用例 `CM-09` 强制校验。接入服务器页面与 API 需超级管理员登录，其余功能服务器 Web 无登录门槛且仅限本机/私网访问。
>
> 播放器终端（主播 / 分播）不是服务器，由守护进程一并托管，作为客户端连接音视频管理服务器 `19604`。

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
Web 接口：196xx+1 或 18xxx/tcp，必须提供 /api/state、/api/logs 与页面 /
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

所有服务器（含守护进程及其托管的 Web/UI、播放器进程）均须在守护进程配置中填写 `displayName`（中文名称），并按第 1 节正式名称保持一致；控制指令与进程标识仍使用英文 `name`。

| 守护进程 `name` | `displayName`（中文名称） | 归类 |
|---|---|---|
| `sharepanel-supervisor` | 守护进程 | 进程管理 |
| `access-server` | 接入服务器 | 入口服务器 |
| `access-server-web` | 接入服务器 Web 控制台 | 接入服务器 Web |
| `access-server-ui` | 接入服务器聚合监控界面 | 接入服务器桌面 UI |
| `gateway-management-server` | 网关管理服务器 | 功能服务器 |
| `av-management-server` | 音视频管理服务器 | 功能服务器 |
| `av-management-ui` | 音视频管理服务器桌面界面 | 配套桌面 UI |
| `packet-relay-server` | 分组通讯转接服务器 | 功能服务器 |
| `show-server` | 表演服务器 | 功能服务器 |
| `file-server` | 文件服务器 | 功能服务器 |
| `player-primary` | 主播播放器 | 播放器终端 |
| `player-replica-1` | 分播播放器 | 播放器终端 |

统一契约：
- 守护进程 Web `19620` 与任务托盘 UI 的进程表展示「中文名称 / 进程名 / 在线状态 / 状态 / 健康 / PID / 启动时间·运行时长 / 重启 / 退出码 / 探针与自启动 / 命令 / 操作」。
- 守护进程 `/api/state` 顶层含 `displayName="守护进程"`，`processes[]` 每项含 `displayName`、`startedAtMs`、`pid`、`state`、`health`。
- 六台服务器的 `/api/state` 均含 `displayName`，与上表正式名称一致（回归用例 `CM-09`、`CM-10` 强制校验）。

## 8. 统一日志格式（unified-log-v1）

守护进程与六台服务器（含各自 Web/UI）的全部运行日志、上下线事件与事件 `jsonl` 统一使用公共头 `SharePanel/Logging/UnifiedLog.h` 定义的 6 字段格式；各服务原有字段作为兼容项保留：

| 字段 | 含义 | 说明 |
|---|---|---|
| `timestamp` | 时间 | `YYYY-MM-DD HH:mm:ss.zzz` 本地时间 |
| `server` | 来源服务器中文名称 | 按第 1 节正式名称填写（如「守护进程」「接入服务器」「音视频管理服务器」） |
| `object` | 消息对象 | 目标进程名 / 分组 / 客户端 GUID / 文件等；当前服务器无此概念时**省略该字段** |
| `event` | 事件 | 如 `start`、`shutdown`、`client.online`、`group.command.ack`、`process.output`、`file.log`、`show.log` |
| `type` | 消息类型 | `INFO` / `WARN` / `ERROR` / `DEBUG` / `AUDIT` |
| `message` | 消息内容 | 具体日志文本 |

守护进程 Web `19620` 与任务托盘 UI 的日志区按 `[timestamp] [server] [object] [event] [type] message` 展示；守护进程 `/api/logs` 与接入服务器 `/api/logs` 另返回 `format="unified-log-v1"`。回归用例 `SW-03`、`CM-09` 强制校验统一字段。
