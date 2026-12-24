# 全服务器软件看门狗实施与验证结果

- 目标主机：`192.168.1.13`
- 执行时间：`2026-12-24`
- 范围：全部 7 台服务器、守护进程及其托管的播放器与桌面 UI 共 11 个生产进程

## 1. 改动概览

1. **公共组件 header-only 化**：`SharePanel/Runtime/ProcessWatchdog.h` 内联实现，新增 `serverName` / `object` 与超时时的 `unified-log-v1` `watchdog.timeout` ERROR 日志行；`src/runtime/ProcessWatchdog.cpp` 保留为兼容 TU。
2. **统一接入助手**：新增 `SharePanel/Runtime/SoftwareWatchdog.h`，提供 `addSoftwareWatchdogOptions()` 与 `startSoftwareWatchdog()` / `startSoftwareWatchdogFromEnv()`，统一 `--watchdog-timeout-ms`、`--watchdog-heartbeat-ms`、`--watchdog-dump`、`--watchdog-self-test-ms` 与同名环境变量。
3. **全进程接入**：接入服务器、网关管理服务器、音视频管理服务器、表演服务器、分组通讯转接服务器、文件服务器、日志服务器、守护进程、主播/分播播放器及各桌面 UI 均启用看门狗（默认 30000ms / 心跳 1000ms，退出码 70）。
4. **多线程保护**：分组通讯转接服务器每个分组线程另持独立 `ProcessWatchdog`（`object=group-<groupId>`），任一分组事件循环卡死同样触发进程退出。
5. **接入服务器 Web 去重**：移除 `/api/links`、`AccessConsoleMonitor` 链接表与桌面 UI 链接页签；各服务器 Web 地址统一由守护进程 Web 的 `webUrl` 列提供。

## 2. 验证结果

| 测试脚本 | 结果 | 关键证据 |
|---|---|---|
| `tests/e2e/software_watchdog_e2e.py` | **3/3 PASS** | WD-01：11 个托管进程均声明 `--watchdog-timeout-ms` 且生产日志含 `[watchdog] enabled` / `watchdog enabled timeoutMs=`；WD-02：日志服务器看门狗自检退出码 `70`，输出 `event=watchdog.timeout, type=ERROR, server=日志服务器` 与 `=== SharePanel watchdog ===` 线程诊断 |
| `tests/e2e/access_console_e2e.py` | **12/12 PASS** | AC-04：`/api/links` 返回 404、页面无嵌入链接面板，守护进程 Web 提供 8 个 `webUrl`；AC-05：`supervisorProcesses=11` |
| `tests/e2e/supervisor_web_ui_e2e.py` | **13/13 PASS** | SW-08 托盘 UI 启动时输出 `[watchdog] enabled server=守护进程任务托盘` |
| `tests/e2e/server_full_regression.py` | **46/46 PASS** | 新增 CM-12「全部托管服务器进程内嵌软件看门狗」通过；43 项原有用例全部保持通过 |

## 3. 生产状态

- 守护进程 `19620`：`11/11 running`，11 个进程 `controlChannel=registered`，10 个进程具备 `webUrl`。
- 看门狗触发后不依赖业务锁，直接写诊断并 `std::_Exit(70)`；守护进程重启策略（`Restart=always` / `maxRestarts=10`）与 systemd `KillMode=control-group` 负责拉起并清理子进程。
- `shutdown` 优雅退出通道与 `kill` 强杀兜底均保留不变，看门狗仅处理事件循环卡死、连退出指令都无法响应的场景。
