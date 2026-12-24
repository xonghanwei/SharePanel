# 安卓平板 Follow 播放与同帧修复总结（2026-12-02）

## 1. 范围与结论

本次工作覆盖三条线：

1. 将 v2-gpu 的 Android 解码器/渲染器迁入本项目独立分支 `feature/multiplatform-media`；
2. 排查并修复 Follow 模式下安卓平板的入房、轮间起播与同帧问题；
3. 收尾提交、推送并清理测试运行产物。

结论：荣耀平板（AGM3-W09HN，Android 10）已能自动入房、连续多轮 30 fps 播放，
与主播的内容位置偏差从 **−503 ms 收敛到 +7.2 ms（p95 15.5 ms，最大 16.2 ms，100% 在半帧内）**。
代码已分两次提交并推送至 `origin/feature/multiplatform-media`。

## 2. 代码交付

| 提交 | 说明 | 规模 |
| --- | --- | --- |
| `3b0fead` | feat(android): 迁入多平台解码/渲染并修复 Follow 同帧起播 | 31 文件，+5248/−211 |
| `0325859` | build: 统一启用 PIC 并限定 MinGW 静态运行时链接参数 | 2 文件，+18/−11 |

- 分支：`feature/multiplatform-media`，已推送到 `origin`（新建分支并设置上游）。
- 新增输出抽象：`IVideoOutput` / `VideoOutput`，策略 `Auto/GlWidget/GlWindow/NativeSurface/Grab`。
- 新增输出实现：`GlVideoWidget`、`GlWindowVideoOutput`、`NativeSurfacePlayerPort`、`FfmpegSoftPlayerPort`。
- `QtMultimediaPlayerPort` 改为按策略委托；Android 侧接入 NativeSurface/GL/Grab 与 `AndroidMain` 策略解析。
- 构建：`SP_HAVE_ANDROID_FFMPEG` 可选；Android 链接 `mediandk/android/log/EGL/GLESv2`；
  根 CMake 全局 PIC，server 的 MinGW 静态运行参数限定 `WIN32`，修复 Linux 构建。
- 记录与规格：`specs/follow-start-phase/`、`specs/android-media-pipeline/`、
  `e2e-rk3576/RK3576-renderer-record-20261202.md`、`e2e-rk3576/Android-renderer-record-20261202.md`。

## 3. Follow 启动相位差（RK3576 基线）

- 根因：Windows 与 RK3576 的 OS 时钟偏差约 **0.51 s**；播放本身按服务端计划轴对齐。
- 口径：以 `pts + presentAge` 折算到服务端计划轴比较，脚本 `e2e-rk3576/scripts/analyze_v2.py`、`compare_sig.py`。
- 校时：`device_clock.py`（RTT 修正、`--set` 校时）+ `sync_clock.ps1`，并接入 Windows 场景编排。
- 结果：校时组 **+21 ms**（p95 33 ms，最大 36 ms）；未校时对照组 +579 ms；测得 skew −551.7 ms。
- 相关文档：`RK3576-renderer-record-20261202.md` §4、§8。

## 4. 安卓平板问题与修复

### 4.1 入房：Sync-Lock 误判与房间对话框

- 现象：客户端循环 `Sync replica eos resync` → `resync send failed` → `恢复房间被拒绝`。
- 根因：服务端未设 `SP_SYNC_STRICTNESS=0`，实际运行在 Sync-Lock，客户端走 resync 路径。
  切到 Follow 后协议与播放正常；轮中加入时的 `JoinRoundActive` 属可重试流程，随后补发 `JoinReply(Ok)`。
- 自动入房：`AndroidMain` 的房间选择对话框增加 3 s 定时器，`roomId=1` 自动确认；
  实测 12:15:42.883 `room selected 1`，12:15:52 入房成功，12:16:02 起播。

### 4.2 轮间起播失败

- 现象：第二轮 `native decoder failed` → `player prepare failed`，会话中断。
- 根因：Follow 轮间不经过 `stop()`，上一轮 `decodeThread` 仍 joinable，`prepare()` 直接返回 false。
- 修复：`NativeSurfacePlayerPort::prepare()` 开头回收上一轮 audio/decode 线程并 `teardown()`。
- 验证：连续 5 轮 30 fps，无 prepare 失败。

### 4.3 轮间间隔实测

