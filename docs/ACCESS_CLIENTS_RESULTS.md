# 接入服务器客户端连接监控页与超级管理员控制台入口 — 验证结果

日期：2026-12-24
环境：`192.168.1.13`（Ubuntu 22.04 / Qt 6.4.2），仅在该机编译；Windows 局域网客户端实测 IP/MAC。

## 改动范围

| 工程 | 文件 | 说明 |
|---|---|---|
| `SHarePanelServer` | `include/SharePanel/Net/TcpControlChannel.h`、`src/net/TcpControlChannel.cpp` | 新增 `peerAddress/peerPort`，获取 TCP 客户端真实 IP/端口（IPv4-mapped IPv6 归一化） |
| `SHarePanelServer` | `src/sdk/SharePanelServerTcpServer.cpp` | TCP 组服务端将客户端 IP/端口填入 `GroupRoute.host/port` |
| `SHarePanelServer` | `apps/sharepanel-admin-web/accessconsolemonitor.h/.cpp` | 从 `GroupSharedState` 提取 `account`、`connectedAtUs`、`route.host`；按 IP 查 ARP 缓存（`/proc/net/arp`、`ip neigh show`、Windows `arp -a`）得 MAC；`lastSeen` 统一使用epoch连接时间避免 steady_clock 偏差 |
| `SHarePanelServer` | `apps/sharepanel-admin-web/web/access_clients.html` | 新增主页面：仅聚焦在线客户端连接时间/IP/MAC/ID/账号等，标题栏右侧嵌入「SharePanel 超级管理员控制台」入口 |
| `SHarePanelServer` | `apps/sharepanel-admin-web/web/super_admin_console.html` | 原 `admin_console.html` 重命名为超级管理员控制台页，标题栏右侧提供返回入口 |
| `SHarePanelServer` | `apps/sharepanel-admin-web/adminwebserver.h`、`main.cpp`、`CMakeLists.txt`、`apps/sharepanel-node/main.cpp`、`CMakeLists.txt` | 新增 `/super/`、`/super-admin` 路由与 `--super-html` 参数；默认 `--html` 指向 `access_clients.html`；构建同时拷贝两个 HTML；调整鉴权次序：`/` 与 `/api/clients` 免登录，`/super/` 与管理 API 需超级管理员登录，登录后回 `/super/` |
| `SHarePanelServer` | `apps/sharepanel-admin-ui/AccessConsoleTab.h/.cpp` | 桌面 UI 在线客户端免登录显示，上下线事件与进程启停需登录；新增「打开超级管理员控制台 Web」按钮 |
| `SHarePanelSupervisor` | `examples/sharepanel-production.json`、`src/processsupervisor.h/.cpp`、`src/supervisormanager.cpp` | 生产配置 `--html` 指向 `access_clients.html`；修复 `reload` 不更新已托管进程启动参数的问题（比较 `command/arguments/workingDirectory/environment` 并在变化时重启进程） |

## 编译与部署

- `SHarePanelServer/build-linux`、`SHarePanelSupervisor/build-linux` 均 0 error / 0 warning。
- 生产守护进程配置更新并重启守护进程与接入服务器；`sharepanel-node` 命令行确认 `--html .../access_clients.html --super-html .../super_admin_console.html`。
- 页面视觉核对：`/` 标题栏右侧蓝色「SharePanel 超级管理员控制台」按钮与在线客户端表（连接时间/IP/MAC/ID/账号列）正常；`/super/` 标题栏右侧「接入服务器客户端监控」返回按钮与全部管理板块正常。

## E2E 结果（`tests/e2e/access_clients_e2e.py`）

| 用例 | 结果 | 关键证据 |
|---|---|---|
| AC-08 | PASS | 未登录 `GET /` 200，主页面「客户端连接监控」与 5 个核心列齐全；`/api/clients` 免登录 200；`/api/state` 未登录 401 |
| AC-09 | PASS | 标题栏右侧 `SharePanel 超级管理员控制台`，`href="/super/"` |
| AC-10 | PASS | 未登录 `/super/` 显示「超级管理员登录」页；`admin/admin` 登录后 `/super/` 200，管理板块完整且含返回 `/` 入口 |
| AC-11 | PASS | `/api/clients` 免登录返回 `account/ip/mac/connectedAt/connectedAtUs/onlineSeconds/lastSeen/guid` |
| AC-12 | PASS | Windows 局域网客户端实测 `ip=192.168.1.2`、`mac=44:38:e8:9a:f9:7a`、`connectedAt=2026-12-24 16:38:13`、`account=rk3576-client` |

合计 **7/7 PASS**（远程与 Windows 局域网双端均 PASS）。

## 全量回归

| 测试 | 结果 |
|---|---|
| `access_clients_e2e.py` | 7/7 PASS |
| `access_console_e2e.py` | 12/12 PASS |
| `group_client_management_e2e.py` | 11/11 PASS |
| `supervisor_web_ui_e2e.py` | 12/12 PASS |
| `software_watchdog_e2e.py` | 3/3 PASS |
| `server_full_regression.py` | 43 PASS / 0 FAIL / 3 N/A（46 项） |
