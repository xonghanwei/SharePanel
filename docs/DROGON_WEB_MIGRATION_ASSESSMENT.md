# SharePanel Web 层迁移至 Drogon 评估方案

日期：2026-12-24
环境基线：`192.168.1.13`（Ubuntu 24.04.5 / Qt 6.4.2 / PostgreSQL 16 / **Drogon 1.8.7**，apt 官方包）
性质：评估方案 + P0～P4 升级实施记录；原方法旧接口与降级开关始终保留

## 1. 结论摘要

**不建议一次性全量替换；推荐「Drogon 独立线程 + Qt 业务桥接、按服务器渐进试点」的迁移路线。**

核心判断：

1. 当前七台服务器与守护进程的 Web 均为**与服务器同进程的自研 Qt HTTP/WebSocket 层**，直接复用业务进程内的 `GroupSharedState`、`QSqlDatabase`、`QProcess`、`QTimer`、WebSocket 广播与统一日志，契约稳定、回归测试完备（46 项全模块回归）。
2. `192.168.1.13` 当前生效版本已切换为 Ubuntu 官方源 **Drogon 1.8.7**（`libdrogon-dev` + `drogon`），实测 `postgresql: yes (pipeline mode: yes)`、`mariadb: yes`、`sqlite3: yes`、`hiredis: yes`，并已通过 Drogon ORM 直连生产库 `sharepanel` 查询成功；但仍建议 Web 层迁移时保留现有 Qt SQL / libpq 数据层，不把 ORM 迁移与 Web 迁移耦合。原源码版 1.9.12（无 PG 后端）已整体备份至 `/opt/drogon-1.9.12-backup`，可按需恢复。
3. Drogon 目前**仅安装在 192.168.1.13**，RK3576（Ubuntu 22.04 / cmake 3.22.1 / g++ 11.4）、Windows、Android NDK 均未安装，全量迁移会带来跨平台构建与部署负担。
4. 局域网设备级并发规模下，现有 Web 层不是性能瓶颈；迁移的主要收益是长期可维护性、成熟 HTTP/WebSocket/中间件能力，而非即时吞吐提升。
5. 已按「P0 公共桥接 → P1 日志/守护进程试点 → P2 三类分组服务器 HTTP+WS → P3 接入服务器与音视频帧流 → P4 表演服务器与文件服务器」完成全部实施，全部保持旧接口与 `--drogon-web-port 0` 降级回退。

## 2. 现状清单

### 2.1 Web 模块规模与耦合度（代码实测）

| 服务器 / 模块 | 主要文件 | 行数 | 路由数 | 主要 Qt 耦合 | 迁移难度 |
|---|---|---:|---:|---|---|
| 接入服务器 `18080` | `SHarePanelServer/apps/sharepanel-admin-web/adminwebserver.h` | 1128 | 30 | `QTcpServer`/`QTcpSocket`、`QProcess`、`QJson`、`QFile`、Cookie 会话 | 高 |
| 公共分组 Web 基类 | `SHarePanelServer/include/SharePanel/GroupServerBase/GroupServerWebBase.h` | 318 | — | `QTcpServer`/`QTcpSocket`、`QWebSocketServer`、`QTimer`、`QHostAddress` | 中高 |
| 网关管理服务器 `19622` | `SHarePanelServer/apps/sharepanel-intermediate/main.cpp` | 783（含业务） | 4 | 继承 `GroupServerWebBase` | 中 |
| 音视频管理服务器 `19610`/`19611` | `SHarePanelPlayerGroupServer/src/control/MonitorWeb.cpp` | 618 | — | `QWebSocketServer`、`QTimer`、`QJson`、`QFile`（JPEG 帧） | 高 |
| 播放器管理 UI 内嵌代理 | `SHarePanelPlayerGroupServer/apps/player-management-ui/management_web_proxy.cpp` | 358 | — | `QTcpServer`、`QWebSocketServer`、HTTP 反向代理 | 中 |
| 分组通讯转接服务器 `19612`/`19613` | `SHarePanelGroupServer/src/control/GroupManagementWeb.cpp` | 395 | 7 | 继承 `GroupServerWebBase`、`QJson` | 中 |
| 表演服务器 `18081` | `SHarePanelLightShowServer/web/WebServer.cpp` | 988 | 26 | `QHttpServer`（Qt6≥6.8）、`QWebSocketServer`、`QJson`、信号槽 | 中高（已用 Qt 官方模块，收益低） |
| 文件服务器 `19606` | `SHarePanelFileServer/fileserver/src/httpserver.cpp` + `webui.h` | 2230 + 1297 | 36 | 独立线程 `QTcpSocket` 阻塞 I/O、`QFile`、`QMutex`、`QThread` | 最高 |
| 日志服务器 `19630` | `SHarePanelLogServer/src/main.cpp` | 582 | 8 | `QTcpServer`/`QTcpSocket`、`QTimer`、`QJson`、`QFile` | **低** |
| 守护进程 `19620` | `SHarePanelSupervisor/src/webconsole.cpp` + `webconsole_html.h` | 417 + 281 | 8 | `QTcpServer`/`QTcpSocket`、`QJson`、`QHostAddress` | **低** |

