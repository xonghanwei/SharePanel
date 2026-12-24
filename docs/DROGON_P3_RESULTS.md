# Drogon Web 升级版 P3 接入服务器与音视频帧流测试结果

- 目标主机：`192.168.1.13`（仅在该机编译与测试）
- 承接阶段：P0 公共桥接、P1 日志/守护进程、P2 三类分组服务器 Web + WS，详见 `docs/DROGON_P0_P1_RESULTS.md`、`docs/DROGON_P2_RESULTS.md`
- 升级原则：**保持原方法旧接口同时可跑、可随时降级回退**
- 专项测试脚本：`tests/e2e/drogon_p3_e2e.py`

## 1. 升级范围与并行端口

| 服务器 | 旧 Qt Web | Drogon Web | 说明 |
|---|---:|---:|---|
| 接入服务器（`sharepanel-node` 内嵌 Web） | `18080` | `19636` | 新旧 Web 共用 `AdminWebServer::dispatch()`，会话/鉴权/首页免登录次序/进程控制完全一致 |
| 音视频管理服务器（P2 已升级） | `19610` / WS `19611` | `19635` / `19635/ws/monitor` | P3 增加 JPEG 帧流与电视墙接口并发/二进制一致性验收 |

生产 UFW 已放行 `19636/tcp`。连同 P1/P2 的 `19631`～`19635`，同机共 **6 个 Drogon 实例并行运行**，无 `/tmp/drogon.lock` 阻塞。

## 2. 实现要点

- `SharePanel/Web/DrogonQtBridge.h`：`WebRequest` 增加 `headers`（小写键）与 `WebResponse` 增加 `headers`，兼容 Drogon 将 `Cookie` 单独解析到 `req->cookies()` 的行为（缺失 `cookie` 头时合成），并支持回传 `Set-Cookie`。
- `apps/sharepanel-admin-web/adminwebserver.h`：`HttpConnection` 增加 detached 响应捕获字段，`sendBytes()` 在 detached 模式下写入响应对象而不触碰 `QTcpSocket`；新增 `dispatch()` 与 `startDrogonUpgrade()`，所有既有 `handleRequest()`、`isAuthenticated()`、`issueSession()`、`processAction()` 方法签名与行为不变。
- `apps/sharepanel-node/main.cpp`、`apps/sharepanel-admin-web/main.cpp`：复用 `DrogonUpgradeOptions.h` 的 `--drogon-web-port` / `--drogon-web-host`（默认 0 关闭），在旧 Web 监听成功后启动 Drogon 并行端口。
- 顺带修复：
  - `SHarePanelSupervisor/src/main.cpp` 守护进程自身日志转发只消费完整行，避免启动期半行被跳过导致 CM-11 偶发失败；
  - `player-management-ui/management_web_proxy.cpp` 上游 HTTP 4xx/5xx 原样透传，不再将 404 伪装为 502；
  - `av_management_e2e.py` 中 UI-01/UI-03/UI-07 更新为现行「服务器 Web 不显示日志、`/api/logs` 404」规则，并加入桌面 UI 代理启动重试。

## 3. 测试与回归结果（192.168.1.13）

| 测试 | 结果 | 关键结论 |
|---|---|---|
| `tests/e2e/drogon_p3_e2e.py`（DP-13～DP-17） | **5/5 PASS**（连续 3 轮） | 接入 8 条免登录/受保护路径逐字节一致；错误密码、登录、Set-Cookie 会话、`/super/` 控制台、`/api/process/action`、登出生命周期双栈一致；电视墙与帧流 8 路径一致 + 100 并发 100/100；6 个 Drogon 实例在线且无锁 |
| `tests/e2e/server_full_regression.py` | **43 PASS / 0 FAIL / 3 N/A**（连续 3 轮） | 全模块回归零失败，CM-11 稳定通过 |
| `tests/e2e/access_clients_e2e.py` | **10/10 PASS** | 首页免登录、标题栏超级管理员入口、`/super/` 登录次序不变 |
| `tests/e2e/access_console_e2e.py` | **14/14 PASS** | 超级管理员控制台全部用例通过 |
| `SHarePanelPlayerGroupServer/tests/e2e/av_management_e2e.py` | **24/24 PASS**（连续 2 轮） | 音视频管理、房间隔离、JPEG 帧中继、电视墙、桌面 UI 与内嵌 Web 一致，`/api/logs` 404 |
| `tests/e2e/drogon_p1_e2e.py` | **10/10 PASS** | P1 双栈与回退不受影响 |
| `tests/e2e/drogon_p2_e2e.py` | **5/5 PASS** | P2 分组类 HTTP/WS 双栈不受影响 |
| `tests/e2e/software_watchdog_e2e.py` | **3/3 PASS** | 7/7 看门狗启用，自检退出码 70 |
| `tests/e2e/group_client_management_e2e.py` | **11/11 PASS** | 分组客户端管理不变 |
| `SHarePanelPlayerGroupServer` CTest | **15/15 PASS** | 音视频房间/播放器单元测试全通过 |

编译验证：`SP_ENABLE_DROGON_WEB=ON` 全目标构建 0 error；`OFF` 回退构建 `sharepanel-node`、`sharepanel-admin-web` 均 0 error。

## 4. 降级回退

在 `SHarePanelSupervisor/config/sharepanel-supervisor.json` 中删除 `access-server` 的 `--drogon-web-port 19636`（或设为 `0`）并重启守护进程；其余 5 台服务器可各自独立关闭 `--drogon-web-port` 回退旧 Qt Web/WS。CMake 保持 `SP_ENABLE_DROGON_WEB=OFF` 可在无 Drogon 的 Windows / RK3576 环境按原实现构建。

## 5. 结论

P3 完成：接入服务器会话鉴权、首页免登录次序、聚合监控与进程控制接口已通过 Drogon 并行栈提供；音视频管理服务器 JPEG 帧流与电视墙双栈一致性及并发压测通过。P0～P3 全部保持旧接口与回退开关，回归零失败。剩余 P4（表演服务器与文件服务器）按评估建议维持现状，除非另有收益评估结论。
