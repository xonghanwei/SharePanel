# 分播解码策略调整方案（Replica Decode Policy）

> 状态：方案待评审，未改代码。
> 关联问题：RK3576 作为主播时，PC 分播每个素材出现一次 0.2~0.6 s 的漂移纠正（跳帧），历史上更严重时表现为 5 s 冻屏后重开解码器。

## 1. 背景与现状

### 1.1 已完成的兜底（不在本方案范围）

- `sdk/src/synclock/SyncLockPlaybackSession.cpp` 的纠偏主路径：
  - `frame-nudge`：小偏差时平移主时钟追赶；
  - `frame-seek`：大偏差时精确 seek；
  - `frame-rescue`（本轮新增）：呈现帧 ≥1 s 不前进，或 nudge 后帧无前进时，按应播位置 seek；
  - 解码器“画面 5 s 未更新 → 重开解码器”自愈保留为最后兜底。
- 效果：5 s 冻屏已消除，残余单次纠偏误差 ≤250 ms。

### 1.2 残余问题证据

PC 分播日志（`build/deploy/SyncPlayer/logs/replica-2-*.log`）：

- 每个素材约出现一次 `frame-rescue`，误差 120~250 ms；
- 卡顿瞬间的呈现诊断显示 `队列=0 队首pts=-1.00`，即解码管线没有可供呈现的帧；
- 同一时刻 UI 线程正常（`[Ui] 播放界面状态：播放` 每 50 ms 输出），排除主线程阻塞；
- 解码为 D3D11VA 硬解（`已启用 D3D11VA 硬件解码（1920x1080）`）；
- 平板（MediaCodec）与 RK 主播端无此问题。

### 1.3 根因假设（按优先级）

- H1：Windows D3D11VA 硬解偶发 ~0.2 s 供帧中断（解码线程无输出、队列空），是主要来源。
- H2：解码预读深度不足（`m_maxQueue=8`，实际运行时队列常驻 0~2 帧），短时解码抖动无法被缓冲吸收。
- H3：纠偏与解码相互放大：nudge 把时钟推快 → 队列更空 → 呈现饥饿 → rescue 跳帧。

注：`player/media/ffmpegdecoder.cpp:268` 注释记录 1080p 软解实测仅约 22 fps（低于 25 fps），因此“全局改软解”不能直接作为默认方案，需先实测。

## 2. 目标与非目标

### 目标

- PC 分播在 RK 主播场景下：单素材漂移纠正次数 ≤0（允许无感的一次性对齐）；
- 呈现帧误差稳定在 ±半帧（±20 ms）内，`presentAge` 不出现 >200 ms 的尖峰；
- 不降低主播端（PC/RK）解码质量与起播速度；
- 不引入新的 seek 风暴或解码重建风暴。

### 非目标

- 不改服务端调度、房间逻辑、时间码协议；
- 不改平板/Android 解码路径（除非方案验证证明同样受益）；
- 不做画质增强（如超分、色彩管理）。

## 3. 候选方案

### 方案 A：分播可配置解码后端（hw / sw / auto）

- 新增播放器参数 `--video-decode=hw|sw|auto`（默认 `auto` 保持现状），分播可强制软解做 A/B。
- 改动点：
  - `player/src/main.cpp`：新增 `QCommandLineOption`，透传到播放器配置；
  - `player/include/syncplayer/player/PlayerEngine.h` 或配置结构：新增解码后端字段；
  - `player/media/ffmpegdecoder.cpp:270`：`wantHardware = !m_deviceInput && policy != Sw`，`auto` 时保持现有“优先硬解、失败回退软解”。
- 优点：改动小、可灰度、可回滚；能直接验证 H1。
- 风险：1080p 25 fps 软解可能跑不满（需先测 `呈现诊断` 中的解码耗时与队列深度）。
- 结论：**必做**，作为 A/B 与后续默认策略的依据。

### 方案 B：解码饥饿检测 + 快速降级/重建（hardware watchdog）

- 在解码器内部记录“最近一次成功出帧时间”，若播放中 >300 ms 无输出：
  1. 记录一次 `decode-stall` 事件（含持续时间、队列深度、pts）；
  2. 触发一次轻量重建（`avcodec_flush_buffers` + 重新初始化解码器上下文，不重开文件）；
  3. 若同一素材 1 分钟内 stall ≥3 次，自动降级软解（或反之），并记录降级原因。