### 2.2 必须保持不变的现行契约

- **Web 与服务器同进程**：七台服务器均内嵌 Web，不新增独立 Web 进程或端口；守护进程 `/api/state` 的 `webUrl` 指向各服务器自身端口。
- **页面与前端**：原生 HTML5 + CSS3 + JavaScript，无前端框架/构建链；Drogon 上线后静态页面可直接复用。
- **API 契约**：`/api/state`（含 `displayName`）、`/api/clients`、`/api/events`、`/api/process/action`、`/api/frame`（JPEG 二进制）、`/api/ingest`、`/api/logs?date=...`（仅日志服务器提供）等。
- **鉴权次序**：接入服务器 `/` 与 `/api/clients` 免登录，`/super/` 与管理 API 需超级管理员登录；其余功能服务器仅限本机/私网访问（`isAllowedMonitorPeer()`，含 IPv4-mapped IPv6 归一化）。
- **统一日志**：`unified-log-v1` 经 `LogForwarder` 汇入日志服务器；除 `19630` 外所有服务器 `/api/logs` 返回 404，Web/UI 不显示日志。
- **运行时治理**：进程内软件看门狗 `ProcessWatchdog`、优雅退出 `SupervisorControl::attach`、UI 显隐 `ui.visibility`、守护进程仅托管 7 台服务器（不含客户端与桌面 UI）。

## 3. 目标环境能力矩阵（192.168.1.13）

| 项 | 现状 |
|---|---|
| Drogon 版本 | **1.8.7+ds-1.1build1**（`/usr/include/drogon/version.h`），Trantor 1.5.12；原 1.9.12 整体备份在 `/opt/drogon-1.9.12-backup` |
| CMake 集成 | `/usr/lib/x86_64-linux-gnu/cmake/Drogon/DrogonConfig.cmake`，导入目标 `Drogon::Drogon`；`find_package` 前设 `CMAKE_CXX_STANDARD 17`；需已装 `libmariadb-dev`、`libhiredis-dev`、`libbrotli-dev`、`libpq-dev`、`libjsoncpp-dev`、`uuid-dev`、`libsqlite3-dev`、`libyaml-cpp-dev` |
| 已启用特性 | `postgresql: yes (pipeline mode: yes)`、`mariadb: yes`、`sqlite3: yes`、`hiredis: yes`、`brotli: yes`、`yaml-cpp: yes` |
| 未启用特性 | `ssl/tls backend: None`、`c-ares: no`、`boost: no`（1.9.12 备份版为 OpenSSL + c-ares，但无 PG/MySQL/Redis） |
| 为何选用 1.8.7 | 1.9.12 源码编译时未传 `-DBUILD_POSTGRESQL=ON`（默认 OFF、不会自动探测 libpq）导致 `postgresql: no`；发行版 1.8.7 已编译进 PG/MariaDB/Redis，装回后实测 ORM 直连生产库成功 |
| 命令行工具 | `/usr/bin/drogon_ctl`（`drogon_ctl version` 可用） |
| pkg-config | 无 `drogon.pc` / `trantor.pc`（qmake 工程需手工指定头/库路径） |
| 跨平台就绪度 | RK3576 未安装（cmake 3.22.1 / g++ 11.4 / Ubuntu 22.04）；Windows、Android NDK 未安装 |

