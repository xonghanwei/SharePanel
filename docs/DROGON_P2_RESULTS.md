# Drogon Web 升级版 P2 三类分组服务器 Web + WS 测试结果

- 目标主机：`192.168.1.13`（仅在该机编译与测试）
- 承接阶段：P0 公共桥接、P1 日志服务器/守护进程试点，详见 `docs/DROGON_P0_P1_RESULTS.md`
- 升级原则：**保持原方法旧接口同时可跑、可随时降级回退**
- 专项测试脚本：`tests/e2e/drogon_p2_e2e.py`

## 1. 升级范围与并行端口

三类分组服务器已共用 `SharePanel::GroupServerWebBase`（HTTP + WebSocket 基类），因此 P2 在该基类统一接入 Drogon 并行 Web + WS，业务 handler、页面、客户端信息卡片与重启接口完全不变。

| 服务器（身份） | 旧 Qt Web / WS | Drogon Web / WS | 说明 |
|---|---|---|---|
| 分组通讯转接服务器 | `19612` / `19613` | `19633` / `19633/ws/monitor` | 共用 `GroupManagementWeb::handleRequest` / `tickMessage` |
| 网关管理服务器 | `19622` / `19623` | `19634` / `19634/ws/monitor` | 共用 `GatewayManagementWeb::handleRequest` / `tickMessage` |
| 音视频管理服务器 | `19610` / `19611` | `19635` / `19635/ws/monitor` | 共用 `MonitorWeb::handleRequest` / `tickMessage` |

生产 UFW 已放行 `19633:19635/tcp`。连同 P1 的 `19631`（守护进程）与 `19632`（日志服务器），同机共 5 个 Drogon 实例并行运行，均通过 `enableReusePort(true)` 绕过 `/tmp/drogon.lock` 全局锁。

## 2. 实现要点

- `SharePanel/Web/DrogonQtBridge.h` 扩展 WS 支持：新增 `WsHooks`（`path/onOpen/onText/onClose`）与 `BridgeWsController`，路由仅在调用方提供 `path` 时注册（P1 服务仍 HTTP-only）；`broadcastText()` 通过 `drogon::app().getLoop()->queueInLoop()` 推送到全部 Drogon WS 连接。
- `SharePanel/GroupServerBase/GroupServerWebBase.h` 新增 `setDrogonUpgrade(port, host)`；在 `SHAREPANEL_ENABLE_DROGON_WEB` 且 Linux 条件下启动 Drogon 并行 HTTP/WS 端点，把 `WebRequest` 转成 `GroupServerHttpRequest` 后调用与旧 `QTcpServer` 完全相同的 `handleRequest()`；`onWsTextMessage()` 由 Drogon IO 线程经 `Qt::QueuedConnection` 派发到 Qt 主线程；`broadcastTick()` 与 `ping -> pong` 同时广播到旧 WS 与 Drogon WS。
- `SharePanel/Web/DrogonUpgradeOptions.h`：统一 `--drogon-web-port` / `--drogon-web-host`（环境变量 `SHAREPANEL_DROGON_WEB_PORT/HOST`），默认 `0` 关闭。
- 三个入口 `main.cpp` 仅增加选项注册与 `setDrogonUpgrade()` 两处调用；三个 CMakeLists 增加 `SP_ENABLE_DROGON_WEB`（默认 OFF）。

## 3. 测试与回归结果（192.168.1.13）

| 测试 | 结果 | 关键结论 |
|---|---|---|
| `tests/e2e/drogon_p2_e2e.py`（DP-08～DP-12） | **5/5 PASS** | 3 组 × 8 条 HTTP 路径逐字节一致；3 组 tick 契约一致且 ping/pong 延迟 0～1ms；跨栈广播 ping→旧 WS 与 Drogon WS 均收到 pong；100 并发 100/100；独立实例回退与双栈切换正常 |
| `tests/e2e/server_full_regression.py` | **43 PASS / 0 FAIL / 3 N/A** | 全模块回归无回退 |
| `tests/e2e/drogon_p1_e2e.py` | **10/10 PASS** | P1 双栈与回退不受影响 |
| `tests/e2e/group_client_management_e2e.py` | **11/11 PASS** | 分组客户端信息卡片、重启与 `/api/logs` 404 不变 |
| `tests/e2e/software_watchdog_e2e.py` | **3/3 PASS** | 7/7 看门狗启用，自检退出码 70 |
| `tests/e2e/access_clients_e2e.py` | **10/10 PASS** | 接入首页免登录与 `/super/` 登录次序不变 |
| `SHarePanelPlayerGroupServer` CTest | **15/15 PASS** | 音视频房间/播放器单元测试全通过 |

编译验证：`SP_ENABLE_DROGON_WEB=ON` 与 `OFF` 三工程全目标构建均 0 error；`OFF` 构建即完整降级回退到原 Qt HTTP/WS 实现。

## 4. 降级回退

在 `SHarePanelSupervisor/config/sharepanel-supervisor.json` 中移除三类分组服务器的 `--drogon-web-port`（或设为 `0`）并重启守护进程，旧 Web/WS 端口与全部业务保持原样。CMake 保持 `SP_ENABLE_DROGON_WEB=OFF` 即可在不安装 Drogon 的 Windows / RK3576 环境按原实现构建。

## 5. 结论

P2 完成：三类分组服务器 Web + WS 已统一升级到 Drogon 并行栈，旧接口、旧方法与旧 WS 端口同时可跑，支持一键降级，回归零失败。后续可按评估方案评估 P3（接入服务器与音视频帧流压测）。