- 改动点：
  - `player/media/ffmpegdecoder.{h,cpp}`：stall 计时与重建入口；
  - `player/media/MediaDecodePipeline.{h,cpp}`：把 stall 事件上报给播放核心；
  - `player/media/PlayerPlaybackCore.cpp`：降级策略与日志（复用现有自愈日志位）。
- 优点：不牺牲硬解性能，只修异常路径；与平台无关。
- 风险：重建期间仍会有 100~300 ms 无画面；需与 `frame-rescue` 的 seek 冷却协同，避免重复纠正。
- 结论：H1 成立时作为主要修复。

### 方案 C：加深解码预读/抖动缓冲（jitter buffer）

- 提高视频预读深度，让解码线程领先呈现 0.3~0.5 s：
  - `player/media/PlayerPlaybackCore.h:174`：`m_maxQueue` 8 → 可配置（建议 16）；
  - `player/media/PlayerPlaybackCore.cpp:1269`：`capacity = qBound(3, kQueueByteBudget/frameBytes, m_maxQueue)` 的字节预算同步评估（1080p→1020x574 RGB32 单帧约 2.3 MB，16 帧约 37 MB）；
  - 起播/切素材后允许队列先填充到目标深度再开始呈现（受 `pendingStart_` 的到点起播约束，需保证不推迟起播时刻）。
- 优点：直接吸收 200 ms 级短时抖动，不动解码后端，不增加 seek。
- 风险：内存占用上升；切素材起播延迟可能增加（必须保持“到点起播”，只能预填充到起播前，不能延后起播）；对持续低解码速度无效。
- 结论：H2 成立时性价比最高，**建议与 A 并行先做小步试验**。

### 方案 D：修 D3D11VA 使用方式（深挖 FFmpeg 行为）

- 排除方向：`avcodec_flush_buffers` 后立即 `send_packet`、`av_hwframe_transfer_data` 同步等待、多线程 `thread_count` 配置不当等。
- 优点：治本。
- 风险：依赖 FFmpeg 版本行为，复现与验证成本高，且只修 Windows。
- 结论：作为最后手段，若 A/B/C 均无法消除 stall 再投入。

## 4. 推荐实施顺序

1. **方案 A**（半日级改动）：先加 `--video-decode` 开关与解码耗时/队列深度诊断，跑 A/B 实测：
   - 指标：`decode-stall` 次数、`frame-rescue` 次数、最大 `|errUs|`、`presented` 连续性、CPU 占用。
2. 根据 A/B 结果二选一：
   - 软解能稳定跑满 25 fps → 分播默认软解，问题闭环；
   - 软解跑不满/CPU 过高 → 实施 **方案 C**（预读加深），并保留硬解。
3. 若仍有 >200 ms 的 stall → 实施方案 B（stall 看门狗 + 降级）。
4. 方案 D 仅在以上均无效时启动。

## 5. 具体改动清单（按文件）

| 文件 | 改动内容 |
| --- | --- |
| `player/src/main.cpp` | 新增 `--video-decode=hw|sw|auto`（默认 `auto`），写入播放器配置；日志打印实际生效值 |
| `player/include/syncplayer/player/PlayerEngine.h`、`SuperPlayerEngine.*`、`SuperPlayerAdapter.*` | 配置字段透传到解码层（不改变默认行为） |
| `player/media/ffmpegdecoder.{h,cpp}` | 按策略决定 `wantHardware`；新增“最近出帧时刻 / stall 计数”诊断；必要时提供轻量重建入口 |
| `player/media/MediaDecodePipeline.{h,cpp}` | 预读深度可配置；上报 stall 事件 |
| `player/media/PlayerPlaybackCore.h:174`、`.cpp:1269` | `m_maxQueue` 与字节预算可配置；保持到点起播不被推迟 |
| `sdk/src/synclock/SyncLockPlaybackSession.cpp` | 仅在需要时微调：`frame-rescue` 与解码 stall 事件共享冷却窗口，避免重复纠正（现有逻辑不改语义） |
| 测试脚本 `C:\Users\50853\AppData\Local\Temp\run_rk_host.ps1` | 支持透传解码参数与环境标记，便于 A/B |

## 6. 诊断与观测（必须先加）