实测基线：最小 CMake 工程 `find_package(Drogon CONFIG REQUIRED)` 解析 `DROGON_VERSION=1.8.7`、`/usr/include`，`Drogon::Drogon` 编译通过；`GET /health` 返回 `{"framework":"drogon","ok":true,"version":"1.8.7"}`；`GET /api/pg` 经 `createDbClient("postgresql", "127.0.0.1", 5432, "sharepanel", "postgres", ...)` + `execSqlAsync` 返回 `{"db":"sharepanel","groups":3,"ok":true,"peers":11}`；`ldd` 确认 `libdrogon.so.1`、`libtrantor.so.1`、`libpq.so.5` 来自 `/lib/x86_64-linux-gnu`。生产守护进程 7/7 running / 7/7 healthy 未受影响。

## 4. 可选技术路线对比

| 路线 | 做法 | 优点 | 风险 / 代价 | 评价 |
|---|---|---|---|---|
| **A. Drogon 独立 IO 线程 + Qt 业务桥接（推荐）** | 在服务器进程内启动 Drogon `app().run()` 于独立 `std::thread`；HTTP/WS 请求转成纯 C++ DTO，经 `QMetaObject::invokeMethod(..., Qt::BlockingQueuedConnection)` 派发到 Qt 主线程执行既有业务；WS 广播由 Qt 侧投递到 Drogon event loop | 业务代码、Qt SQL、QProcess、QTimer、看门狗零改动；可按服务器逐个切换；随时回滚；满足「同进程」规则 | 需严格处理线程亲和性与队列超时；每次请求有一次线程切换；`Qt::BlockingQueuedConnection` 需防死锁（Drogon 线程不得持 Qt 对象锁） | **首选** |
| B. Drogon 主导 + 业务去 Qt 化 | 以 Drogon 为主循环，HTTP/WS 全部改 Drogon Controller，DB 改 Drogon ORM（1.8.7 已支持 PostgreSQL/MariaDB/SQLite/Redis）或 libpq，定时器改 Drogon timer，进程管理改原生 API | 最终架构最统一，无双事件循环 | 改动覆盖全部业务层；1.8.7 无 TLS 后端与 c-ares；跨平台移植成本高；回归面大 | 长期目标，不宜首期 |
| C. 独立 Drogon 反向代理 / 网关 | 新增单独 Drogon 进程转发至现有 Qt Web | 对现有代码零侵入 | 违反「Web 与服务器同进程」规则；多一个托管进程与端口；不解决现有 Web 层能力问题 | **不推荐** |

### 路线 A 的关键设计点

1. **公共桥接组件** `SharePanel/Web/DrogonQtBridge.h/.cpp`（放在 `SHarePanelServer/include` 以便各工程复用）：
   - `WebRequest` / `WebResponse` 纯 C++ 结构体（method、path、query、headers、body、status、contentType、binaryBody）。
   - `DrogonQtBridge::start(port, host, QtObject* handler)`：启动 Drogon 线程，注册通配 handler `app().registerHandler("/{path}", ...)` 与 `WebSocketController`；收到请求后按路径转换为 `WebRequest` 投递到 Qt 线程。
   - `DrogonQtBridge::broadcastWs(const QByteArray&)`：由 Qt 线程调用，通过 `drogon::app().getLoop()->queueInLoop()` 向所有 WS 连接广播（不在 Qt 线程直接触碰 Drogon 连接对象）。
   - `DrogonQtBridge::stop()`：调用 `drogon::app().quit()` 并 `join()`，与 `SupervisorControl` 的 `shutdown` 回调联动。
2. **线程亲和性红线**：`QTcpSocket`、`QSqlDatabase`、`QWebSocketServer`、`QTimer`、`QProcess` 只在 Qt 主线程访问；Drogon 的 `HttpRequestPtr` / `WebSocketConnectionPtr` 只在 trantor IO 线程访问；两侧只交换纯值 DTO。
3. **编译开关**：为各工程增加 `SPGS_USE_DROGON_WEB` / `SP_ACCESS_DROGON_WEB` 等 CMake 选项（默认 OFF），保证 Windows / RK3576 无 Drogon 时仍能按原实现构建；在 192.168.1.13 生产构建显式打开。

## 5. 风险清单与缓解措施

