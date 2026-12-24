# 服务器全模块回归测试表（网关 / 音频播放 / 终端分配 / 公共基础）

> 适用范围：`192.168.1.13` Linux 部署（Ubuntu 24.04 + Qt6 + PostgreSQL 16 + Mosquitto）。
> 目标：把网关服务器、音频播放服务器、终端（网关/播放器）连接分配与公共依赖的验收项固化成表；
> **凡修改公共代码（SDK、协议编解码、数据库结构、服务框架、systemd/配置），必须按本表全量回归**。
> 自动化脚本：`tests/e2e/server_full_regression.py`；每次执行结果写入 `docs/SERVER_REGRESSION_RESULTS.md`（含实际结果/证据）。

## 0. 部署拓扑与前置条件

| 角色 | 进程 / 服务 | 端口 | 分组 / 绑定 |
|---|---|---|---|
| 上层服务器 | `sharepanel-node` | `19600` | PostgreSQL `sharepanel`，8 张表 |
| 超级管理 Web | `sharepanel-admin-web` | `18080` | 管理端登录与配置 |
| 网关分组服务器 | `sharepanel-group-server` | `19601`（成员口）、`19607`（旧 intermediate） | `1001 / web-gateway / smoke-web-proxy`，`--uplink true --management-promotion`，`client-host=192.168.1.13`，`dispatch-token=gateway-gs-token` |
| 音频播放分组服务器 | `sharepanel-player-group-server` | `19604`（成员口）、`19602`（控制口） | `1002 / player-gs-mgmt / guid-player-gs-mgmt`，`centerHost=127.0.0.1:19600`，`dbDriver=postgres`，`dispatchToken=player-gs-token` |
| 控制中心 | `lightshow-server` | `18081` | 16 张 AV 卡片编码侧 |
| 文件服务 | `fileserver` | `19605`（TCP）、`19606`（HTTP） | SDK 文件传输数据面 |

**账号与密钥**（测试库与生产库一致；密码见 `/home/xong/密码.txt` 与本表）：

| 分组 | 账号 | GUID | 密码 | 角色 | 主键 |
|---|---|---|---|---|---|
| 1001 | `web-gateway` | `smoke-web-proxy` | `secret` | 管理端(2) | 否 |
| 1001 | `smoke-client` | `guid-smoke` | `smoke-secret` | 终端(3) | 否 |
| 1002 | `player-gs-mgmt` | `guid-player-gs-mgmt` | `player-gs-secret` | 管理端(2) | 否 |
| 1002 | `player-gs-term` | `guid-player-gs-term` | `player-gs-term-secret` | 终端(3) | 否 |
| 1002 | `player-primary` | `guid-primary-player` | `player-primary-secret` | 终端(3) | **是** |
| 1002 | `player-replica-1` | `guid-replica-1` | `player-replica-1-secret` | 终端(3) | 否 |
| 1002 | `player-replica-2` | `guid-replica-2` | `player-replica-2-secret` | 终端(3) | 否 |

**协议基线**：`SPGROUP1\n` + 4 字节大端长度 + JSON；播放控制口为行分隔 JSON（`player.command` / `group.command.ack`）。

**执行方式**：

```bash
# Windows 侧（需 paramiko）
python tests/e2e/server_full_regression.py --host 192.168.1.13 \
    --ssh-user xong --ssh-password 123 \
    --report docs/SERVER_REGRESSION_RESULTS.md

# Linux 服务器侧
python3 tests/e2e/server_full_regression.py --host 127.0.0.1 --local-shell \
    --report docs/SERVER_REGRESSION_RESULTS.md
```

---

## 1. 网关服务器测试表（GW）

| 用例 | 测试项 | 前置条件 | 操作步骤 | 预期结果 | 自动化 |
|---|---|---|---|---|---|
| GW-01 | 网关管理平台内嵌分组服务器与端口就绪 | 7 个 systemd 服务已启动 | 探测 `19601`（网关管理平台内嵌分组服务器，`--gateway-port`/`--intermediate-port` 均为 19601）与 `18080` TCP 监听 | 全部可连接；`sharepanel-intermediate.service` active | ✅ |
| GW-02 | 管理端提升注册与分发表 | `group_servers(1001, web-gateway, smoke-web-proxy)` 存在；上联开启 | 以 `smoke-client` 向上层 `19600` 发 `group.auth.req` | `ok=true`，`groupId=1001`，`groupServerHost=192.168.1.13`，`groupServerPort=19601`，`dispatchToken=gateway-gs-token` | ✅ |
| GW-03 | 网关管理端鉴权 | 账号 `web-gateway` | 发 `group.auth.req` | `ok=true`，`clientRoleId=2`，角色「管理端」，`guid=smoke-web-proxy` | ✅ |
| GW-04 | 网关终端鉴权 | 账号 `smoke-client` | 发 `group.auth.req` | `ok=true`，`clientRoleId=3`，角色「终端」，`groupId=1001` | ✅ |
| GW-05 | 网关终端加入分组 | 持有 `gateway-gs-token`；上层已建会话 | 向 `19601` 发 `group.join.req` | `ok=true`，`groupId=1001`，`primary=false`，`roleId=3` | ✅ |
| GW-06 | 错误 dispatchToken | 同上 | 用 `bad-token` 发 `group.join.req` | `ok=false`，含 `invalid dispatch token` | ✅ |
| GW-07 | 错误密码 | 账号 `smoke-client` | 用错误密码发 `group.auth.req` | `ok=false`，`invalid client account password` | ✅ |
| GW-08 | 未知账号 | — | 用不存在的账号/GUID 发 `group.auth.req` | `ok=false` | ✅ |
| GW-09 | Web 管理端登录页 | `sharepanel-admin-web` 运行 | `GET http://192.168.1.13:18080/login` | HTTP 200，页面非空 | ✅ |
| GW-10 | 同 GUID 重鉴权会话替换 | 已建立 `guid-smoke` 会话 | 保持旧连接，以同一 GUID 再鉴权一次 | 新连接 `ok=true`；旧连接收到 `group.session.replaced` | ✅ |

---

## 2. 音频播放服务器测试表（AV）