- 解码侧每 1 s 输出：`decode fps`、队列深度、最近一次出帧间隔、stall 累计次数；
- 现有 `呈现诊断` 已含 `队列/队首pts/转换/回读`，补充 `解码后端` 与 `stall` 字段；
- 新增事件日志（INFO）：
  - `decode-stall begin durMs=… queue=… pts=…`
  - `decode-resume durMs=…`
  - `decode-degrade reason=…`
- A/B 对比时按素材聚合：`frame-rescue` 次数、`|errUs|` 最大值、`decode-stall` 次数。

## 7. 验收标准

以 `run_rk_host.ps1 -Seconds 180`（RK 主播 + PC/平板分播）为准：

- `frame-rescue` 次数：每素材 ≤1（目标 0）；
- `|errUs|`：稳定 ≤20 ms，尖峰 ≤100 ms；
- `decode-stall`：持续 >200 ms 的事件每素材 ≤1，且不触发 5 s 重开解码器；
- PC 分播 `state=Playing`、`presented` 单调增长、`presentAge` 无 >200 ms 平台；
- 主播端起播时间不劣化（对比现有日志）；
- `bind=failed=0`、`start-reject=0`、`switch reason=eos` 正常连续。

## 8. 风险与回滚

- 默认值保持现状（`auto` = 现有行为），所有新策略必须可配置、可回滚；
- 软解默认化前必须在目标 PC 上实测 1080p 25 fps 解码余量（建议 CPU 占用 <40%）；
- 预读加深需回归切素材起播时刻（不得晚于现有时刻）；
- 回滚方式：`--video-decode=hw` 恢复硬解；预读深度配置恢复 8；stall 降级开关关闭。

## 9. 待确认事项

1. 目标 PC 上 1080p 25 fps 软解的实测解码余量（方案 A 第一件事）。
2. 分播默认策略是否允许“软解”（如果实测 CPU 可接受）。
3. 预读加深带来的内存增量（8→16 帧约 +20 MB）是否可接受。

## 10. 方案 A 实测结果（2026-12-03，180 秒，RK 主播 + PC/平板分播）

已实现：`--video-decode=auto|hw|sw`（默认 auto，进程级；`SP_VIDEO_DECODE` 环境变量亦可）。

| 指标 | auto（D3D11VA 硬解） | sw（软解） |
| --- | --- | --- |
| `frame-rescue` 次数 | 9 | **0** |
| `frame-seek` 次数 | 0 | 0 |
| `frame-nudge` 次数 | 28 | 9 |
| 解码器 5 s 重开 | 0 | 0 |
| 呈现队列 | 卡顿瞬间 `队列=0`（饥饿） | 稳定 `队列=4` |
| 误差中位数 | 6.7 ms | 6.3 ms |
| 误差 p90 | 161 ms | **42.5 ms** |
| 最大误差 | 583 ms（进程起播瞬态） | 585 ms（进程起播瞬态） |
| 结束状态 | Playing | Playing，`presentAge=11ms` |
| CPU（单核折算） | — | ≈28%（95 s 采样点） |
| 服务端 | `switch reason=eos`=6、`bind=failed=0` | `switch reason=eos`=8、`bind=failed=0` |

结论：D3D11VA 偶发不供帧（H1）成立；软解消除了分播的漂移纠正（rescue 9→0），p90 误差降到 42.5 ms，CPU 余量可接受。剩下的 585 ms 峰值只出现在进程起播瞬间，不随播放重复。

建议：分播默认 `--video-decode=sw`，主播保持 `auto`；预读加深（方案 C）暂不实施，留作后续优化。

### 10.1 默认 sw 回归（同日，180 秒）

测试脚本默认解码参数改为 `sw`，以默认路径复跑：

| 指标 | 结果 |
| --- | --- |
| `video-decode=sw 强制软件解码` | 21 次（每个素材每次打开） |
| `frame-rescue` / `frame-seek` | 0 / 0 |
| 解码器 5 s 重开 | 0 |
| `frame-nudge` | 5 |
| 误差中位数 / p90 / 最大 | 4.8 ms / 20.5 ms / 59.9 ms |
| PC 分播 | Playing，`presentAge` 25~27 ms，`dropped=0` |
| 平板分播 | `replica tc rx … playing=1` 连续，无拒绝 |
| 服务端 | `switch reason=eos`=6，`bind=ok`=3，`bind=failed`=0 |

结论：默认软解路径回归通过，漂移纠正已归零。