| 轮 | 平板起播时刻 | 与上一轮间隔 |
| --- | --- | --- |
| 1 | 12:03:27.276 | — |
| 2 | 12:03:40.776 | 13.500 s |
| 3 | 12:03:54.141 | 13.365 s |
| 4 | 12:04:07.580 | 13.439 s |
| 5 | 12:04:20.967 | 13.387 s |

- 平板起播间隔均值 **13.42 s**；服务端 `start room=` 间隔均值 13.40 s。
- 构成：内容 12.0 s + 轮间静默 1.37–1.44 s（`dynamic=1`：loadAck 0.32–0.38 s + 1 s）；
  10 s 轮间窗口仅作兜底。
- 单轮 `Ready → Playing` 1.48–1.61 s，每轮 30.0 fps。

### 4.4 同帧修复

修复前：平板稳定落后主播 **−503 ms**（各轮 −494 ～ −508），轮内残差仅 7.8 ms。

五项修复：

1. 起播锚定 `startAtHostMonoUs`：迟到量换算为目标内容位置；未到计划时刻则挂起，由 `tick()` 到点启动。
2. 追赶 seek 以“请求时刻”建锚（`pendingSeekAnchorAtRequest`），不把 `flush + seekTo` 耗时算入时间轴。
3. 解码落后超过 1 帧时 `releaseOutputBuffer(false)` 丢帧追赶，并计入 `droppedFrames`。
4. 音频预填改为非阻塞（`A1 audio prefill async`），不再用最多 400 ms 等待推迟锚点。
5. 校时收敛：出现 RTT 明显更优样本（低 10 ms 以上）时直接采纳 offset，
   消除“首次同步落在素材下载拥塞期、之后仅 1 ms/5 s 修正”造成的约 110 ms 残留偏差。

复测（5 轮、55 采样，平板校时 RTT 13 ms）：

| 指标 | 修复前 | 修复后 |
| --- | --- | --- |
| 与主播内容偏移（均值） | −503 ms | **+7.2 ms**（各轮 +4.5 ～ +9.0） |
| p95 / 最大 | — | **15.5 ms / 16.2 ms** |
| ≤16.7 ms（半帧）比例 | 0 % | **100 %** |
| 轮内残差 p95 | 7.8 ms | 8.2 ms |
| fps 均值 / 最低 | 29.99 / 29.08 | 30.00 / 29.95 |

结论：平板与主播在同一时刻显示同一帧（半帧容差内）。

## 5. 构建与回归

- Windows 三目标构建通过；迁移库在 `SP_WITH_QT_MULTIMEDIA_PLAYER=ON` 下编译通过。
- `ctest` 唯一失败 `sp_protocol_tests`：`tests/golden/protocol_frames.txt` 在提交 `fd3f044` 已被移除，
  属既有环境问题，与本次迁移无关。
- Android APK：`build-android-fresh/android-build/build/outputs/apk/debug/android-build-debug.apk`（约 11.35 MB），
  已安装至平板（`com.syncplayer.client`）。
- 已知环境约束：build-tools 28.0.3 + compileSdk 30 才能打包；`androiddeployqt` 会重置
  `androidCompileSdkVersion`，需修正后直接 `gradlew assembleDebug`；清 `build/` 避免 `merged_jni_libs` 重复。

## 6. 清理

- 删除 `e2e-rk3576/` 下 23 个 `run-*` 运行产物目录（`run-4k*`、`run-2k`、`run-720p`、`run-mat-*`、
  `run-android-join`、`run-fwtest` 等），释放约 **3.2 GB**。
- 保留：`e2e-rk3576/scripts/`、两份渲染记录、`e2e-rk3576/materials/`（725 MB 测试素材，未跟踪）。
- 工作区无未提交代码改动；仓库外 `reports/follow-fullrange-20261201.md` 未处理。

## 7. 后续建议

1. Linux 零拷贝纹理直绘（`dmabuf → EGLImage → GL YUV 着色器`）按
   `specs/android-media-pipeline/spec.md` §7.1 分 M1–M4 推进；当前未实现。
2. 同帧测量目前基于提交时刻遥测（`A1 render fps` 的 pts），如需覆盖 Surface 实际扫描出时刻，
   可增加 `dumpsys SurfaceFlinger --latency` 采样做二次核对。
3. HDR10（P010）与多 plane/格式修饰符兼容性不在本次范围。
4. 若需长期保留素材与运行产物，建议在 `e2e-rk3576/` 增加 `.gitignore`（`run-*/`、`materials/`）。
