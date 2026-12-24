# Drogon Web 升级版 P0 桥接与 P1 试点测试结果

- 目标主机：`192.168.1.13`（仅在该机编译与测试）
- Drogon 版本：Ubuntu 官方源 `1.8.7`（`postgresql: yes (pipeline mode: yes)`，1.9.12 源码版已备份至 `/opt/drogon-1.9.12-backup`）
- 升级原则：**保持原方法旧接口同时可跑、可随时降级回退**
- 对应评估方案：`docs/DROGON_WEB_MIGRATION_ASSESSMENT.md`

## 1. 升级范围与并行端口

| 服务器 | 旧 Qt Web（主端口，原接口不变） | Drogon Web（升级并行端口） | 说明 |
|---|---:|---:|---|
| 守护进程 | `19620` | `19631` | 新旧两套 Web 共用 `WebConsole::dispatch()` |
| 日志服务器 | `19630` | `19632` | 新旧两套 Web 共用 `LogServer::handleApi()` |

两套 Web **同进程**运行，符合「每个服务器必须有独立监听接口与 Web 接口、Web 与服务器同进程」规则。Drogon 默认关闭（`SP_ENABLE_DROGON_WEB=OFF`、`--drogon-web-port 0`），去掉该参数即完全回退旧 Web。

## 2. P0 公共桥接

新增 `include/SharePanel/Web/DrogonQtBridge.h`（header-only，同步至 `SHarePanelServer`、`SHarePanelLogServer`、`SHarePanelSupervisor`）：

- `WebRequest` / `WebResponse` / `WebHandler` 纯值 DTO，两侧只交换数据，不跨线程传递 Qt 对象。
- Drogon/trantor IO 线程运行 `drogon::app().run()`；请求经 `QMetaObject::invokeMethod(..., Qt::QueuedConnection)` 派发到 Qt 主线程执行旧业务 handler，`std::promise/future` 等待结果，超时 5s 返回 503。
- 复用私网白名单 `isAllowedPrivatePeer()`（loopback、RFC1918、`::ffff:` IPv4-mapped IPv6）；`Cache-Control: no-store`。
- `request.query` 补回前导 `?`，与旧 `QUrl(path + query)` 行为完全一致。
- `app.disableSigtermHandling()` + 空 `setTermSignalHandler/setIntSignalHandler`，保留 Qt 自管道信号链，确保 SIGTERM 优雅退出。
- Linux 下 `app.enableReusePort(true)`：绕过 Drogon 1.8.7 `ListenerManager::createListeners` 对 `/tmp/drogon.lock` 的全局独占 `flock`，使同机多个 SharePanel 服务器能同时启用各自的 Drogon Web 端口，无需重编 Drogon。
- `start()` / `shutdownAll()` / `instance()` 静态生命周期管理，`aboutToQuit` 统一回收。

CMake 开关（两个试点工程）：

```cmake
option(SP_ENABLE_DROGON_WEB "Enable optional Drogon upgrade Web stack" OFF)
if(SP_ENABLE_DROGON_WEB)
    find_package(Drogon CONFIG REQUIRED)
    target_compile_definitions(<target> PRIVATE SHAREPANEL_ENABLE_DROGON_WEB=1)
    target_link_libraries(<target> PRIVATE Drogon::Drogon)
endif()
```

命令行与环境变量：`--drogon-web-port`（默认 0）、`--drogon-web-host`（默认 `0.0.0.0`），支持 `SHAREPANEL_DROGON_WEB_PORT/HOST`。

## 3. P1 试点改造与顺带修复

- `SHarePanelLogServer/src/main.cpp`：抽出 `handleApi()`、`ingestJson()`，旧 `onReadyRead()` 与 Drogon handler 共用。
- `SHarePanelSupervisor/src/webconsole.h/.cpp`：抽出 `dispatch()`，`handleRequest()` 保持原签名与行为；`/api/logs` 仍为 404。
- `SHarePanelSupervisor/src/processsupervisor.cpp`：`launch()` 增加 `process_.state() != QProcess::NotRunning` 守卫，修复对已运行进程重复 `start` 导致状态误置 `starting` 的既有隐患。
- `tests/e2e/server_full_regression.py`：CM-11 的服务器来源覆盖改为按当天全量日志统计，避免最近 500 条被高频服务器占满导致误判。

## 4. 编译与降级回退验证

| 工程 | Drogon ON | Drogon OFF（回退构建） |
|---|---|---|
| `SHarePanelLogServer` | 0 error | 0 error |
| `SHarePanelSupervisor` | 0 error | 0 error |

生产回退操作：删除 systemd `ExecStart` 的 `--drogon-web-port 19631` 与配置中 `log-server` 的 `--drogon-web-port 19632` 后 `systemctl restart sharepanel-supervisor.service`，旧接口 `19620` / `19630` 与全部业务保持不变。

## 5. 端到端测试结果（192.168.1.13）

| 测试 | 结果 | 关键结论 |
|---|---|---|
| `tests/e2e/drogon_p1_e2e.py`（DP-01～DP-07） | **10/10 PASS** | 两个 Drogon 实例与生产 19631 同时运行；新旧 HTML/displayName 与只读 API 逐路径一致；Drogon 写入统一日志后旧 Web/新 Web/磁盘一致；Drogon 控制进程在旧 Web 可见；100 并发 100/100；回退与 SIGTERM 正常 |
| `tests/e2e/server_full_regression.py` | **43 PASS / 0 FAIL / 3 N/A** | 全模块回归无回退 |
| `tests/e2e/software_watchdog_e2e.py` | **3/3 PASS** | 7/7 看门狗启用，自检退出码 70 |
| `tests/e2e/access_clients_e2e.py` | **10/10 PASS** | 首页免登录与 `/super/` 登录次序不变 |
| `tests/e2e/group_client_management_e2e.py` | **11/11 PASS** | 分组客户端管理与 `/api/logs` 404 不变 |

生产实时状态：守护进程 `19620` / `19631` 与日志服务器 `19630` / `19632` 四端口均监听；守护进程 `/api/logs` 在两套 Web 均 404；日志服务器 `/api/logs` 在两套 Web 均返回 `unified-log-v1`；托管 7/7 `running` / `healthy`。

## 6. 结论与后续

P0 桥接与 P1 试点完成并可作为「升级版本」交付：旧接口与旧方法保持可用，Drogon 并行 Web 独立可关闭，全量回归零失败。后续按评估方案进入 P2（三类分组服务器）前，先补齐 WS 广播桥接与流式响应压测。
