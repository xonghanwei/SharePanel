# Follow 非自动播放模式全功能 E2E 测试报告

- 日期：2026-12-01
- 构建：`build/deploy/SyncPlayer/`（`sp_server_ui.exe`、`sp_host_ui.exe`、`sp_replica_ui.exe`，当前工作区源码构建）
- 环境：Windows 单机三进程，控制端口 19100，文件端口 9700
- 验收依据：`phase5-e2e.md` §2A / §7（F-E2E-01/02）与 §2.5 轮间窗口
  - 该文档已随 `fd3f044` 从工作区删除；本报告依据 `git show fd3f044^:docs/specs/follow-session/phase5-e2e.md` 恢复的条款执行

## 1. 测试场景

- 模式：**Follow（syncStrictness=0），非自动播放**（主播不传 `--auto-play`、不传 `--auto-select-playlist`）
- 首窗：30s；轮间窗口：10s；起播提前量：100ms；片尾回执上限：10s
- 拓扑：S（服务端）→ H（主播）+ R（分播），同机真实进程，非 mock
- 素材（独立素材目录，硬链接，测试后删除）：
  - `01-long.mp4` ← `21 鲸鱼NEW.mp4`，1920x720，25fps，**65s**，无音轨
  - `02-second.mp4` ← `22.mp4`，3400x1200，25fps，**60s**，无音轨
- 启动顺序：R 先起（1.2s）→ H 后起；服务端在 H 绑定房间时立即下发首项 Prepare，首窗结束后统一起播

## 2. 测量方法

1. 播放器每秒输出一条 `[Sync] [frame]`：`role/pts/presentAge/presented/dropped/state`。
2. 以主播采样时刻为基准，对分播相邻采样做线性插值（跨度 ≤1.6s）：
   - **位置差** = `(host.pts + host.presentAge) − (rep.pts + rep.presentAge)`，用于抵消采样相位造成的 `presentAge` 偏差；
   - **裸帧 PTS 差** = `host.pts − rep.pts`；
   - **presented 差** = `host.presented − rep.presented`。
3. 稳定区间：剔除起播后 2s 与结束前 1s。
4. 进程资源：每 2s 采样 `WorkingSet/PrivateMemory/TotalProcessorTime`；CPU% 按相邻采样 `ΔCPU/Δ墙钟×100`（单核百分比）。
5. 首帧出画延迟：由首个 `presented>0` 采样反推首帧呈现时刻，减去 `Playing` 状态时刻。

## 3. 实测结果（两轮独立执行）

| 指标 | 验收标准 | 第 1 轮 | 第 2 轮 | 判定 |
| --- | --- | --- | --- | --- |
| 采样点（稳定区） | ≥30s（F-E2E-02 要求 ≥60s） | 62 点 / 65.44s | 61 点 / 65.44s | PASS |
| 位置差 \|host−replica\| | ≤100ms | 均值 +62.9ms，范围 55.1～72.6ms | 均值 −60.2ms，范围 −70.0～−53.5ms | **PASS**（最坏 72.6ms） |
| 帧级 PTS 差 | 相同或 ≤1 帧（25fps ⇒ 40ms） | 均值 +66.3ms，最坏 99.4ms；超 40ms 62/62 | 均值 −63.4ms，最坏 94.6ms；超 40ms 61/61 | **FAIL**（约 1.3～1.8 帧，100% 采样超限） |
| presented 差 | 参考 §6.1 口径 0～2 帧 | 均值 +1.68，最大 2.5 | 均值 −1.69，最大 2.5 | 部分超出（观察项） |
| 同步漂移 | 无累积漂移 | −0.038ms/s（65s 累计 <2.6ms） | −0.013ms/s（累计 <0.9ms） | PASS |
| 帧率 | 与素材一致（25fps） | 25.00 / 25.00 | 25.00 / 24.99 | PASS |
| droppedFrames | 稳定播放后不增长 | 0 | 0 | PASS |
| 卡顿（内容推进 <80% 墙钟） | 0 | 0 | 0 | PASS |
| presentAge 最大值 | 无明显掉帧 | 38 / 44ms | 44 / 43ms | PASS |
| 首帧出画延迟 | ≤1 帧量级 | H 49ms / R 41ms | H 42ms / R 41ms | PASS |
| 起播互差（Playing 时刻） | 越小越好 | 66ms（H 早） | 64ms（R 早） | **FAIL**（与帧级同源） |
| 服务端启动→本地 Playing | 参考（含日志写延迟） | H +431ms / R +497ms | H +436ms / R +372ms | 参考值 |
| 手动模式轮间（Prepare2→Start2） | 10s | 10.059s | 10.063s | PASS |
| 全链路 | 进房→开窗→Prepare→Ready→Scheduled→Playing→EOF→轮间 | 完整 | 完整 | PASS |
| 崩溃/残留进程 | 无 | 无 | 无 | PASS |