| 用例 | 测试项 | 前置条件 | 操作步骤 | 预期结果 | 自动化 |
|---|---|---|---|---|---|
| AV-01 | 服务进程与端口就绪 | `sharepanel-player-group-server` 运行 | 探测 `19604`、`19602` | 两个端口均可连接 | ✅ |
| AV-02 | 管理端提升注册与分发表 | `group_servers(1002, player-gs-mgmt, guid-player-gs-mgmt)`；`dbDriver=postgres` | 以 `player-primary` 发 `group.auth.req` | `ok=true`，`groupId=1002`，`groupServerPort=19604`，`dispatchToken=player-gs-token` | ✅ |
| AV-03 | 播放管理端鉴权 | `player-gs-mgmt` | 发 `group.auth.req` | `ok=true`，`clientRoleId=2`，`primary=false` | ✅ |
| AV-04 | 主播/分播角色鉴权 | `player-primary` / `player-replica-1` / `player-replica-2` | 分别发 `group.auth.req` | 主播 `primary=true`，分播 `primary=false`，均 `clientRoleId=3` | ✅ |
| AV-05 | 主播放器加入分组 | 保持上联鉴权连接 | 向 `19604` 发 `group.join.req`（`guid-primary-player`） | `ok=true`，`groupId=1002`，`primary=true` | ✅ |
| AV-06 | 分播放器加入分组 | 保持上联鉴权连接 | 向 `19604` 发 `group.join.req`（`guid-replica-1`） | `ok=true`，`groupId=1002`，`primary=false` | ✅ |
| AV-07 | 错误 dispatchToken | — | 向 `19604` 发 `group.join.req` 用错误 token | `ok=false` | ✅ |
| AV-08 | 未鉴权成员拒绝加入 | — | 用未在上层鉴权的 `ghost-player` 发 `group.join.req` | `ok=false`，含 `not dispatched` | ✅ |
| AV-09 | 控制口合法命令仲裁 | 组服控制口 `19602` | 发 `player.command`（`av.cmd.play` / `play`） | `kind=group.command.ack`，`ok=true`，`seq` 回显，`cardId=av.cmd.play` | ✅ |
| AV-10 | 非法参数拒绝 | 同上 | `av.cmd.speed` / `rate` 且 `value=99` | `ok=false`，`speed value must be within 0.5..3.0` | ✅ |
| AV-11 | 跨组设备地址拒绝 | 同上 | `deviceAddress=1003/guid-primary-player` | `ok=false`，`device address does not resolve...` | ✅ |
| AV-12 | 16 张 AV 卡片全量映射 | `cardId` 为 `av.cmd.*` | 逐卡发送 16 个 action（含 `materialId`/`positionUs`/`rate` 语义参数） | 16/16 `ok=true`，`cardId` 与 `seq` 一致 | ✅ |
| AV-13（脚本 AV-16） | 1 主 + 2 分播同步执行与回执 | 3 个外部客户端播放器上联并加入 | 持久控制口发 `av.cmd.play`，读取即时 ack 与 `group-ack` | `group-ack` 含 3 份 `ok=true` 回执；3 个播放器日志 `epoch/playback/rev/startAt` 完全一致 | N/A（生产主机无客户端；由 `av_management_e2e.py` 与跨平台客户端测试覆盖） |
| AV-14（脚本 AV-17） | unitId 与分组绑定校验 | 同上 | 发送 `unitId=3`（1002 应为 2） | 3 个播放器 `player.command.ack` 均 `ok=false` | N/A（同上） |
| AV-15 | LightShowServer 事件链路 | `lightshow-server` 运行，`18081` 可访问 | 通过控制中心下发 16 张 AV 卡片 | 16 张卡片编码 → 路由 → 仲裁 → 3 播放器解码执行 | 手工/专项脚本 `av_all_cards_live_e2e.py` |
| AV-16 | Linux 核心 CTest | 远程已编译 | 运行 `ctest --output-on-failure` | 全部通过 | 见 CM-08 |

---

## 3. 终端（网关 / 播放器）连接分配测试表（TR）

| 用例 | 测试项 | 前置条件 | 操作步骤 | 预期结果 | 自动化 |
|---|---|---|---|---|---|
| TR-01 | 网关终端分配地址/令牌 | 1001 上联正常 | `smoke-client` 鉴权 | `192.168.1.13:19601` + `gateway-gs-token` | ✅ |
| TR-02 | 播放器终端分配地址/令牌 | 1002 上联正常 | `player-primary` 鉴权 | `192.168.1.13:19604` + `player-gs-token` | ✅ |
| TR-03 | 网关域与播放域分配隔离 | 两台上联正常 | 分别鉴权 1001 与 1002 终端 | `groupId` 与 `groupServerPort` 严格分离，互不串组 | ✅ |
| TR-04 | 管理端/主播/分播角色 | 账号齐备 | 鉴权 `player-gs-mgmt`、`player-primary`、`player-replica-1` | `clientRoleId=2/3/3`；`primary=false/true/false` | ✅ |
| TR-05 | 真实播放器客户端上联就绪 | 客户端设备（RK3576 / Android / Windows） | 从客户端设备连接接入服务器鉴权并加入房间 | 客户端 `STATE ready=1 failure=None`，主播 `primary=1` | N/A（生产主机不运行播放器；由跨平台客户端测试覆盖） |
| TR-06 | 播放终端错误密码拒绝 | `player-primary` | 用错误密码鉴权 | `ok=false` | ✅ |
| TR-07 | 账号与 GUID 不匹配拒绝 | `player-primary` | 用正确密码 + 错误 GUID 鉴权 | `ok=false` | ✅ |
| TR-08 | 跨组加入拒绝 | `guid-smoke` 已分配 1001 | 用 `player-gs-token` 向 `19604` 发 `group.join.req` | `ok=false` | 手工补充 |

---

## 4. 公共基础与关联服务测试表（CM）

