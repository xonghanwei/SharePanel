# 统一命名、单机部署、守护进程托管与 Web 必备能力验证结果

- 目标主机：`192.168.1.13`（单机部署，不做跨机）
- 执行时间：`2026-12-24 11:21`
- 规范文档：`docs/SERVER_NAMING_AND_RUNTIME_SPEC.md`
- 全模块回归：**43 项，PASS 43，FAIL 0**（`docs/SERVER_REGRESSION_RESULTS_NAMING.md`、`docs/SERVER_REGRESSION_RESULTS_NAMING.json`）

## 1. 命名与归属落地

| 目录 | 正式名称 | 类型 | 业务监听 | Web |
|---|---|---|---|---|
| `SHarePanelServer` | 接入服务器 | 入口服务器 | `19600/tcp` | `18080` |
| `SHarePanelServer/apps/sharepanel-intermediate` | 网关管理服务器 | 功能服务器 | `19601/tcp` | `19622` |
| `SHarePanelPlayerGroupServer` | 音视频管理服务器 | 功能服务器 | `19602/tcp` 控制口、`19604/tcp` 成员口 | `19610`（WS `19611`）、`19710`（WS `19711`） |
| `SHarePanelLightShowServer` | 表演服务器 | 功能服务器 | `18081/tcp` | `18081` |
| `SHarePanelGroupServer` | 分组通讯转接服务器 | 功能服务器 | `19621/tcp` | `19612`（WS `19613`） |
| `SHarePanelFileServer` | 文件服务器 | 功能服务器 | `19605/tcp` | `19606` |

各 Web 页面标题与 `GroupServerIdentity::identityDisplayName()` 已同步为上述正式名称；网关域已从分组通讯转接服务器 Web 移除，1003 仅显示「其他客户端域」。

## 2. 守护进程统一托管

`sharepanel-supervisor.service` 为生产唯一 systemd 常驻服务，按 `/home/xong/SHarePanelSupervisor/config/sharepanel-supervisor.json` 拉起 10 个进程：

| 进程 | 状态 | 健康探针 | PID |
|---|---|---|---|
| `access-server` | running | healthy (tcp) | 213167 |
| `access-server-web` | running | healthy (tcp) | 217055 |
| `gateway-management-server` | running | healthy (tcp) | 213181 |
| `av-management-server` | running | healthy (http) | 213182 |
| `show-server` | running | healthy (http) | 213192 |
| `packet-relay-server` | running | healthy (http) | 213170 |
| `file-server` | running | healthy (http) | 213156 |
| `av-management-ui` | running | healthy (http) | 213139 |
| `player-primary` | running | unknown（无探针） | 217150 |
| `player-replica-1` | running | unknown（无探针） | 217156 |

房间内托管分播副本 `guid-replica-2` 由 `LocalReplicaSupervisor` 随 `av-management-server` 启动，日志位于 `/home/xong/spgs-data/replica/room-1-1002/replica.log`。

## 3. 六台服务器 Web 状态与日志契约

统一契约：每台服务器必须提供 `GET /`、`GET /api/state`、`GET /api/logs?limit=N`。
接入服务器 `/` 与 API 需要超级管理员登录（`admin/admin`，会话 Cookie）；其余功能服务器 Web 仅限制本机/私网访问。

本次为接入服务器 `sharepanel-admin-web` 补齐了 `/api/state`（含守护进程 10 进程状态明细、分组数、数据库信息）与 `/api/logs`（读取 `access-server*.out/err.log`），并在控制台新增「运行状态与日志」面板，5 秒自动刷新；新增 CLI `--supervisor-bin / --supervisor-config / --log-dir` 及对应环境变量。

| 服务器 | 页面 | `/api/state` | `/api/logs?limit=3` |
|---|---|---|---|
| 接入服务器 `18080` | 200 | 200 | 200 |
| 网关管理服务器 `19622` | 200 | 200 | 200 |
| 音视频管理服务器 `19610` | 200 | 200 | 200 |
| 表演服务器 `18081` | 200 | 200 | 200 |
| 分组通讯转接服务器 `19612` | 200 | 200 | 200 |
| 文件服务器 `19606` | 200 | 200 | 200 |

该契约已固化为回归用例 **CM-09**，后续修改公共代码或服务器 Web 时全量执行 `tests/e2e/server_full_regression.py` 即会校验。

## 4. 回归脚本适配守护进程模式

- `MANAGED_SERVERS` 收敛为 8 个服务器进程（主播/分播是客户端，不属于服务器）；`CM-02` 检查 `sharepanel-supervisor` active + 8 个进程 running/healthy。
- `start_players(force_restart=True)` 改为通过 `sharepanel-supervisor restart player-primary/player-replica-1`，不再 `pkill` 或重复拉起播放器，避免 GUID 冲突。
- `AV-16`、`TR-05` 改为按每个 GUID 从真实日志取最新一行（`grep -hF`），日志源为 `/home/xong/logs/supervisor/player-primary.out.log`、`player-replica-1.out.log` 与 `/home/xong/spgs-data/replica/room-1-1002/replica.log`。
- `AV-17` 日志源扩展到 `/home/xong/logs/supervisor/av-management-server.out.log`。

## 5. 鉴权边界

客户端账号密码、角色、分组归属与分配令牌由接入服务器统一鉴权下发；功能服务器不做客户端账号密码鉴权，仅校验接入服务器签发的 `dispatchToken`，防止绕过接入服务器直接加入分组。跨身份令牌（如向 1003 使用 `gateway-gs-token`）被拒绝（GS-09）。

## 6. 日志集中日期筛选、守护进程自身日志上报与 Web 日志面板移除（2026-12-24）

