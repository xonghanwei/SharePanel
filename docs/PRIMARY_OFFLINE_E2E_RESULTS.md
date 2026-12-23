# 主播下线策略实启验证结果

- 目标主机：`192.168.1.13`（播放器分组服务器 `19602/19604`，1002 播放域）
- 执行时间：`2026-12-23`
- 策略（用户决策）：**主播放器掉线 → 通知房间内所有分播「主播下线」→ 等待新主播上线；分播不自动提升为主播。**
- 用例定义：`docs/SERVER_REGRESSION_MATRIX.md` §5（PO-01~PO-05）
- 全模块回归基线：`docs/SERVER_REGRESSION_RESULTS_PRIMARY_WAIT.md`（42/42 PASS）

## 1. 单元测试

| 环境 | 命令 | 结果 |
|---|---|---|
| Windows 本机 | `ctest --test-dir build --output-on-failure` | **14/14 PASS**（含 `spgs_player_status_tests`） |
| `192.168.1.13` Linux | `ctest --test-dir build-linux --output-on-failure` | **14/14 PASS**，0 error / 0 warning |

## 2. 实启证据（PO-01~PO-04）

| 用例 | 测试项 | 结果 | 证据 |
|---|---|---|---|
| PO-01 | 周期状态上报与视图 | PASS | `player.status.query` 返回 `primaryGuid=guid-primary-player`、`primaryOnline=true`、`waitingNewPrimary=false`、`memberCount=3`、`members=[(guid-primary-player,true),(guid-replica-1,false),(guid-replica-2,false)]` |
| PO-02 | 主播下线通知分播 | PASS | 终止 `player-primary` 后组服日志 `[player-gs] group=1002 PRIMARY_OFFLINE guid=guid-primary-player policy=wait-for-new-primary`；两分播日志 `[player] PRIMARY_WAIT guid=guid-replica-1/2 waiting=1 primary= reason=status report timeout`；控制口收到 `player.alarm(PRIMARY_OFFLINE)` |
| PO-03 | 等待期间拒绝控制命令 | PASS | 控制口 `av.cmd.play` 返回 `{"kind":"group.command.ack","ok":false,"error":"primary offline, waiting for new primary","seq":0}`；状态视图 `waitingNewPrimary=true`、`primaryOnline=false`、`memberCount=2`、`alarms` 含 `PRIMARY_OFFLINE` |
| PO-04 | 新主播上线恢复 | PASS | 重启 `player-primary` 后组服日志 `[player-gs] group=1002 PRIMARY_ONLINE guid=guid-primary-player device-address=1002/guid-primary-player`；两分播 `PRIMARY_WAIT ... waiting=0 primary=guid-primary-player`；状态视图 `primaryOnline=true`、`waitingNewPrimary=false`、`memberCount=3`；控制口 `av.cmd.play` 返回 `ok=true`、`seq=8103` |
| PO-05 | 分播掉线不影响主播 | PASS | `player_status_tests::testReplicaOfflineDoesNotStopPrimary` 断言 `REPLICA_OFFLINE` 告警、`primaryOnline=true`、`waitingNewPrimary=false` |

## 3. 协议与实现要点

- 新增消息（均包在 `BusinessPayload(PayloadEncoding::Json)` 内，`schemaVersion=1`）：
  `player.status.report / resp / query / view`、`player.alarm`、`player.primary.offline`、`player.primary.online`。
- `player.primary.offline` 携带 `policy="wait-for-new-primary"`，由 `PlayerStatusMonitor` 在主播状态上报超时（默认 6s，可配 `--status-timeout-ms`）后边沿触发一次，向房间内广播；`player.primary.online` 在新主播上报 `primary=true` 时广播并更新 `deviceAddress=groupId/新主播guid`。
- 等待期间 `RoomManager::handleCommand()` 拒绝所有 `player.command`；播放器侧 `PlayerEndpoint::applyEvent()` 拒绝旧同步事件并回 `ok=false`，分播不自行提升。
- 状态查询接口：控制口行分隔 JSON `{"kind":"player.status.query","schemaVersion":1,"groupId":1002,"roomId":1,"guid":""}` → 返回 `player.status.view`。