| 用例 | 测试项 | 前置条件 | 操作步骤 | 预期结果 | 自动化 |
|---|---|---|---|---|---|
| CM-01 | 接入服务器监听 | `sharepanel-node` 运行 | 探测 `19600` | 可连接 | ✅ |
| CM-02 | 守护进程仅托管 7 台服务器 | `sharepanel-supervisor.service` active | `systemctl is-active sharepanel-supervisor` + `sharepanel-supervisor status` | 恰好 7 个服务器进程（含日志服务器）均 `running` 且健康；无播放器/桌面 UI 进程、无独立 Web 进程 | ✅ |
| CM-03 | PostgreSQL 8 表在线 | `postgres/123` | 查询 `information_schema.tables` | 8 张表 | ✅ |
| CM-04 | `group_servers` 绑定 | 数据库已迁移 | 查询 `group_servers` | 包含 `1001`、`1002`、`1003` 三组绑定 | ✅ |
| CM-05 | MQTT 账号认证 | Mosquitto `/etc/mosquitto/passwd` | `mqtttst/123` CONNECT；再用错密 CONNECT | CONNACK `0`；错密 `5` | ✅ |
| CM-06 | 表演服务器 Web | `18081` | `GET /` | HTTP 200 | ✅ |
| CM-07 | 文件服务器 HTTP/TCP | `19605`/`19606` | `GET /` + TCP 连接 | HTTP 200 + TCP 可连接 | ✅ |
| CM-08 | Linux 核心 CTest | 远程已编译 | `ctest --output-on-failure -E tst_ui`（PlayerGroupServer + LightShowServer；无桌面环境排除 GUI `tst_ui`） | 全部通过 | ✅ |
| CM-09 | 六台服务器 Web 状态、中文名称且无日志查询/面板 | 守护进程托管全部服务器 | 逐台 `GET /`、`GET /api/state`、`GET /api/logs?limit=3`（接入服务器先用 `admin/admin` 登录） | 6/6 页面与 `/api/state` HTTP 200 且 `displayName` 与正式中文名称一致；`/api/logs` 返回 404；Web 页面不含「运行日志」面板 | ✅ |
| CM-10 | 守护进程 Web 仅显示 7 台服务器状态与 Web 地址 | 守护进程 Web `19620` 已启用 | `GET /api/state`、`GET /api/logs?name=access-server&limit=3`、`GET /` | `displayName="守护进程"`、`processCount=7` 且全为服务器进程、每进程有 `displayName` 与 `webUrl`、`/api/logs` 返回 404、页面含「中文名称」「Web 地址」列、不含「运行日志」面板 | ✅ |
| CM-11 | 日志服务器集中管理、日期筛选与守护进程日志上报 | `log-server` 运行 `19630` | `GET /api/state`、`GET /api/logs?limit=500`、`GET /api/dates`、`GET /api/logs?date=今天&limit=0`、`GET /api/logs?server=守护进程&limit=500`、`GET /` | `displayName="日志服务器"`、`serverCount>=5`、最近 500 条全部满足 `unified-log-v1`、当天全量日志覆盖 ≥5 类服务器来源、页面含 `dateFilter/todayBtn/allDatesBtn`、指定日期返回当天全量日志、含 `object=supervisor-daemon` 的守护进程自身日志 | ✅ |
| CM-12 | 全部托管服务器进程内嵌软件看门狗 | 守护进程托管 7 台服务器 | 扫描 `/home/xong/logs/supervisor/*.out.log` / `*.err.log` | 7 台服务器日志均含 `[watchdog] enabled` 或 `watchdog enabled timeoutMs=` | ✅ |

---

## 4.1 Drogon Web 升级版双栈测试表（DP）

> 升级版保留原方法旧接口；`SP_ENABLE_DROGON_WEB=ON` 时新旧 Web 共用 dispatcher 并行运行，`--drogon-web-port 0` 即降级回退。详见 `docs/DROGON_P0_P1_RESULTS.md`、`docs/DROGON_P2_RESULTS.md`、`docs/DROGON_P3_RESULTS.md`、`docs/DROGON_P4_RESULTS.md`。

| 用例 | 测试项 | 前置条件 | 操作步骤 | 预期结果 | 自动化 |
|---|---|---|---|---|---|
| DP-01 | 新旧 Web 并行与页面一致 | 日志服务器与守护进程以 `--drogon-web-port` 启动 | 分别请求旧端口与 Drogon 端口 `/`、`/api/state`；同时启动两个 Drogon 实例 | 4 个端口均就绪；HTML 与 `displayName` 逐一致；无 `/tmp/drogon.lock` 阻塞 | ✅ |
| DP-02 | 只读 API 契约逐路径一致 | 同上 | 对比 `/api/state`、`/api/status`、`/api/servers`、`/api/dates`、`/api/health`、`/api/logs?limit=20` 等 | 状态码与响应体一致（仅忽略端口差异） | ✅ |
| DP-03 | Drogon 写入统一日志三端一致 | 同上 | 经 Drogon `POST /api/ingest` 写入标记，查询旧 Web、新 Web 与磁盘 | `accepted=1`，旧 Web/新 Web 各查到 1 条且落盘 jsonl | ✅ |
| DP-04 | Drogon 控制与日志边界 | 同上 | 经 Drogon `POST /api/ui/visibility`、`/api/process/start`；访问 `/api/logs`；未知进程启动 | 状态在旧 Web 可见；守护进程 `/api/logs` 404；未知进程 400 | ✅ |
| DP-05 | 降级回退 | 关闭 `--drogon-web-port` 重启 | 请求旧 Web `/api/state` 与日志查询 | 旧接口与业务数据完整可用，Drogon 端口不监听 | ✅ |
| DP-06 | 并发稳定性 | 同上 | 100 并发请求 Drogon `/api/state` | 100/100 HTTP 200，无超时 | ✅ |
| DP-07 | SIGTERM 优雅退出 | 同上 | 对两个进程发送 SIGTERM | 均在超时内正常退出，Drogon IO 线程 join 无卡死 | ✅ |
| DP-08 | 三类分组服务器 HTTP 契约一致 | 分组通讯转接 `19612`/`19633`、网关管理 `19622`/`19634`、音视频管理 `19610`/`19635` 双栈运行 | 逐路径对比 `/`、`/api/state`、`/api/health`、`/api/servers`、`/api/logs`、`/api/rooms`、`/api/players`、`/api/clients?groupId=1003` | 3 组 × 8 路径状态码与响应体逐字节一致 | ✅ |
| DP-09 | 三类分组服务器 WS tick 与 ping/pong | 同上，旧 WS `19613`/`19623`/`19611` 与 Drogon `/ws/monitor` | 建立旧 WS 与 Drogon WS，接收首帧 tick，发送 `ping` 并计时 | tick `kind/identity` 与字段集合一致；两侧均返回 `pong`，延迟 < 500ms（实测 0～1ms） | ✅ |
| DP-10 | 跨栈 WS 广播 | 同上 | 同时连接旧 WS 与 Drogon WS，经 Drogon WS 发送 `ping` | 旧 WS 与 Drogon WS 均收到 `pong`，验证 `broadcastTick()` 双栈同步 | ✅ |
| DP-11 | 独立实例降级回退与双栈切换 | 临时 `sharepanel-group-server` 配置 | 先以 `--drogon-web-port 0` 启动，再以并行端口重启 | 回退阶段仅旧 Web 可用且 Drogon 端口关闭；启用后 HTML/`state` 一致且跨栈 WS 广播正常；SIGTERM 正常退出 | ✅ |
| DP-12 | 三组 Drogon 并发稳定性 | 同上 | 100 并发请求三个 Drogon `/api/state` | 100/100 HTTP 200，无超时 | ✅ |
| DP-13 | 接入服务器免登录/受保护路径双栈一致 | 接入服务器 `18080` + Drogon `19636` 并行 | 不登录请求 `/`、`/api/clients`、`/api/state`、`/super/`、`/api/events`、`/api/links`、`/api/login`、`/api/logout` | 8 条路径状态码与响应逐字节一致；首页免登录、`/super/` 与受保护 API 401 次序不变 | ✅ |
| DP-14 | 接入服务器登录会话生命周期双栈一致 | 同上 | 错误密码登录、正确 `admin/admin` 登录、携带 `Set-Cookie` 访问 `/api/state` 与 `/super/`、`/api/process/action` 安全校验、登出 | 双栈错误密码 401、登录 200 且下发 `Set-Cookie`、会话内 `/api/state` 与 `/super/` 200、非法进程/动作 400、登出后 401 | ✅ |
| DP-15 | 进程控制接口双栈行为一致 | 同上，已登录 | `POST /api/process/action` 传合法/非法进程名与动作；对比旧栈与 Drogon 栈 | 双栈状态码与响应体一致，非法输入 400 且不执行任意命令 | ✅ |
| DP-16 | 电视墙与 JPEG 帧流双栈一致及并发 | 音视频管理 `19610`/`19635` 并行，主播上报帧 | 对比 `/`、`/api/state`、`/api/rooms`、`/api/players`、`/api/frames`、`/api/frame`、`/api/file-command`、`/api/logs` 共 8 路径；100 并发请求 `/api/frame` | 8 路径状态码与响应体（含 `image/jpeg` 二进制 `FF D8 FF`）一致；`/api/logs` 404；100/100 HTTP 200 | ✅ |
| DP-17 | 六实例并行、无锁与降级回退 | 守护进程 `19631` + 日志 `19632` + 三类分组 `19633`～`19635` + 接入 `19636` | 检查 6 个 Drogon 端口、`/proc/locks`；关闭任一 `--drogon-web-port` 后请求旧 Web；`SP_ENABLE_DROGON_WEB=OFF` 构建 | 6/6 Drogon 实例在线且 `/tmp/drogon.lock` 无锁占用；回退后旧 Web/WS 完整可用，Drogon 端口不监听；OFF 构建 0 error | ✅ |
| DP-18 | 表演服务器 HTTP 双栈契约一致 | 表演服务器 `18081` + Drogon `19637` 并行 | 对比 `/`、`/api/status`、`/api/state`、`/api/queues`、`/api/describe`、`/api/ping`、`/api/nope` 与 POST `/api/control`、`/api/command` | 9 条路径状态码、响应体（屏蔽 `wallClock`）与 `Content-Type` 逐字节一致 | ✅ |
| DP-19 | 表演服务器 WS 双栈握手与实时帧 | 旧 WS `18081/ws` 与 Drogon `19637/ws` | 建立双栈 WS，读首帧；向 Drogon WS 发送 `ping` | 两侧均 101 握手、首帧 `type=status` 且含 `data/state`；`ping` 返回 `pong` | ✅ |
| DP-20 | 文件服务器 HTTP/API 双栈契约一致 | 文件服务器 `19606` + Drogon `19638` 并行 | 对比 `/`、`/api/state`、`/api/nodes`、`/api/tree`、`/api/autostart`、`/api/transfers`、`/api/cloud`、`/api/dist`、`/api/list?path=`、`/api/nope` 与 POST `/api/fs/mkdir` | 11 条路径状态码、响应体与 `Content-Type` 逐字节一致 | ✅ |
| DP-21 | 文件服务器上传下载双栈二进制一致 | 同上 | 分别经旧栈与 Drogon `POST /upload?dir=&name=` 上传，再经双栈 `GET /download?path=` 交叉下载 4 组 | HTTP 200、二进制内容逐字节一致，含 `Content-Disposition` 头；测试文件清理 | ✅ |
| DP-22 | 八实例并行、无锁、并发与降级回退 | `19631`～`19638` 全部启用 | 检查 8 个端口与 `/proc/locks`；50+50 并发 `/api/state`；以 `--drogon-web-port 0` 启动隔离的表演/文件服务器实例 | 8/8 实例在线且 `/tmp/drogon.lock` 无锁占用；100/100 HTTP 200；回退实例旧 Web 200 且 Drogon 端口不监听；ON/OFF 构建 0 error | ✅ |