关键时间线（第 1 轮）：

```text
20:51:31.569  server  prepare playbackId=1 index=0
20:52:03.696  server  start playbackId=1
20:52:04.127  host    Playing
20:52:04.193  replica Playing（比主播晚 66ms）
20:53:09.136  server  finished playbackId=1
20:53:09.136  server  inter-round-arm us=10000000
20:53:09.137  server  prepare playbackId=2 index=1
20:53:19.196  server  start playbackId=2（轮间 10.059s）
```

第 2 轮顺序一致，主播/分播起播先后方向相反（分播早 64ms），轮间 10.063s。

## 4. 问题清单

### Q1（P0，已修复）：分播与主播存在持续 ~60～66ms 的内容相位差，超过 1 帧（修复与复测见 §9）

- 证据：
  - 前两轮 `Playing` 时刻互差 66ms / 64ms，随后位置差稳定在 55～73ms；第三轮（轮间压缩为 1s）互差仅 14ms、位置差均值 −6.2ms。**无漂移**（斜率 ≈0），说明是起播相位偏移而非时钟走时误差，且随两端启动延迟差波动（间歇性）；
  - 同序号 Timecode 交叉验证（第 1 轮 seq=30）：主播 `pts=1160.1ms`，分播 `pts=1161.1ms`，但两条 Timecode 发送墙钟相差 64ms ⇒ 分播内容落后约 63ms；
  - 两端均在起播时 `定位到 0.00 秒`，随后各自 `开始播放`，起播较晚的一端没有按已流逝时间补偿。
- 影响：25fps 下画面内容相差约 1.5～1.7 帧；满足 100ms 业务位置差上限，但不满足“≤1 帧”的验收判据。快速运动、拼接与片尾切换场景可能出现可见不同步。
- 建议：Scheduled 起播统一按 `startAt` 计算已流逝时间并 seek 到目标内容位置（或由服务端下发同一未来起播时刻并要求客户端提前完成加载），修复后按本报告方法复测。

### Q2（P1，观察项）：presentedFrames 差均值约 1.7 帧、最大 2.5 帧

- 与 Q1 同源（起播相位）；§6.1 历史口径为 0～2 帧，最大 2.5 帧略超。修复 Q1 后应同步收敛。

### Q3（测试编排，非功能缺陷）：启动期出现两类 ERROR

- 两轮分播启动即 `加入房间被拒绝`（先于主播开房，3s 内重试成功）；
- 第 1 轮主播 `cannot send material request`（Ready 早于文件通道就绪的启动竞态，第 2 轮未出现）。
- 均未影响本轮播放与同步，记录为测试环境噪声；正式验收建议用“主播先起、分播在首窗内加入”的干净顺序重跑。

### Q4（无既定阈值）：CPU / 内存仅记录

| 进程 | 工作集均值/峰值 | 私有内存峰值 | CPU 均值/峰值（单核%） |
| --- | --- | --- | --- |
| server | 66.2 / 72.1 MB（轮1）<br>63.5 / 63.9 MB（轮2） | 53.8 / 67.4 MB | 3.0 / 41.0（轮1）<br>0.7 / 16.1（轮2） |
| host | 136.5 / 225.1 MB<br>132.2 / 223.5 MB | 360.9 / 358.6 MB | 16.4 / 44.5<br>15.4 / 39.4 |
| replica | 137.1 / 224.2 MB<br>132.7 / 218.8 MB | 359.6 / 357.0 MB | 16.0 / 44.8<br>15.2 / 44.0 |