- **守护进程自身日志上报**：`SHarePanelSupervisor/src/main.cpp` 新增 `--daemon-log` 与 `SHAREPANEL_SUPERVISOR_DAEMON_LOG`，自动探测 systemd `StandardOutput=append:/home/xong/logs/supervisor-daemon.log`，每秒增量尾读并调用 `LogForwarder::enqueue(normalizeLogLine(..., "守护进程", "supervisor-daemon"))` 报送日志服务器，形成 `object=supervisor-daemon` / `event=process.output` 的统一格式日志。
- **日志服务器日期筛选**：`SHarePanelLogServer/src/main.cpp` 新增日期选择器（今天 / 全部日期 / 指定日期）、`/api/dates` 与 `/api/logs?date=YYYY-MM-DD&limit=0`；按日期直接从 `<storageDir>/<server>/YYYY-MM-DD.jsonl` 读取该日所有服务器日志，不受内存环形缓冲上限影响，并支持与服务器/类型/事件/关键字叠加筛选。修复 `stateJson()` 持锁调用 `availableDates()` 的潜在死锁。
- **所有服务器 Web 页面移除日志显示**：接入服务器 `admin_console.html`、守护进程 `webconsole_html.h`、网关管理服务器 `sharepanel-intermediate/main.cpp`、分组通讯转接服务器 `GroupManagementWeb.cpp`、音视频管理服务器 `MonitorWeb.cpp`、表演服务器 `web/www/index.html`+`app.js`、文件服务器 `fileserver/src/webui.h` 均删除日志面板与轮询；仅保留日志 API 兼容与「日志服务器 19630」入口。桌面 UI（托盘）与 Web 进程表仍展示中文名称、进程名、Web 地址、在线状态、启动时间等管理字段。
- **守护进程定位明确**：守护进程是守护服务器程序，仅管理服务器进程；客户端不进入守护进程，不向守护进程登录或连接业务流量（已写入 `SERVER_NAMING_AND_RUNTIME_SPEC.md` §2）。
- **仅 192.168.1.13 编译与验证**：7 个工程全部 0 error / 0 warning；守护进程 E2E **13/13 PASS**（`SW-13` 校验无日志面板与日志服务器入口）、接入控制台 E2E **12/12 PASS**、软件看门狗 E2E **3/3 PASS**、生产全模块回归 **46/46 PASS**（`CM-11` 校验日期筛选全量日志与 `object=supervisor-daemon` 上报，`CM-09`/`CM-10` 校验 Web 无日志面板）。

## 7. 守护进程收敛为仅托管 7 台服务器（2026-12-24）

- 按「守护进程是守护服务器程序，客户端不进入守护进程」口径，生产配置 `/home/xong/SHarePanelSupervisor/config/sharepanel-supervisor.json` 与示例 `examples/sharepanel-production.json` 删除 4 项非服务器进程：`player-primary`（主播播放器）、`player-replica-1`（分播播放器）、`av-management-ui`（音视频管理服务器桌面界面）、`access-server-ui`（接入服务器聚合监控界面）；`packet-relay-server` 去掉 `--ui`，不再自动拉起 `group-management-ui`。
- 房间服务器 `player-group-server.local.json` 将 `localReplica.enabled` 设为 `false`，服务器主机不再运行任何播放器客户端；电视墙改为只显示从外部客户端设备实际连入的主播/分播。
- 守护进程 Web `19620` 与托盘 UI 现在只显示 7 台服务器（均带 `webUrl`、健康探针与中文名称），`11/11` 收敛为 `7/7 running / 7/7 healthy`；`19710/19711` 不再监听。
- 生产回归脚本 `server_full_regression.py` 同步收敛：`MANAGED_SERVERS` 为 7 台服务器，`CM-02`/`CM-10`/`CM-12` 与 `WD-01` 强制校验「恰好 7 台服务器、无 `player-*` / `*-ui` 进程」；依赖服务器本机播放器进程的 `AV-16`、`AV-17`、`TR-05` 标记为 `N/A`，由 `av_management_e2e.py` 与 RK3576 / Android / Windows 跨平台客户端测试覆盖。
- 验证结果：生产全模块回归 **43 PASS / 0 FAIL / 3 N/A**，软件看门狗 E2E **3/3 PASS**，接入控制台 E2E **12/12 PASS**，守护进程 E2E **13/13 PASS**；守护进程 `/api/state` 显示 `processCount=7, runningCount=7`，全部 `healthy`。

## 8. 彻底移除各服务器日志查询入口（2026-12-24）

- 按「日志统一发给日志服务器后，服务器上的日志记录就不用显示出来」的要求，删除除日志服务器 `19630` 外所有 HTTP 日志查询接口：`/api/logs`（接入、网关管理、音视频管理、表演、分组通讯转接、文件、守护进程）及 `/api/logs/clear`，访问一律返回 404。
- 同步删除桌面端日志显示区：守护进程任务托盘 UI、音视频管理服务器桌面界面、分组通讯转接服务器桌面界面、文件服务器桌面 UI，统一改为「全部日志统一由日志服务器 19630 集中管理与按日期查询」提示。
- 本地 `*.out.log` / `*.err.log` / `*.jsonl` 仅作为上报缓冲与故障兜底，不再作为用户查询入口；所有日常查询与日期筛选只在日志服务器 Web `19630` 完成。
- 回归断言同步更新：`CM-09`/`CM-10`/`SW-03`/`SW-04`、`tst_web.cpp` 均校验 `/api/logs` 返回 404 且页面无日志面板；验证结果：全模块回归 **43 PASS / 0 FAIL / 3 N/A**，守护进程 E2E **13/13 PASS**，接入控制台 E2E **12/12 PASS**，软件看门狗 E2E **3/3 PASS**。