---

## 5. 主播下线策略测试表（PO）

> 用户决策：主播放器掉线后**通知房间内其他分播「主播下线」，等待新主播上线**；分播不自动提升为主播。

| 用例 | 测试项 | 前置条件 | 操作步骤 | 预期结果 | 自动化 |
|---|---|---|---|---|---|
| PO-01 | 周期状态上报与视图 | 1 主 + 2 分播运行新二进制 | 控制口发 `player.status.query` | `primaryOnline=true`、`waitingNewPrimary=false`、`members` 含 3 个播放器且 `primary` 标记正确 | ✅ 单元测试 + 实启 |
| PO-02 | 主播下线通知分播 | 同上 | 终止主播进程，等待 > `statusTimeoutMs`(6s) | 组服日志 `PRIMARY_OFFLINE ... policy=wait-for-new-primary`；2 个分播日志 `PRIMARY_WAIT ... waiting=1`；控制口收到 `player.alarm(PRIMARY_OFFLINE)` | ✅ 实启 |
| PO-03 | 等待期间拒绝控制命令 | 主播下线后 | 控制口发 `av.cmd.play` | `group.command.ack ok=false`，`error=primary offline, waiting for new primary`；分播不执行旧事件、不自动提升 | ✅ 实启 |
| PO-04 | 新主播上线恢复 | 等待期间 | 重新启动主播（或新主播账号鉴权上联 `primary=true`） | 组服日志 `PRIMARY_ONLINE ...`，`deviceAddress` 更新为 `groupId/新主播guid`；分播 `PRIMARY_WAIT ... waiting=0`；状态视图 `waitingNewPrimary=false`；控制口命令 `ok=true` | ✅ 实启 |
| PO-05 | 分播掉线不影响主播 | 1 主 + 2 分播 | 终止 1 个分播，等待 > 6s | 仅发出 `REPLICA_OFFLINE` 告警；`primaryOnline=true`、`waitingNewPrimary=false`，控制命令仍正常 | ✅ 单元测试 |

---

## 6. 多房间管理器实启测试表（RM / PS / RG）

> 用例脚本：`tests/e2e/multiroom_e2e.py`（独立 SQLite 目录库与 29600/29602/29604/29612/29614 端口，不触碰生产 PostgreSQL 与 systemd 服务）。
> 结果记录：`docs/MULTIROOM_E2E_RESULTS.md`。