| 风险 | 影响 | 缓解 |
|---|---|---|
| 1.8.7 缺少 TLS 后端与 c-ares | apt 版未编译 OpenSSL / c-ares，`drogon_ctl version` 显示 `ssl/tls backend: None`、`c-ares: no`；若 Drogon Web 需直接暴露 HTTPS 或内置 DNS 需另解 | 生产 Web 仅在局域网以 HTTP 提供，TLS 由外围反向代理处理；如需 1.9.12 的 OpenSSL + c-ares，可恢复 `/opt/drogon-1.9.12-backup` 并自行以 `-DBUILD_POSTGRESQL=ON` 重编 |
| 双事件循环死锁 / 线程亲和性崩溃 | 服务假死或崩溃，触发看门狗 | 桥接层只允许值传递；超时（如 5s）返回 503；禁止在 Drogon 线程调用 Qt 对象；WS 广播一律 `queueInLoop` |
| 大文件与二进制流 | `/api/frame` JPEG、FileServer 上传下载需流式支持 | 先不迁移 FileServer；P3 对 `/api/frame` 做专项二进制/分片压测；必要时使用 Drogon streaming response |
| qmake 工程无 `.pc` 文件 | `SHarePanelFileServer/fileserver/fileserver.pro` 难以引入 Drogon | 如迁移 FileServer，改手工 `INCLUDEPATH/LIBS` 或转为 CMake；建议放到最后 |
| Android 主循环暂停约束 | FileServer 原生 socket 线程是为规避 Android 切浏览器时 Qt 事件循环暂停 | Drogon 独立 IO 线程理论上同样满足，但必须先验证 Android NDK 能否编译 Drogon |
| 私网白名单与会话 Cookie | 安全边界回退 | 在桥接入口复用 `isAllowedMonitorPeer()`、Cookie 会话校验与 401 逻辑，逐个接口对照回归 |
| 优雅退出与看门狗 | `shutdown` 指令后进程不能及时退出 | `stop()` 调用 `drogon::app().quit()` 并 join IO 线程；纳入 `ProcessWatchdog` 心跳与 `SupervisorControl` 退出回调 |
| 跨平台一致性 | 192.168.1.13 与 Windows/RK3576 行为不一致 | 保持编译开关默认 OFF；非 Linux 生产构建仍走原 Qt 实现；仅在 Linux 生产启用 Drogon |
| Linux `/tmp/drogon.lock` 全局独占锁 | 同机只能有一个 Drogon 进程成功监听，第二个实例 IO 线程阻塞在 `flock` | 在 `DrogonQtBridge::startImpl()` 中调用 `app.enableReusePort(true)`，跳过 Drogon 1.8.7 的 `DrogonFileLocker`；已实测守护进程 19631 与日志服务器 19632 并行工作，无需重编 Drogon |

## 6. 分阶段实施建议与工作量估算

| 阶段 | 内容 | 估计工作量 | 退出标准 |
|---|---|---:|---|
| **P0（已完成）** | 公共 `DrogonQtBridge`、CMake 选项 `SP_ENABLE_DROGON_WEB`、DTO/线程规范、`enableReusePort` 绕锁、192.168.1.13 编译与烟测 | 1.5 人日 | 已完成：ON/OFF 均 0 error；双栈并行与降级回退通过 |
| **P1（已完成）** | 日志服务器 `19630` + Drogon `19632`（`/api/ingest`、`/api/logs?date=`、`/api/dates`）与守护进程 `19620` + Drogon `19631`（`/api/state`、`/api/process/start|stop|restart`、`/api/ui/visibility`） | 2 人日 | 已完成：DP 10/10、全模块 43 PASS / 0 FAIL / 3 N/A、WD 3/3、AC 10/10、GC 11/11；详见 `docs/DROGON_P0_P1_RESULTS.md` |
| **P2（已完成）** | `GroupServerWebBase` 统一扩展 Drogon HTTP + WS（`/ws/monitor`），三类分组服务器并行 `19633`/`19634`/`19635`，旧接口与旧 WS 不变 | 3 人日 | 已完成：DP 5/5、GC 11/11、WS ping/pong 0～1ms、跨栈广播正常；详见 `docs/DROGON_P2_RESULTS.md` |
| **P3（已完成）** | 接入服务器 `18080` + Drogon `19636`（会话鉴权、聚合监控、进程启停）；音视频管理 `19610`/`19635`（JPEG 帧流、电视墙双栈并发） | 6 人日 | 已完成：DP 5/5（连续 3 轮）、AC 10/10、AC 14/14、音视频 E2E 24/24、全模块 43 PASS / 0 FAIL / 3 N/A；首页免登录/`/super/` 登录次序不变；详见 `docs/DROGON_P3_RESULTS.md` |
| **P4（已完成）** | 表演服务器 `18081` + Drogon `19637`（HTTP+WS）、文件服务器 `19606` + Drogon `19638`（`HttpResponseSink` 共用 36 条路由） | 8 人日 | 已完成：DP 5/5、全模块 43 PASS / 0 FAIL / 3 N/A、P1 10/10、P2 5/5、P3 5/5、WD 3/3；8 个 Drogon 实例并行无锁；详见 `docs/DROGON_P4_RESULTS.md` |

