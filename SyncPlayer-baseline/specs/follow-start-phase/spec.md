# Spec：Follow 轮次启动“相位差”定位与验证口径修正

## 1. 结论先行

`e2e-rk3576/RK3576-renderer-record-20261202.md` §4 记录的“轮间启动 0.5–0.8 s 整轮相位差（分播领先）”
**不是播放相位差，而是 Windows（服务端+主播）与 RK3576 分播的 OS 系统时钟偏差**。

按服务端 `startAtHostMonoUs` 计划时间轴换算后，主播与分播的媒体位置在每一轮都对齐在 10–20 ms 内（≤1 帧），
与“13/13 画面签名一致、PTS 误差 ≤33 ms”的既有证据完全自洽。

因此本阶段**不改播放器代码**，只修正测试编排与验证口径，避免后续所有跨机对比被时钟偏差误导。

## 2. 证据

### 2.1 服务端计划时间轴（同一次 4K 运行）

日志：`build/deploy/SyncPlayer/logs/server-20261202-26232.log`

| 轮次 | prepare（服务端） | host Ready | start 广播 | startAt（= now + 100 ms） |
|---|---|---|---|---|
| 2 | 10:02:58.843 | 10:02:59.195 | 10:03:00.219 | 10:03:00.319 |
| 3 | 10:03:12.220 | 10:03:12.594 | 10:03:13.594 | 10:03:13.694 |
| 4 | 10:03:25.659 | 10:03:25.953 | 10:03:26.970 | 10:03:27.070 |

相关代码：
- 起播门与广播：[ServerRoomCatalog.cpp](file:///d:/TraeCode/SyncPlayer-baseline/server/src/servercatalog/ServerRoomCatalog.cpp#L2001-L2053)
- `followStartLeadUs` 默认 100 ms：[ServerRoomCatalog.h](file:///d:/TraeCode/SyncPlayer-baseline/server/include/syncplayer/servercatalog/ServerRoomCatalog.h#L88)

### 2.2 主播实际起播（Windows 本地日志）

日志：`build/deploy/SyncPlayer/logs/host-20261202-20828.log`

| 轮次 | 开始播放 | 帧级纠偏 | 起播瞬间位置 | 按计划应有位置 |
|---|---|---|---|---|
| 2 | 10:03:00.680 | 358.7 ms | 359 ms | 00.680 − 00.319 = 361 ms |
| 3 | 10:03:14.067 | 365.2 ms | — | 373 ms |
| 4 | 10:03:27.400 | 329.2 ms | — | 330 ms |

主播端 `SuperPlayerAdapter::beginStart()` 在 `playAt()` 返回后按实际耗时 `nudgeClock(spentUs)`，
把内容位置推回 `startAt` 时间轴：
- [SuperPlayerAdapter.cpp](file:///d:/TraeCode/SyncPlayer-baseline/player/src/SuperPlayerAdapter.cpp#L105-L133)
- [SuperPlayerAdapter.cpp](file:///d:/TraeCode/SyncPlayer-baseline/player/src/SuperPlayerAdapter.cpp#L452-L500)
- 纠偏落点：[PlayerPlaybackCore.cpp](file:///d:/TraeCode/SyncPlayer-baseline/player/media/PlayerPlaybackCore.cpp#L332-L344)

结论：主播在**服务端时钟轴**上的内容位置 = `startAt + 实际流逝`，误差约 2–8 ms。

### 2.3 分播实际起播（RK3576 本地日志）

日志：`e2e-rk3576/run-mat-4k/device-replica.log`（第 2 轮，第 300–321 行）

- 10:02:59.893 开始播放，`帧级纠偏: 91.2 ms`，`位置 96 ms`
- 10:03:00.374 Timecode：`ptsUs=566667`；`[frame] pts=600ms`

若把设备本地时间记为 `T_dev`，服务端计划起播为 `startAt = 10:03:00.319`：
- 分播在 `T_dev = 59.893` 时内容位置 96 ms ⇒ 它认为的 `startAt` 是 `T_dev = 59.797`
- 即 `服务端时钟 = 设备时钟 + 0.522 s`

用同一偏移校验第 2 轮 Timecode：`60.374 + 0.522 = 60.896`，应有位置 `60.896 − 60.319 = 577 ms`，
实测 `566 ms`，误差 11 ms。
第 1/3/4 轮同样得到 0.512–0.518 s，偏移恒定。

### 2.4 跨机 OS 时钟直接测量

```
设备 date +%s%3N = 1796177752518   （SSH 建连耗时 ~1.7 s，时间点落在 WIN_T1 附近）
Windows WIN_T1   = 1796177753082
```

设备比 Windows 慢约 0.48 s，与 2.3 的 0.512–0.522 s 一致（SSH 建连抖动内）。

### 2.5 结论换算

| 对照口径 | 主播 | 分播 | 差 |
|---|---|---|---|
| 原始本地日志时间戳 | 10:03:00.680 | 10:02:59.893 | 787 ms（假象） |
| 服务端计划轴上的内容位置（T=10:03:01.0） | 0.679 s | 0.688 s | 9 ms（真实） |

## 3. 改动方案（不改播放器逻辑）

### 3.1 测试编排加“设备校时”

在仓库新增 `e2e-rk3576/scripts/sync_clock.ps1`：
1. 通过 `sp_run.py` 读取设备 `date +%s%3N` 与 `/proc/uptime`，与 Windows `[DateTimeOffset]::UtcNow` 对比，输出 `DEVICE_CLOCK_SKEW_MS`；
2. `|skew| > 100 ms` 时执行 `date -s @<epoch秒>`（保留毫秒可忽略，NTP 精度足够），写回 RTC（`hwclock -w`，失败不阻断）；
3. 再次采样并断言 `|skew| ≤ 100 ms`，否则 `throw`；
4. 由 `run_windows_scenario.ps1` 在拉起 server 前调用该脚本。

### 3.2 分析口径固定为“计划轴”

`analyze_v2.py` / `compare_sig.py`：
- 位置/同步判定只用 `[frame] ... presentAge`、`画面pts`、`startAt` 计划轴；
- 跨机日志时间戳仅用于事件排序，不用于计算相位差；
- 报告中同时打印两侧本地时钟偏差（若 >100 ms 标注“时钟未同步，时间戳列不可比”）。

### 3.3 文档修正

更新 `e2e-rk3576/RK3576-renderer-record-20261202.md` §4 最后一条：
把“0.5–0.8 s 整轮相位差”改为“测量时钟偏差 0.51 s；按计划轴对齐误差 ≤20 ms”，并注明校时脚本。

## 4. 验证

1. 设备执行校时后复跑 4K/90 s：
   - 主播与分播同轮“开始播放”本地时间戳差 ≤50 ms；
   - 同一 `T` 下两侧内容位置差 ≤33 ms；
   - 分播画面签名仍 13/13 命中主播端；
   - 分播 `dropped=0`、`presentAge ≤45 ms` 不回退。
2. 不加校时复跑一次作为对照：时间戳差回到 ~0.5 s，但计划轴判定仍 ≤33 ms，证明播放未回退。

## 5. 风险与边界

- `date -s` 需要 root；设备已 root（`/root/sp-rk3576` 工作副本）。
- 校时会改变设备日志时间戳，历史日志不可与新日志按时间戳混排。
- 本阶段不触碰 `FollowPlaybackSession`、`SuperPlayerAdapter`、`PlayerPlaybackCore` 的起播逻辑。