| 用例 | 测试项 | 前置条件 | 操作步骤 | 预期结果 | 自动化 |
|---|---|---|---|---|---|
| RM-03 | 房间端口与跨组控制隔离 | 1002/1003 双房间运行 | 在两房间控制口分别发本组命令与跨组 `deviceAddress` | 本组 `ok=true`；跨组 `ok=false`（`device address does not resolve to a primary player in this group`） | ✅ |
| RM-04 / 04a / 04b | 双房间单进程启动与双上联 | 独立上层 SQLite 库含 1003 分组 | 启动 `rooms[1002,1003]` 并向 29600 鉴权 | `READY ... rooms=2` 且两房间 `uplink=1`；上层分别返回 `groupServerPort=29604/29614` + `dispatchToken` | ✅ |
| RM-05 | 逆序优雅退出与上层摘除 | 双房间在线 | `SIGTERM` 进程 | 退出码 `75`；两条 `offline notice answered ok=1`；上层日志 `group server of group ... goes offline on purpose` | ✅ |
| PS-08 | 跨房间状态查询隔离 | 同上 | 控制口发 `player.status.query` | 1002 返回 `groupId=1002,roomId=1,primaryGuid=guid-primary-player`；1003 返回 `groupId=1003,roomId=2,primaryGuid=guid-primary-player-1003` | ✅ |
| RG-01 | 双房间 16 张 AV 卡片全量仲裁 | 同上 | 两房间各发 16 张卡片 | 32/32 `ok=true` 且 `cardId` 一致 | ✅ |

---

## 7. 回归执行规则

1. **公共代码变更**（`SharePanelClient` SDK、`SharePanelServer` 上层/分组协议、`AvEventCodec`、`GroupProtocol`、`GroupDirectory`、数据库脚本）：执行全部 GW + AV + TR + CM 用例。
2. **播放器/Control 侧变更**：至少执行 AV + TR + CM；涉及协议或目录时升级为全量。
3. **网关/Web 管理端变更**：至少执行 GW + TR + CM。
4. **部署/配置文件变更**：执行全部用例并核对 `group_servers` 与 `dispatchToken`。
5. 任何用例失败不得合并或上线；需将失败原因、修复提交与复测结果追加到 `docs/SERVER_REGRESSION_RESULTS.md`。

---

## 8. 音视频管理文件面、电视墙与本地副本测试表（FM / FV / LR）

> 用例脚本：`tests/e2e/av_management_e2e.py`（独立 SQLite 库与 29700–29714 端口，不触碰生产 PostgreSQL 与 systemd 服务）。
> 结果记录：`docs/AV_MANAGEMENT_E2E_RESULTS.md`。
> 单元测试：`spgs_av_management_tests`（目录隔离、路径穿越拒绝、帧编解码与重组）。

| 用例 | 测试项 | 前置条件 | 操作步骤 | 预期结果 | 自动化 |
|---|---|---|---|---|---|
| FM-01 | 房间媒体目录与三类子文件夹 | 1002/1003 双房间启动 | 检查 `<dataRoot>/media/room-<roomId>-<groupId>/` | 每房间各自存在 `音频/视频/灯光/incoming` 四个子目录 | ✅ |
| FM-02 | 房间视频文件推送至主播 | 主播在线、房间 `视频/demo.bin` 存在 | 控制口 `file.command op=push,category=视频,path=demo.bin,targetGuid=guid-primary-player` | `ok=true`；主播本地 `<mediaRoot>/视频/demo.bin` 落盘，SHA256 与源文件一致 | ✅ |
| FM-03 | 从主播拉取音频至房间 incoming | 主播 `<mediaRoot>/音频/audio.bin` 存在 | `file.command op=pull,category=音频,path=audio.bin` | `ok=true`；文件落盘 `<room>/incoming/音频/audio.bin`，SHA256 一致 | ✅ |
| FM-04 | 房间本地媒体列表 | 同上 | `file.command op=list-local,category=视频` | 返回 `demo.bin` 及大小 | ✅ |
| FM-05 | 路径穿越/非法类别/跨房间隔离 | 双房间在线 | 分别发 `../../etc/passwd`、非法类别、1003 控制口指定 1002 主播 | 全部 `ok=false`（`invalid relative path` / `category must be one of 音频/视频/灯光` / `target player is not online in this room`） | ✅ |
| FM-06 | 远端播放器目录列举 | 主播在线 | `file.command op=list,category=音频,targetGuid=guid-primary-player` | 返回 `audio.bin` 及大小 | ✅ |
| FM-07 | 电视墙 Web 文件命令 | MonitorWeb 运行 | `POST /api/file-command` with `op=list-local` | HTTP 200、`ok=true`、返回房间媒体列表 | ✅ |
| FV-01 | 监控电视墙 HTML 网格 | MonitorWeb 运行 | `GET /` | HTTP 200 HTML，含 `/api/frame` 网格与状态面板 | ✅ |
| FV-02 | 电视墙房间清单 | 同上 | `GET /api/rooms` | HTTP 200，含 1002/1003、`mediaRoot`、`deviceAddress` | ✅ |
| FV-03 | 主播真实帧上报与 JPEG | 主播 `--preview status-card|screen` | `GET /api/frames` 与 `/api/frame?groupId=1002&guid=guid-primary-player` | 帧元数据含 sha256；`/api/frame` 返回 `image/jpeg` 且以 `FF D8 FF` 开头 | ✅ |
| FV-04 | WebSocket 电视墙实时推送 | MonitorWeb WS 端口 | `GET /ws/monitor` 发送 `ping` | 101 握手并返回 `pong`；每秒广播 `monitor.tick` | ✅ |
| LR-01 | 服务本地自动启动分播副本 | `localReplica.enabled=true` 且配置副本账号 | 启动房间服务器 | 生成 `<dataRoot>/replica/room-1-1002/player.json`；副本以 `ready=1` 上线 | ✅ |
| LR-02 | 本地副本进入房间状态视图 | 同上 | 控制口 `player.status.query` | `members` 含 `guid-local-replica-1002` 与 `guid-primary-player` | ✅ |
| LR-03 | 本地副本独立日志与自动拉起 | 同上 | 检查 `<dataRoot>/replica/room-1-1002/replica.log`；终止副本进程 | 日志含 `STATE ... ready=1`；副本退出后按 `restartDelayMs` 自动重启 | ✅ |

---

## 9. 房间总数与每房间分播上限测试表（RL / RC）

> 由配置文件约定：`maxRooms: 8`（总房间数上限，默认 8）、`maxReplicasPerRoom: 2`（每房间独立分播端上限，默认 2）。
> 房间数在 `expandRooms()` 与 `RoomManagerRegistry::startAll()` 双重校验；分播上限在 `PlayerStatusMonitor::onReport()` 按独立 GUID 计数强制校验。
> 实启用例：`tests/e2e/av_management_e2e.py` 的 RL-01/RL-02；单元测试：`spgs_room_manager_config_tests`、`spgs_player_status_tests`。

