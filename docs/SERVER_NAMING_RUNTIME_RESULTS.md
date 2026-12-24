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
