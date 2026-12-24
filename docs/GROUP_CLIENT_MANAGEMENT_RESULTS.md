# 分组通讯转接服务器客户端信息卡片与重启 — 验证结果

日期：2026-12-24
环境：`192.168.1.13`（Ubuntu 22.04 / Qt 6.4.2），仅在该机编译与测试。

## 改动范围

| 工程 | 文件 | 说明 |
|---|---|---|
| `SHarePanelServer` | `include/SharePanel/Net/TcpControlChannel.h`、`src/net/TcpControlChannel.cpp` | `TcpServerChannel::disconnectClient(quint64 clientId)`：按连接 ID 关闭单个客户端，触发 `disconnectHandler` 清理会话 |
| `SHarePanelServer` | `include/SharePanel/Intermediate/IntermediateGroupProtocol.h`、`src/intermediate/IntermediateGroupProtocol.cpp` | `IntermediateMember` 增加 `connectedAtUs / lastSeenUs`，`IntermediateMemberRegistry::noteActivity()` 在每帧到达时刷新活跃时间 |
| `SHarePanelServer` | `include/SharePanel/SDK/SharePanelServerSdk.h`、`src/sdk/SharePanelServerIntermediate.cpp` | `IntermediateServerHandle::onlineMembers()` 返回 `IntermediateOnlineMember` 快照 |
| `SHarePanelGroupServer` | `src/control/GroupWorker.h/.cpp` | `clientsJson()` 线程安全快照、`restartClient(guid)` 下发单连接断开并写 `client.restart` 统一日志 |
| `SHarePanelGroupServer` | `src/control/GroupServerRegistry.h/.cpp` | 按 `groupId` 透传客户端列表与重启 |
| `SHarePanelGroupServer` | `src/control/GroupManagementWeb.cpp` | 新增 `GET /api/clients?groupId=`、`POST /api/client/restart`；右侧「日志查看」改为「客户端信息」卡片，保留分组信息卡片 |
| `SHarePanelGroupServer` | `apps/group-management-ui/main.cpp` | 桌面 UI 同步客户端信息表与「重启」按钮，标题统一为「分组通讯转接服务器管理平台」 |

## 重启机制说明

客户端重启采用**会话重启**：Web/UI 下发 `POST /api/client/restart` 后，分组通讯转接服务器按 GUID 找到其 TCP 连接并主动断开，
客户端内置 `GroupRecovery` 自动重连并重新执行 `group.join.req` / 鉴权，连接时间与连接 ID 随之刷新。
该方式不依赖客户端操作系统或额外进程管理通道，跨平台（Windows / Linux / RK3576 / Android）一致生效。

## 编译结果

- `SHarePanelServer/build-linux`：0 error / 0 warning，已 `cmake --install` 到 `/home/xong/.local`。
- `SHarePanelGroupServer/build-linux`：0 error / 0 warning（`sharepanel-group-server` + `group-management-ui`）。
- 通过守护进程 `POST /api/process/restart {"name":"packet-relay-server"}` 加载新二进制。

## E2E 结果（`tests/e2e/group_client_management_e2e.py`）

| 用例 | 测试项 | 结果 | 关键证据 |
|---|---|---|---|
| GC-01 | 客户端加入分组 | PASS | `group.join.resp ok=true roleName=终端` |
| GC-02 | 按分组显示客户端连接时间/在线状态/时长 | PASS | `connectedAt=2026-12-24 16:23:20, online=true, onlineSeconds=0, connectionId=5, canRestart=true` |
| GC-03 | Web 操作下发客户端重启指令 | PASS | `200 {'ok':true,'action':'client.restart','groupId':1003,'guid':'guid-group-client'}` |
| GC-04 | 重启使旧 TCP 连接断开 | PASS | `socket closed` |
| GC-05 | 重启后在线列表先清除离线会话 | PASS | `clients=[]` |
| GC-06 | 客户端自动重连成功 | PASS | `group.join.resp ok=true` |
| GC-07 | 重连后连接 ID 与连接时间刷新 | PASS | `connectionId 5→6`，`connectedAtUs` 递增 |
| GC-08 | 不存在的客户端重启返回 404 | PASS | `404 ok=false` |
| GC-09 | 缺少 guid 的重启请求返回 400 | PASS | `400 ok=false` |
| GC-10 | 分组服务器不提供 `/api/logs` | PASS | `404` |
| GC-11 | 页面保留分组详情卡片与客户端信息卡片且无日志面板 | PASS | 页面含「分组详情与运行状态」「客户端信息」「/api/client/restart」，不含「日志查看」 |

合计 **11/11 PASS**；桌面 UI 自检 `UI_READY host=127.0.0.1 port=19612 requests=6 groups=1`。

## 全量回归

| 测试 | 结果 |
|---|---|
| `server_full_regression.py` | 43 PASS / 0 FAIL / 3 N/A（46 项） |
| `supervisor_web_ui_e2e.py` | 12/12 PASS |
| `software_watchdog_e2e.py` | 3/3 PASS |
| `access_console_e2e.py` | PASS |
| `group_client_management_e2e.py` | 11/11 PASS |