| 用例 | 测试项 | 前置条件 | 操作步骤 | 预期结果 | 自动化 |
|---|---|---|---|---|---|
| RC-01 | 8 房间配置合法 | 配置 `maxRooms=8,maxReplicasPerRoom=2` 与 8 个 `rooms[]` | 调用 `expandRooms()` 并检查派生值 | `ok()`，8 个房间均继承限额，`READY max-rooms=8` | ✅（单测） |
| RC-02 | 超过 8 房间被拒绝 | 配置 9 个房间且 `maxRooms=8` | 调用 `expandRooms()` / 启动服务 | 返回 `exceeding maxRooms=8`，服务退出码 2 | ✅（单测） |
| RC-03 | 分播上限可配置 | `maxReplicas=1` 或 `2` | 连续上报不同分播 GUID | 第 N+1 个分播收到 `ok=false` 与 `replica limit reached (max=N)`；已准入 GUID 重报不占新额度 | ✅（单测） |
| RL-01 | 配置限额与电视墙一致 | `maxRooms=8,maxReplicasPerRoom=2`，1 主 + 2 分播在线 | `GET /api/rooms` 与 `/api/players` | `maxRooms=8`、`maxReplicasPerRoom=2`、`replicaCount=2`、`maxReplicas=2` | ✅（E2E） |
| RL-02 | 第 3 个独立分播端被拒绝 | 房间已有 2 个独立分播 | 启动第 3 个分播进程并上报状态 | 房间日志 `STATUS_REJECTED ... replica limit reached (max=2)`；`player.status.query` 的 `members` 与 `replicaCount` 不变，发出 `REPLICA_LIMIT_REACHED` 告警 | ✅（E2E） |

---

## 10. 播放器管理平台 Web / 桌面 UI 与状态卡测试表（UI / FV-05）

> 用例脚本：`tests/e2e/av_management_e2e.py`（独立 SQLite 库与 29700-29714 端口）。
> 结果记录：`docs/AV_MANAGEMENT_E2E_RESULTS.md`（Windows）、`docs/AV_MANAGEMENT_E2E_RESULTS_LINUX.md`（Linux）。

| 用例 | 测试项 | 前置条件 | 操作步骤 | 预期结果 | 自动化 |
|---|---|---|---|---|---|
| UI-01 | Web 管理平台页面布局与接口 | MonitorWeb 运行 | `GET /` 检查页面标记 | HTTP 200 HTML，含 `素材库 / 监控电视墙 / 播放器连接`、`/api/command`、`/api/upload` 与播放控制按钮；不含「全部运行日志」面板与 `/api/logs` | ✅ |
| UI-02 | Web 页面控制命令下发到全房间播放器 | 1 主 + 2 分播在线 | `POST /api/command`（`av.cmd.volume`, `value=66`）并轮询 `/api/players` | `ok=true`，3 个在线成员 `avValue=66` | ✅ |
| UI-03 | 服务器 Web 不提供本地日志查询 | 同上 | `GET /api/logs?limit=200` | 返回 404；日志统一由日志服务器 19630 提供 | ✅ |
| UI-04 | Web 素材上传写入房间视频目录 | 同上 | `POST /api/upload?groupId=1002&category=视频&path=ui-upload.bin` | `ok=true`，`/api/files` 返回 `ui-upload.bin` 且落盘在房间视频目录 | ✅ |
| UI-05 | Qt Widgets 桌面 UI 与 Web 同时可用 | MonitorWeb 运行 | 启动 `player-management-ui --host 127.0.0.1 --port <monitor> --self-test-ms 2500` | 输出 `UI_READY`，请求数 ≥3、房间数 ≥2、播放器数 ≥3，Web 服务不受影响 | ✅ |
| UI-06 | Web 页面 WebSocket 端口与监听一致 | MonitorWeb 运行 | 检查 `GET /` 注入的 `location.hostname+':'+<wsPort>+'/ws/monitor'` 并对该端口做 WS 握手 | 页面端口与 `--monitor-ws-port` 一致，101 握手成功，浏览器显示 `WS 已连接` | ✅ |
| FV-05 | 全房间在线播放器状态卡画面与文字 | 主播与分播启用 `preview=status-card` + `previewAllPlayers=true` | `GET /api/frames` 与逐个 `/api/frame?groupId=1002&guid=...` | 3 个成员均有 `image/jpeg` 帧且 JPEG > 8000 字节（含可读状态文字，非空白背景） | ✅ |
| UI-07 | `player-management-ui` 同时启动内嵌 Web 与桌面界面 | MonitorWeb 运行 | 启动 `player-management-ui --host 127.0.0.1 --port <monitor> --web-port <web> --web-ws-port <ws>` 并访问本地 Web 端口 | 启动行含 `web=http://127.0.0.1:<web>/`，页面与上游标记一致且 WS 端口指向本地 `<ws>`，`/api/rooms` 与上游一致，WS 101 握手成功 | ✅ |

---

## 11. 分组服务器（三类之一）：进程内多线程多分组与 Web/UI 测试表（GS）

> 仅适用于 `D:/CodeBudd/SHarePanelGroupServer` 这一类型；上层服务器下网关管理平台、分组服务器、音视频管理平台三类分组服务器互相独立、不能合并，
> 三者共同继承 `SharePanel::GroupServerBase`（`sc::groupserver`：`GroupServerIdentity` / `GroupServerUnit` /
> `GroupServerRegistryBase` / `GroupServerLogBase` / `GroupServerWebBase`），仅身份与业务实现不同。
> 配置：`config/group-server.json`；生产配置：`/home/xong/SHarePanelGroupServer/config/group-server.json`。
> 结果记录：`docs/GROUP_SERVER_V2_RESULTS.md`。