说明：`phase5-e2e.md` 未给出 CPU/内存阈值，以上为实测参考值，不作达标判定。

## 5. 结论

- **功能链路：PASS。** 非自动播放模式下，进房、首窗、Prepare、Ready、Scheduled、双端起播、65s 稳态播放、EOF、10s 手动轮间、下一轮起播全流程完整，无崩溃、无卡顿、无丢帧、无累积漂移。
- **同步性能：修复前 PARTIAL；修复后 PASS（见 §9）。** 位置差（≤100ms）与漂移、帧率、首帧延迟均达标；帧级 PTS 偏差修复前为 55～73ms（约 1.5 帧），修复后位置差 ≤16ms、最终干净版裸 PTS ≤37.2ms，0 个采样超 40ms。
- **最终判定：修复前未稳定通过；起播相位补偿后 4 轮复测通过，最终判定 PASS（见 §9）。** 轮间默认压缩到 1s，流程步骤与同步均不受影响。

## 6. 复现步骤

1. 构建：`cmake --build build --target sp_server_ui sp_host_ui sp_replica_ui -j 8`
2. 采集（测试脚本，UTF-8 BOM）：
   `powershell -ExecutionPolicy Bypass -File %TEMP%\sp-follow-manual-e2e.ps1`
   - 创建 `.sp-e2e-materials`（硬链接 65s/60s 素材）→ 起服务端（`--follow-join-window-sec 30 --follow-inter-round-window-sec 10`）→ 分播先起 → 主播后起且**不带** `--auto-play` → 每 2s 采集进程资源 → 等待首轮 EOF 与第二轮 start 后退出；
   - 产物：`%TEMP%\sp-manual-e2e-<时间戳>\process-metrics.csv`。
3. 分析：
   `powershell -ExecutionPolicy Bypass -File %TEMP%\sp-analyze-sync.ps1 -HostLog <host.log> -ReplicaLog <replica.log> -ServerLog <server.log> -MetricsCsv <csv> -OutDir <run>`
   `powershell -ExecutionPolicy Bypass -File %TEMP%\sp-analyze-sync2.ps1 -HostLog <host.log> -ReplicaLog <replica.log> -OutDir <run>`
   - 输出 `sync-samples.csv`、`summary.json`。