合计 P0～P4 已交付约 **20 人日**（不含 Windows / RK3576 / Android 的 Drogon 移植）；全部保持旧接口与回退开关，详见 `docs/DROGON_P0_P1_RESULTS.md`、`docs/DROGON_P2_RESULTS.md`、`docs/DROGON_P3_RESULTS.md`、`docs/DROGON_P4_RESULTS.md`。

## 7. 验证与验收基线

迁移每一阶段均须通过以下现有自动化（192.168.1.13 远程执行，不在 Windows 重复构建）：

| 测试 | 当前基线 |
|---|---|
| `tests/e2e/server_full_regression.py` | 43 PASS / 0 FAIL / 3 N/A（46 项） |
| `SHarePanelSupervisor/tests/e2e/supervisor_web_ui_e2e.py` | 12/12 PASS |
| `tests/e2e/access_clients_e2e.py` | 10/10 PASS |
| `tests/e2e/access_console_e2e.py` | 14/14 PASS |
| `tests/e2e/group_client_management_e2e.py` | 11/11 PASS |
| `tests/e2e/software_watchdog_e2e.py` | 3/3 PASS |
| `tests/e2e/av_management_e2e.py` | 24/24 PASS |
| `tests/e2e/drogon_p1_e2e.py` | 10/10 PASS（P0/P1 已完成） |
| `tests/e2e/drogon_p2_e2e.py` | 5/5 PASS（P2 已完成） |
| `tests/e2e/drogon_p3_e2e.py` | 5/5 PASS（P3 已完成，连续 3 轮） |
| `tests/e2e/drogon_p4_e2e.py` | 5/5 PASS（P4 已完成） |

Drogon 专项验收实测（DP-01～DP-22）：
- 100 并发 `/api/state` 与 `/api/logs?date=...` 稳定性、无 FD 泄漏；
- 三类分组服务器旧 WS 与 Drogon `/ws/monitor` tick 契约一致，ping/pong 延迟 0～1ms，跨栈广播正常；
- 接入服务器免登录/受保护路径、Cookie 会话、`/super/` 控制台与进程控制双栈逐字节一致；音视频 `/api/frame` JPEG 二进制与电视墙 8 路径一致 + 100 并发 100/100；
- `shutdown` 指令后 `drogon::app().quit()` 正常退出、守护进程 7/7 running/healthy，8 个 Drogon 实例 `19631`～`19638` 并行无 `/tmp/drogon.lock` 阻塞；
- 表演服务器 WS 首帧与 ping/pong 双栈一致；文件服务器 36 条路由（含上传/下载二进制与 `Content-Disposition`）双栈一致，100 并发 100/100；
- `SP_ENABLE_DROGON_WEB=ON/OFF`（CMake + qmake）构建均 0 error。

## 8. 待决策事项

1. **P0～P4 已完成并作为升级版本交付**（旧接口、并行端口与开关回退均验证）；Drogon Web 迁移路线全部落地。
2. 迁移范围限定为 **192.168.1.13 生产 Linux**，还是要求 Windows / RK3576 / Android 同步支持？
3. 当前 1.8.7 已具备可用的 PostgreSQL ORM，是否需要在 Web 迁移中一并改用 Drogon ORM（建议先保持 Qt SQL / libpq，与 Web 层解耦）；如未来需要 TLS/c-ares，是否恢复 `/opt/drogon-1.9.12-backup` 并以 `-DBUILD_POSTGRESQL=ON` 重编？
4. 文件服务器大文件下载当前经 Drogon 响应缓冲返回（小文件双栈已验证一致）；若后续需要 GB 级文件，可改用 Drogon streaming response 或继续由旧 `19606` 端口提供。
