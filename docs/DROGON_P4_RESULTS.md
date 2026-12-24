# Drogon Web 升级版 P4 表演服务器与文件服务器测试结果

- 目标主机：`192.168.1.13`（仅在该机编译与测试）
- 承接阶段：P0 公共桥接、P1 日志/守护进程、P2 三类分组服务器、P3 接入服务器与音视频帧流，详见 `docs/DROGON_P0_P1_RESULTS.md`、`docs/DROGON_P2_RESULTS.md`、`docs/DROGON_P3_RESULTS.md`
- 升级原则：**保持原方法旧接口同时可跑、可随时降级回退**
- 专项测试脚本：`tests/e2e/drogon_p4_e2e.py`

## 1. 升级范围与并行端口

| 服务器 | 旧接口 | Drogon 并行接口 | 说明 |
|---|---:|---:|---|
| 表演服务器 `lightshow-server` | `18081` HTTP + WS `/`、`/ws` | `19637` HTTP + WS `/ws` | 新旧 Web 共用 `WebServer::dispatch()`；`/api/status`、`/api/state`、`/api/queues`、`/api/control`、`/api/command`、`/api/describe`、`/api/ping` 与 WS 状态广播完全一致 |
| 文件服务器 `FileServer` | `19605` TCP、`19606` HTTP | `19638` HTTP | 新旧 Web 共用 `HttpServer::dispatch()`；`HttpResponseSink` 抽象让原有 `QTcpSocket` 工作线程与 Drogon 共用全部 36 条路由，旧数据面与独立线程原生 socket 零改动 |

生产 UFW 已放行 `19637:19638/tcp`。连同 P1～P3 的 `19631`～`19636`，同机共 **8 个 Drogon 实例并行运行**，无 `/tmp/drogon.lock` 阻塞。

## 2. 实现要点

- `SHarePanelLightShowServer`：
  - 根 `CMakeLists.txt` 增加 `option(SP_ENABLE_DROGON_WEB ... OFF)`；`web/CMakeLists.txt` 在 `ON` 且 Linux 时 `find_package(Drogon CONFIG REQUIRED)` 并复用公共 `SharePanel/Web/DrogonQtBridge.h`。
  - `WebServer::dispatch()` 覆盖旧 HTTP 路由；`pushToClients()` 同时向旧 QWebSocket 与 Drogon WS 广播；`startDrogonUpgrade()` 注册 `--drogon-web-port` / `--drogon-web-host` 并行端口。
- `SHarePanelFileServer`：
  - `fileserver.pro` 支持 `SP_ENABLE_DROGON_WEB=1`（默认 0），引入 `/usr/include/drogon`、`/usr/include/trantor`、`/usr/include/jsoncpp` 与公共桥接头。
  - `httpserver.cpp` 新增 `HttpResponseSink` / `SocketSink` / `BufferSink`，抽出 `HttpServer::dispatch()`；旧 `handleConnection()` 解析头与请求体后交给 `dispatch()`，行为不变；Drogon 路径用内存缓冲承接完整 HTTP 响应（含 `Content-Type`、`Content-Disposition` 与二进制 body）。
  - `clioptions.h/.cpp` 增加 `--drogon-web-port` / `--drogon-web-host`（默认 0 关闭）；`main.cpp` 启动 Drogon 并行端口。
- 守护进程配置 `sharepanel-supervisor.json`：`show-server` 增加 `--drogon-web-port 19637`，`file-server` 增加 `--drogon-web-port 19638`。

## 3. 测试与回归结果（192.168.1.13）

| 测试 | 结果 | 关键结论 |
|---|---|---|
| `tests/e2e/drogon_p4_e2e.py`（DP-18～DP-22） | **5/5 PASS** | 表演服务器 9 条 HTTP 路径 + WS 首帧/ping/pong 双栈一致；文件服务器 11 条 HTTP/API 路径与上传/下载 4 组二进制一致；8/8 Drogon 实例并行无锁、100/100 并发、`--drogon-web-port 0` 隔离实例回退通过 |
| `tests/e2e/server_full_regression.py` | **43 PASS / 0 FAIL / 3 N/A** | 全模块回归零失败，CM-06/CM-07 表演与文件服务器状态正常 |
| `tests/e2e/drogon_p1_e2e.py` | **10/10 PASS** | P1 双栈与回退不受影响 |
| `tests/e2e/drogon_p2_e2e.py` | **5/5 PASS** | P2 三类分组服务器 HTTP/WS 双栈不受影响 |
| `tests/e2e/drogon_p3_e2e.py` | **5/5 PASS** | P3 接入与音视频双栈不受影响 |
| `tests/e2e/software_watchdog_e2e.py` | **3/3 PASS** | 7/7 看门狗启用，自检退出码 70 |

编译验证：`SP_ENABLE_DROGON_WEB=ON` 与 `OFF` 两套配置在 192.168.1.13 均 0 error（FileServer `OFF` 模式执行 `make clean && make` 全量重编验证）。

## 4. 降级回退

- 在 `sharepanel-supervisor.json` 中删除 `show-server` / `file-server` 的 `--drogon-web-port`（或设为 `0`）并重载守护进程，即回到旧 Qt Web / 原生 socket Web；P1～P3 各服务器可独立回退。
- CMake / qmake 关闭 `SP_ENABLE_DROGON_WEB` 可在无 Drogon 的 Windows / RK3576 / Android 环境按原实现构建。

## 5. 结论

P4 完成：表演服务器与文件服务器已通过 Drogon 并行 Web 栈提供 HTTP/WS 能力，旧接口、数据面与降级开关全部保留；8 个 Drogon 实例并行、全量回归零失败。至此 P0～P4 全部交付。