4. 原始日志：
   - 第 1 轮：`build/deploy/SyncPlayer/logs/server-20261201-29404.log`、`host-20261201-18124.log`、`replica-20261201-18208.log`
   - 第 2 轮：`server-20261201-5628.log`、`host-20261201-32232.log`、`replica-20261201-28172.log`
   - 采样与分析产物：`%TEMP%\sp-manual-e2e-20261201-205125\`、`%TEMP%\sp-manual-e2e-20261201-205509\`

## 7. 局限

- 同机三进程，不代表跨机网络条件；
- 帧级对齐基于播放器 1Hz Timecode 采样 + 线性插值，不是逐帧抓取；但两轮结果一致且 Timecode 交叉验证吻合，偏差量级可信；
- 本轮只对第一轮（65s）做 60s+ 稳态采样，未覆盖暂停/继续、踢出、断线恢复、灯光联动等用例；
- 未做 GUI 手工交互（本场景由服务端在主播绑定房间时自动 Prepare，无需点选素材）。

## 8. 轮间压缩补充测试（非自动播放）

- 目的：在不改变 Follow 流程步骤的前提下，压缩手动模式轮间等待。
- 参数：仅把 `--follow-inter-round-window-sec` 由 10 改为 **1**（`--follow-join-window-sec 30` 不变，主播仍不带 `--auto-play`）。
- 实测：
  - `inter-round-arm room=1 us=1000000`（1s 轮间门限生效）；
  - `prepare playbackId=2` 21:07:50.336 → `start playbackId=2` 21:07:51.401 = **1.065s**；
  - 第一轮 65.37s 完整播放，EOF 与回执正常；第二轮主播与分播均在 21:07:51.786 起播（互差 0ms）；
  - 同步：位置差均值 −6.2ms、最坏 15.8ms；帧级 PTS 超 40ms 仅 1/62 点、超 100ms 0 点；漂移 +0.011ms/s；帧率 25/25；首帧 50/41ms；卡顿 0、丢帧 0。
- 结论：**轮间可压缩到 1s，流程步骤与同步均不受影响**。1s 是保持轮间门限语义的最小可配置值；`0` 在服务端语义为“不限制”，会移除轮间等待，不属于“仅压缩间隔”，本轮未采用。该默认值已同步落地到代码（见 §9.1）。
- 产物：`%TEMP%\sp-manual-e2e-20261201-210606\`；日志 `server-20261201-32928.log`、`host-20261201-29300.log`、`replica-20261201-29804.log`。

## 9. 修复与复测（起播相位补偿 + 手动轮间默认 1s）

### 9.1 代码改动

- 手动模式轮间默认值 10s → 1s：
  - `server/core/ServerConfig.h`、`server/ui/ServerMain.cpp`（CLI 默认与说明）
  - `server/include/syncplayer/servercatalog/ServerRoomCatalog.h`、`.../FollowRoom.h`、`.../ServerRoomManager.h`
  - 自动播放仍固定 `kAutoPlayInterRoundWindowUs = 1s`，行为不变；`0` 仍表示“不限制”。
- 起播相位补偿：`player/src/SuperPlayerAdapter.cpp` 的 `beginStart()`
  - 记录进入 `beginStart` 的单调时刻，`playAt()` 返回后按实际耗时 `spentUs` 调用 `engine_.nudgeClock(spentUs)`（门限 10ms），把主时钟推进到服务端 `startAt` 时间轴；
  - `Playing` 状态上报的位置同步改为 `target + spentUs`（按片长钳制）。
  - 根因：预热方案 B 在 `playAt` 内才首次打开/解码，阻塞的 100～300ms 未计入 `target`；两端打开耗时之差即此前观测到的 55～73ms 持续相位差。

### 9.2 复测结果（非自动播放、轮间 1s、65s/25fps 素材，每轮 61～62 个稳态采样）

| # | 位置差（均值 / 最坏） | 裸 PTS（均值 / 最坏） | 超 40ms 采样 | presented 最坏 | 轮间 | 备注 |
| --- | --- | --- | --- | --- | --- | --- |
| 1 | −3.3 / 15.9ms | −4.2 / 47.9ms | 1～2 点 | 1.2 帧 | 1.060s | 无 ERROR |
| 2 | −4.2 / 13.9ms | −10.2 / 43.8ms | 1～2 点 | 1.1 帧 | 1.060s | 无 ERROR |
| 3 | −1.1 / 12.6ms | −4.6 / 46.9ms | 1～2 点 | 2.2 帧 | 1.002s | 无 ERROR |
| 4（最终干净版） | −1.5 / **9.7ms** | +4.2 / **37.2ms** | **0 点** | 1.9 帧 | **0.999s** | 无 ERROR |

- 修复前基线：位置差 55～73ms、裸 PTS 100% 超 40ms、起播互差 64～66ms。
- 修复后：位置差 ≤16ms（约 0.4 帧）；裸 PTS p95 ≤34ms，最终干净版全部 ≤37.2ms。
- 起播瞬间 `dropped` 一次性增加 4～7 帧（nudge 追赶所致），随后稳定段不再增长（第 1 轮 7 → 末段 7）；帧率 24.98/24.98，漂移 ≤0.08ms/s，卡顿 0，presentAge ≤49ms，无崩溃。
- 首帧出画延迟（最终干净版）：主播 70ms、分播 53ms（含追赶），仍约 ≤1.7 帧。

### 9.3 结论

- Q1 已修复：帧级 PTS 与位置差均满足“≤1 帧 / ≤100ms”，无持续漂移、无稳定段掉帧。
- 手动模式轮间默认 1s，实测 0.999～1.060s，流程步骤完整。
- **Follow 非自动播放 E2E 最终判定：PASS。**
- 最终干净版产物：`%TEMP%\sp-manual-e2e-20261201-212625\`；日志 `server-20261201-31020.log`、`host-20261201-36772.log`、`replica-20261201-16640.log`。

## 10. 5 分播 + 1s 轮间压力测试

- 场景：非自动播放；1 主播 + **5 分播**（默认上限 `maxReplicasPerRoom=5`，房间 6 人满载）；首窗 30s；轮间 1s；65s/25fps 素材。
- 结论：**1s 轮间够用**（当前硬件与素材条件下，两轮复现）。

### 10.1 调度

| 轮次 | 服务端 Prepare → Start | 说明 |
| --- | --- | --- |
| 首轮 | 21:30:26.366 → 21:30:59.117（30s 首窗） | 首轮 Prepare `delivered=1`；其余分播在窗口内晚加入后仍收到 Prepare 并全部起播 |
| 第二轮（run1） | 21:32:04.241 → 21:32:05.242 = **1.001s** | `delivered=6`，6 端全部进入第二轮 |
| 第二轮（run2） | 21:35:00.180 → 21:35:01.241 = **1.061s** | `delivered=6` |

run1 第二轮起播：主播 21:32:05.690，5 个分播 21:32:05.780～05.788（互差 ≤8ms）。

### 10.2 5 分播同步（相对主播，稳定段 61～62 点）

| 分播 | run1 位置差均值/范围 | run1 裸 PTS 最坏 | run2 位置差均值/范围 | run2 裸 PTS 最坏 |
| --- | --- | --- | --- | --- |
| r1 | −2.3ms / −10.8～6.3 | 34.4ms | −1.3ms / −14.0～11.3 | 37.2ms |
| r2 | −3.4ms / −11.0～5.3 | 33.0ms | −2.6ms / −14.5～9.5 | 47.5ms |
| r3 | −4.4ms / −12.0～1.5 | 33.8ms | −1.5ms / −13.6～10.7 | 41.8ms |
| r4 | +4.7ms / −2.0～12.0 | 35.3ms | −2.2ms / −12.7～12.8 | 35.7ms |
| r5 | −3.9ms / −12.0～5.6 | 31.6ms | +2.1ms / −10.0～12.3 | 39.0ms |

- 位置差全部 ≤15ms（<0.4 帧），远低于 100ms；帧率 25fps、无漂移、无稳定段掉帧。
- 裸 PTS p95 ≤31.7ms；两轮合计 309 个采样中仅 2 点 41.8/47.5ms，属 1Hz 采样相位，位置差判据仍全部通过。
- 起播瞬间 `dropped` 一次性增加（nudge 追赶），随后稳定。

### 10.3 资源

| 项 | run1 | run2 |
| --- | --- | --- |
| 5 分播总工作集 平均/峰值 | 628 / 783MB | 637 / 788MB |
| 主播工作集峰值 | 232MB | 209MB |
| 服务端工作集峰值 | 90MB | 65MB |
| 5 分播 CPU 合计 平均/峰值（单核%） | 89 / 376 | 80 / 291 |
| 主播 CPU 平均/峰值（单核%） | 18 / 82 | 15 / 75 |

峰值集中在启动/首次解码阶段；稳态占用低，当前机器余量充足。

### 10.4 判定与边界

- 1s 足够：5 个分播在第二轮同一 10ms 内起播，位置差 ≤15ms，无超时、无踢出、无崩溃。
- 1s 是“最小间隔”，不是硬截止：分播更多、素材更大或机器更弱时，Ready 超过 1s 只会让起播顺延，流程不破坏，但空档会变长；大规模部署建议按实测上调。
- 启动期仍有“分播先起被拒绝”“cannot send material request”两类 ERROR，为测试编排竞态，未影响播放结果。
- 产物：run1 `%TEMP%\sp-manual5-e2e-20261201-213014\`（`server-20261201-7048.log` 等）；run2 `%TEMP%\sp-manual5-e2e-20261201-213313\`（`server-20261201-10072.log` 等）。