| 用例 | 测试项 | 前置条件 | 操作步骤 | 预期结果 | 自动化 |
|---|---|---|---|---|---|
| GS-01 | 配置文件驱动多分组 | `groups[]` 含 2 个分组与 `web/ui/watchdog` | 启动 `sharepanel-group-server --config <json>` | 单进程内每分组 1 个线程 + `QEventLoop`，`/api/state` 显示 `ready=2/groups=2`，`/api/groups` 两组 `ready=true` | ✅ |
| GS-02 | Web 管理页与 API | Web 必启 | `GET /`、`/api/state`、`/api/groups`、`/api/logs`、`/api/config` | 均 HTTP 200；页面含分组列表/详情/日志；`/api/config` 密码脱敏为 `***` | ✅ |
| GS-03 | WebSocket 实时推送 | Web 运行 | 对 `web.wsPort` 做 WS 握手 | `101 Switching Protocols`，每秒 `monitor.tick` | ✅ |
| GS-04 | 桌面 UI 与 Web 同时运行 | Web 运行 | `--ui` 或单独 `group-management-ui --self-test-ms 2500` | 输出 `UI_READY ... requests>=3 groups=2`；X11 窗口存在且 PID 匹配；Web 不受影响 | ✅ |
| GS-05 | 两分组独立上联与成员接入 | `1001` 与 `1003` 各有管理账号与 `group_servers` 绑定 | 分别向 `19600` 鉴权并按分配结果向 `19601`/`19621` 发 `group.join.req` | 两组分别返回各自 `dispatchToken`；`join ok=true`；上层 `peers` 中两个管理端 `online=1` | ✅ |
| GS-06 | 旧 CLI 单分组兼容 | 无配置文件 | 以 v1 `--group-id ... --uplink true ...` 启动 | 自动生成单分组配置，行为与 v1 一致；42 项回归全通过 | ✅ |
| GS-07 | CM-04 绑定基线兼容 | 单实例挂载多分组，`group_servers` 多于 2 行 | 运行 `server_full_regression.py` | CM-04 检查 1001/1002 基线绑定为子集；42/42 PASS | ✅ |
| GS-08 | 公共基类与三类身份隔离 | 三类分组服务器均链接 `SharePanel::GroupServerBase` | 1) 分别查询 `19612/api/state`、`19610/api/rooms`、`sharepanel-intermediate` 启动日志；2) 对 1001/1003 鉴权 | 身份分别为 `group` / `av-management` / `gateway-management`；1001→`192.168.1.13:19601`、1003→`192.168.1.13:19621`、1002→`192.168.1.13:19604`，互不混用 | ✅ |
| GS-09 | 基类改造后全量回归 | Windows/Linux 构建通过 | 运行 CTest 15/15、音视频 E2E 24/24、多房间 E2E 7/7、全模块回归 42/42 | 全部 0 FAIL | ✅ |
| GS-10 | 其他客户端集合与去网关域 | 1003 为「其他客户端域」，`program_types` 含 2003 其他客户端 | 1) 查询 `19612/` 与 `/api/groups`；2) 用 `group-client` 鉴权并加入 `19621`；3) 用 `gateway-gs-token` 加入 19621；4) 运行 42 项回归 | 页面标题仅含「其他客户端域」不含「网关域」；1003 分发 `19621/group-gs-token` 且 `join ok=true`；跨身份令牌被拒；42/42 PASS | ✅ |

---

## 12. 接入服务器聚合 Web / 桌面 UI 与守护进程优雅退出测试表（AC / SW）

> 用例脚本：`tests/e2e/access_console_e2e.py`、`tests/e2e/supervisor_web_ui_e2e.py`、`tests/e2e/server_full_regression.py`。
> 结果记录：`docs/ACCESS_CONSOLE_AND_GRACEFUL_SHUTDOWN.md`、`docs/SERVER_REGRESSION_RESULTS.md`。

| 用例 | 测试项 | 前置条件 | 操作步骤 | 预期结果 | 自动化 |
|---|---|---|---|---|---|
| AC-01 | 超级管理员鉴权（管理 API 与控制台） | 接入服务器 Web 运行 18080 | 未登录访问 `/api/clients`、`/api/state`、`/super/`；`POST /api/login` | 首个页面 `/` 与 `/api/clients` 免登录 200；`/api/state` 未登录 401；`/super/` 未登录显示登录页；正确账号密码 200 并下发会话 Cookie | ✅ |
| AC-02 | 当前在线客户端 | 已登录 | `GET /api/clients` | 返回全部在线客户端（含分组管理端），`onlineCount == len(clients)`，字段含 `guid/groupName/roleName/primary/transport/transportAddress` | ✅ |
| AC-03 | 客户端与服务器上下线记录 | 已登录 | `GET /api/events?limit=200`、`GET /api/events?kind=server&limit=50` | 含 `client.online/offline`、`server.online/offline`；按 `kind` 过滤准确；事件持久化到 `access-console-events.jsonl` | ✅ |
| AC-04 | 接入服务器不重复嵌入其他服务器 Web 链接 | 已登录 | `GET /api/links` + `/` + 守护进程 `19620/api/state` | `/api/links` 返回 404，页面不含链接面板；守护进程 Web 提供 ≥6 个 `webUrl` | ✅ |
| AC-05 | Web 与 UI 聚合状态 | 已登录 | `GET /api/state` | 含 `onlineClients` 与 `supervisor.processes`（7 台托管服务器，不含客户端与桌面 UI） | ✅ |
| AC-06 | 进程启停接口安全校验 | 已登录 | `POST /api/process/action` 传非法进程名与非法动作 | 均返回 HTTP 400 且 `ok=false`，不接受路径穿越或任意命令 | ✅ |
| AC-07 | 桌面 UI 聚合监控 | 已登录、Qt Widgets 环境 | `sharepanel-admin-ui --console-url <url> --self-test-ms 1500` | 输出 `UI_READY`；聚合页签含在线客户端、上下线事件与进程启停，与 Web 共用 `/api/*`，不重复嵌入其他服务器 Web 链接 | ✅ |
| SW-09 | 优雅退出指令通道 | 守护进程与托管服务器运行 | `POST /api/process/shutdown`（或 `shutdown <name>`） | 守护进程发送 `{"kind":"shutdown"}`；服务器回复 `shutdown.ack` 并自行 `exitCode=0`，事件记录 `shutdown_command`，不触发自动重启 | ✅ |
| SW-10 | 强制 kill 通道保留 | 同上 | `POST /api/process/kill`（或 `kill <name>`） | 子进程被 SIGKILL，事件记录 `event=kill`，作为退出指令超时的兜底保留 | ✅ |
| SW-11 | UI 隐藏指令与回执 | 模拟子进程注册 `uiCapable: true`，守护进程 Web 19620 | `POST /api/ui/visibility {"name":"gamma","visible":false}` 并读取 `/api/state` | 子进程收到 `ui.visibility` 并回带 token 的 `ui.visibility.ack`，状态 `uiVisible=false, uiApplied=true` | ✅ |
| SW-12 | 全局 UI 显隐指令与页面入口 | 同上 | `POST /api/ui/visibility {"visible":true}`，检查 `/` 页面 | 全局下发 `ui-show`；页面含「显示所有 UI」「隐藏所有 UI」、每进程「显示 UI」「隐藏 UI」按钮及 `/api/ui/visibility` | ✅ |
| SW-03 | 守护进程不提供日志查询与页面日志面板 | 守护进程运行 | `GET /api/state`、`GET /api/logs?name=alpha&limit=10`、`GET /` | `/api/state.displayName="守护进程"`；`/api/logs` 返回 404；页面不含「运行日志」面板 | ✅ |
| SW-13 | Web 页面显示中文名称/进程名/Web 地址/PID/启动时间/在线状态且无日志面板 | 守护进程 Web 运行 | `GET /api/state`、`GET /` 与任务托盘 UI 自检 | `/api/state` 顶层 `displayName="守护进程"`，每进程含 `displayName/name/pid/startedAtMs/state/health`；页面含「中文名称」「在线状态」「启动时间 / 运行时长」列与 `onlineBadge/formatStarted`；不含「运行日志」面板，提供日志服务器 19630 入口；托盘 UI 列一致 | ✅ |

