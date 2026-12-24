# 分组服务器 v2 进程内多线程多分组升级验证记录

工程：`D:/CodeBudd/SHarePanelGroupServer`（v2.0.0，分组服务器身份）。

> 拓扑口径：上层服务器下有三类不同类型的分组服务器，互相独立、不能合并——
> 网关管理平台（分组服务器）、分组服务器（`SHarePanelGroupServer`）、音视频管理平台（分组服务器）。
> 三者应共享同一基类（父类），仅身份与业务实现不同。本记录只针对其中的 `SHarePanelGroupServer`。

升级目标：**本分组服务器进程内部**按 JSON 配置运行多个分组（每分组一个线程 + `QEventLoop`），
Web 管理页必启，桌面 UI 通过 `--ui` 参数或 `ui.enabled=true` 启动，可与 Web 同时运行，全部配置集中在 JSON 文件。

## 1. 实现要点

- `src/config/GroupServerConfig.h/.cpp`：`defaults` + `groups[]` + `web` + `ui` + `watchdog` + `exchange`，
  校验 `groupId / clientPort / centerGuid / dispatchToken` 唯一性与 `maxGroups` 上限；无配置文件时回退 v1 CLI 单分组模式。
- `src/control/GroupWorker.h/.cpp`：每分组一个 `std::thread`，线程内调用 `startIntermediateServer()` 并运行 `QEventLoop`，
  每组独立 `IntermediateServerHandle` 与 `GroupSharedState`；停服时按「通知上层离线 → 断开成员 → 释放端口」优雅收尾；250ms 更新统计快照。
- `src/control/GroupServerRegistry.h/.cpp`：按配置顺序启动所有分组线程，逆序停止，汇总状态。
- `src/control/GroupManagementLog.h/.cpp`：1000 条进程内环形日志，Web 与 UI 共用。
- `src/control/GroupManagementWeb.h/.cpp`：HTTP + WebSocket 管理页（`/`、`/api/state`、`/api/groups`、`/api/config`、`/api/logs`、`/api/logs/clear`、`/ws/monitor`），
  本机/私网白名单（兼容 IPv4-mapped IPv6），每 1 秒广播 `monitor.tick`。
- `apps/group-management-ui/main.cpp`：Qt Widgets 桌面管理界面，与 Web 共用同一 API。

## 2. 构建记录

| 平台 | 命令 | 结果 |
|---|---|---|
| Windows (Qt 6.12 / MinGW 13.1) | `cmake -S . -B build-v2 ... && cmake --build build-v2 -j4` | `sharepanel-group-server.exe` + `group-management-ui.exe` 0 error |
| Linux 生产 (Ubuntu 24.04 / Qt6) | `cmake -S . -B build-linux -DCMAKE_PREFIX_PATH=/home/xong/.local -DSPGS_BUILD_UI=ON && cmake --build build-linux -j4 && cmake --install build-linux --prefix /home/xong/.local` | 0 error |
| RK3576 (Ubuntu 22.04 / Qt6 6.2.4) | `cmake -S . -B build-arm64 -DCMAKE_PREFIX_PATH=/root/rk3576-build/prefix -DSPGS_BUILD_UI=ON && cmake --build build-arm64 -j4` | `sharepanel-group-server` 2,401,944 B + `group-management-ui` 89,992 B，0 error |

## 3. 测试表

| 用例 | 测试项 | 结果 | 证据 |
|---|---|---|---|
| GS-01 | Windows 双分组配置烟测（1011/1012，端口 29631/29632，Web 29642/29643） | **PASS** | `/api/state` `groups=2, ready=2`；`/api/groups` 两组 `ready=true`；`/api/config` 密码 `***` |
| GS-02 | Web 页面与 API（生产 1001/1003） | **PASS** | `GET http://192.168.1.13:19612/` 200，注入 `WS_PORT=19613`，分组/详情/日志面板完整；`/api/state` `groups=2 ready=2 uiEnabled=true` |
| GS-03 | WebSocket 握手 | **PASS** | `101 Switching Protocols`（Windows 29643 与生产 19613） |
| GS-04 | 桌面 UI 与 Web 同时可用 | **PASS** | Windows `UI_READY host=127.0.0.1 port=29642 requests=9 groups=2`；生产 X11 `_NET_WM_PID=204640` 对应 `group-management-ui`，Web 200 不受影响 |
| GS-05 | 1001 / 1003 独立上联与成员加入 | **PASS** | `guid-smoke` → `192.168.1.13:19601` + `gateway-gs-token` + `join ok=true`；`guid-rk-gw-client` → `192.168.1.13:19621` + `rk-gateway-token` + `join ok=true`；上层 `peers` 两个管理端 `online=1` |
| GS-06 | 分组服务器进程内多分组部署 | **PASS** | 同属「分组服务器」身份的 1001 与 1003 由 `sharepanel-group-server.service` 以 `--config /home/xong/SHarePanelGroupServer/config/group-server.json --ui` 单进程承载；网关管理平台与音视频管理平台两类分组服务器仍独立运行、未合并 |
| GS-07 | 全模块回归 | **PASS** | `docs/SERVER_REGRESSION_RESULTS_GS_V2.md`，42/42 PASS（CM-04 改为检查 1001/1002 基线绑定为子集） |

## 4. 生产运行方式

```bash
# 配置文件
/home/xong/SHarePanelGroupServer/config/group-server.json
# systemd 单元
/etc/systemd/system/sharepanel-group-server.service
# Web 管理页（局域网）
http://192.168.1.13:19612/    # WebSocket 19613
```

> 1003 分组（同属「分组服务器」身份）已从 RK3576 迁移至 `192.168.1.13` 的本分组服务器进程，客户端接入地址 `192.168.1.13:19621`；
> 网关管理平台与音视频管理平台两类分组服务器仍各自独立部署。
> 如需在 RK3576 上另起本类型分组服务器实例，可使用 `/root/rk3576-build/SHarePanelGroupServer/build-arm64/sharepanel-group-server --config <json>`。
