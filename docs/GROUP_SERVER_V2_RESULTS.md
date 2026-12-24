# 分组服务器 v2 进程内多线程多分组升级验证记录

工程：`D:/CodeBudd/SHarePanelGroupServer`（v2.0.0，分组服务器身份）。

> 拓扑口径：上层服务器下有三类不同类型的分组服务器，互相独立、不能合并——
> 网关管理平台（分组服务器）、分组服务器（`SHarePanelGroupServer`）、音视频管理平台（分组服务器）。
> 三者共享同一基类 `SharePanel::GroupServerBase`，仅身份与业务实现不同。本记录只针对其中的 `SHarePanelGroupServer`。
>
> 客户端集合口径：本工程只承载**排除网关客户端与音视频播放客户端以外的其他客户端**；
> 网关客户端归属网关管理平台，主播/分播归属音视频管理平台，网关域不显示在本工程下。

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
| GS-06 | 分组服务器进程内多分组部署 | **PASS** | 同属「分组服务器」身份的多个分组由 `sharepanel-group-server.service` 以 `--config /home/xong/SHarePanelGroupServer/config/group-server.json --ui` 单进程承载；生产配置当前仅保留 1003，网关管理平台与音视频管理平台两类分组服务器仍独立运行、未合并 |
| GS-07 | 全模块回归 | **PASS** | `docs/SERVER_REGRESSION_RESULTS_GS_V2.md`，42/42 PASS（CM-04 改为检查 1001/1002 基线绑定为子集） |
| GS-08 | 公共基类与三类身份隔离 | **PASS** | `19612/api/state` `identity=group`、`19610` 心跳 `identity=av-management`、`sharepanel-intermediate` 启动日志 `identity=gateway-management`；1001→19601（网关管理平台）、1003→19621（分组服务器）、1002→19604（音视频管理平台） |
| GS-09 | 基类改造后全量回归 | **PASS** | Windows/Linux CTest 15/15、音视频 E2E 24/24、Linux 多房间 E2E 7/7、生产 42/42，见 `docs/SERVER_REGRESSION_RESULTS_BASE_REFACTOR.md` |
| GS-10 | 其他客户端集合与去网关域 | **PASS** | 1003 重定义为 `OtherClients / 其他客户端域`（`program_type_id=2003` 其他客户端）；`group-gs-mgmt / group-client` 鉴权分发到 `19621` + `group-gs-token`，`join ok=true`；跨身份令牌 `gateway-gs-token` 被拒；`19612/` 标题含「其他客户端域」且不含「网关域」；生产 42/42 PASS，见 `docs/GROUP_SERVER_CLIENT_SCOPE_RESULTS.md` |

## 4. 生产运行方式

```bash
# 配置文件
/home/xong/SHarePanelGroupServer/config/group-server.json
# systemd 单元
/etc/systemd/system/sharepanel-group-server.service
# Web 管理页（局域网）
http://192.168.1.13:19612/    # WebSocket 19613
```

> 生产按三类身份严格隔离：`1001`「网关域」由网关管理平台内嵌分组服务器（`sharepanel-intermediate.service`，管理端提升）承载，接入 `192.168.1.13:19601`；
> `1002`「播放域」由音视频管理平台（`sharepanel-player-group-server.service`）承载，接入 `192.168.1.13:19604`；
> `1003`「其他客户端域」由本类型分组服务器（`sharepanel-group-server.service`）承载，接入 `192.168.1.13:19621`，
> 仅承载排除网关客户端、音视频播放客户端以外的其他客户端（`program_type_id=2003` 其他客户端）。
> 如需在 RK3576 上另起本类型分组服务器实例，可使用 `/root/rk3576-build/SHarePanelGroupServer/build-arm64/sharepanel-group-server --config <json>`。

## 5. 三类分组服务器公共基类（`SharePanel::GroupServerBase`）

| 基类 | 位置 | 职责 |
|---|---|---|
| `GroupServerIdentity` | `SharePanelServer/include/SharePanel/GroupServerBase/GroupServerIdentity.h` | 三类身份枚举 `GatewayManagement / Group / AvManagement` 与名称/显示名 |
| `GroupServerUnit` | `GroupServerUnit.h` | 单分组/房间单元公共状态：身份、group ID、ready、error、启动时间、统计与 `status()` |
| `GroupServerRegistryBase` | `GroupServerRegistryBase.h` | 分组注册表公共视图：身份、限额、就绪数、`statuses()`、`summary()` |
| `GroupServerLogBase` | `GroupServerLogBase.h` | 按身份隔离的 1000 条进程内环形日志，Web 与桌面 UI 共享 |
| `GroupServerWebBase` | `GroupServerWebBase.h` | HTTP + WebSocket 公共传输：私网白名单（含 IPv4-mapped IPv6）、请求体限额、响应封装、1 秒 `monitor.tick` 广播 |

三类身份的继承与使用关系：

- 网关管理平台：`SHarePanelServer/apps/sharepanel-intermediate/main.cpp` 的 `GatewayManagementGroupUnit : GroupServerUnit`，身份 `gateway-management`。
- 分组服务器：`SHarePanelGroupServer` 的 `GroupWorker : GroupServerUnit`、`GroupServerRegistry : GroupServerRegistryBase`、`GroupManagementLog : GroupServerLogBase`、`GroupManagementWeb : GroupServerWebBase`，身份 `group`。
- 音视频管理平台：`SHarePanelPlayerGroupServer` 的 `RoomManager : GroupServerUnit`、`RoomManagerRegistry : GroupServerRegistryBase`、`ManagementLog : GroupServerLogBase`、`MonitorWeb : GroupServerWebBase`，身份 `av-management`。

CMake 以 `INTERFACE` 目标 `SharePanel::GroupServerBase` 随 `SharePanelServer` SDK 一起安装导出，不增加二进制链接负担。