---

## 13. 软件看门狗测试表（WD）

> 用例脚本：`tests/e2e/software_watchdog_e2e.py`、`tests/e2e/server_full_regression.py`（CM-12）。
> 结果记录：`docs/SOFTWARE_WATCHDOG_RESULTS.md`。

| 用例 | 测试项 | 前置条件 | 操作步骤 | 预期结果 | 自动化 |
|---|---|---|---|---|---|
| WD-01 | 全服务器内嵌软件看门狗并默认启用 | 守护进程托管 7 台服务器 | 解析守护进程配置中每个可执行程序执行 `--help`；检查 `/home/xong/logs/supervisor/*.out.log`、`*.err.log` | 每个程序均声明 `--watchdog-timeout-ms`；生产日志含 `[watchdog] enabled` 或 `watchdog enabled timeoutMs=` | ✅ |
| WD-02 | 事件循环卡死自动退出与统一日志告警 | 192.168.1.13 已编译日志服务器 | 启动 `sharepanel-log-server --watchdog-timeout-ms 600 --watchdog-heartbeat-ms 100 --watchdog-self-test-ms 1500` | 阻塞事件循环后看门狗输出 `unified-log-v1` 的 `watchdog.timeout` ERROR 行与线程诊断，以退出码 `70` 自行结束，由守护进程重启 | ✅ |
| CM-12 | 全部托管服务器进程内嵌软件看门狗 | 生产守护进程运行 | 扫描托管进程输出日志 | 7 台托管服务器均显示看门狗已启用 | ✅ |

---

## 14. 分组通讯转接服务器客户端信息卡片与重启测试表（GC）

> 用例脚本：`tests/e2e/group_client_management_e2e.py`。
> 结果记录：`docs/GROUP_CLIENT_MANAGEMENT_RESULTS.md`。

| 用例 | 测试项 | 前置条件 | 操作步骤 | 预期结果 | 自动化 |
|---|---|---|---|---|---|
| GC-01 | 客户端加入分组 | 1003 分组在线（19621） | 使用 `group-client / guid-group-client / group-gs-token` 发 `group.join.req` | `group.join.resp ok=true`，`roleName=终端` | ✅ |
| GC-02 | 按分组显示客户端连接信息 | 客户端在线 | `GET /api/clients` | 返回该分组 `clients`，含 `guid/alias/name/roleName/online/connectedAt/connectedAtUs/lastSeen/onlineSeconds/connectionId/canRestart` | ✅ |
| GC-03 | 下发客户端重启操作 | 客户端在线 | `POST /api/client/restart {"groupId":1003,"guid":"..."}` | `200 ok=true action=client.restart` | ✅ |
| GC-04 | 旧连接断开 | 已下发重启 | 在原 TCP 连接上 `recv` | 收到 EOF，连接被服务器主动关闭 | ✅ |
| GC-05 | 在线列表清除离线会话 | 旧连接断开 | `GET /api/clients` | 该 GUID 从在线列表移除 | ✅ |
| GC-06 | 客户端自动重连 | 客户端具备重连机制 | 重建 TCP 连接并发 `group.join.req` | `group.join.resp ok=true` | ✅ |
| GC-07 | 重连后连接时间与连接 ID 刷新 | 重连成功 | `GET /api/clients` | `connectionId` 与 `connectedAtUs` 均大于旧值 | ✅ |
| GC-08 | 不存在的客户端拒绝 | 无该 GUID 在线 | `POST /api/client/restart` 传不存在 GUID | `404 ok=false` | ✅ |
| GC-09 | 参数校验 | 同上 | 传空 GUID | `400 ok=false` | ✅ |
| GC-10 | 不提供服务器本地日志查询 | 分组服务器运行 | `GET /api/logs` | `404`，日志统一由日志服务器 19630 查询 | ✅ |
| GC-11 | 页面卡片结构与桌面 UI 一致性 | 分组服务器 Web 运行 | `GET /`；`group-management-ui --self-test-ms 2500` | 保留「分组详情与运行状态」卡片、新增「客户端信息」卡片与「重启」按钮，无「日志查看」面板；桌面 UI 输出 `UI_READY` | ✅ |

### 12.1 接入服务器客户端连接监控页与超级管理员控制台入口（AC-08 ~ AC-12）

> 用例脚本：`tests/e2e/access_clients_e2e.py`。结果记录：`docs/ACCESS_CLIENTS_RESULTS.md`。

| 用例 | 测试项 | 前置条件 | 操作步骤 | 预期结果 | 自动化 |
|---|---|---|---|---|---|
| AC-08 | 首个页面免登录聚焦在线客户端连接信息 | 接入服务器 `18080`，**未登录** | `GET /`、`GET /api/clients`、`GET /api/state` | `/` 200 且标题为「客户端连接监控」，表格含连接时间/IP/MAC/ID(GUID)/账号/名称/分组/角色/在线时长/最近活跃；`/api/clients` 200；`/api/state` 401；不含分组管理、程序类型、运行日志板块 | ✅ |
| AC-09 | 标题栏右侧超级管理员控制台入口 | 同上（未登录） | `GET /` | 标题栏右侧含 `SharePanel 超级管理员控制台` 链接且 `href="/super/"` | ✅ |
| AC-10 | 超级管理员控制台需登录进入 | 未登录 → `admin/admin` 登录 | `GET /super/` → `POST /api/login` → `GET /super/` | 未登录显示「超级管理员登录」页；登录后 200，标题为「SharePanel 超级管理员控制台」，含分组管理/客户端账号管理/程序类型/角色/进程启停，含返回 `/` 入口，无日志面板 | ✅ |
| AC-11 | `/api/clients` 免登录字段完整 | 客户端在线 | 未登录 `GET /api/clients` | 每客户端含 `guid/account/ip/mac/connectedAt/connectedAtUs/onlineSeconds/lastSeen` | ✅ |
| AC-12 | 局域网客户端真实 IP 与 ARP MAC | 客户端从局域网接入 | 从 Windows 局域网连接 `19600` 鉴权后查询 `/api/clients` | `ip` 为客户端真实 IP，`mac` 为服务器 ARP 表中的物理地址；本机回环 MAC 显示 `-` | ✅ |
