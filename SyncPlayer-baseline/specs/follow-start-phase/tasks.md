# Tasks：Follow 轮次启动“相位差”定位与验证口径修正

## 阶段 1：测试编排校时（不改产品代码）

- [x] 1.1 新增 `e2e-rk3576/scripts/sync_clock.ps1`
  - 参数：`-DeviceHost 192.168.1.29 -ToleranceMs 100`
  - 复用 `C:\Users\50853\AppData\Local\Temp\sp_run.py` 执行远端命令
  - 输出：`DEVICE_CLOCK_SKEW_BEFORE_MS`、`DEVICE_CLOCK_SKEW_AFTER_MS`
  - 失败语义：校时失败只告警；校时后仍超差则 `throw`
- [x] 1.2 `run_windows_scenario.ps1` 在起 server 之前调用 1.1，并把偏差写入 `run-<tag>/clock-skew.txt`
- [x] 1.3 设备侧 `hwclock -w` 写回 RTC（若命令不存在则跳过，不阻断）

## 阶段 2：验证口径固定

- [x] 2.1 `analyze_v2.py`：新增 `--schedule-axis` 默认口径，位置差只由 `presentAge` / `画面pts` / `startAt` 计算
- [x] 2.2 `compare_sig.py`：跨机时间戳仅排序；输出中打印本次 `clock-skew.txt` 的偏差，>100 ms 时对时间戳列打 `[CLOCK-UNSYNCED]`
- [x] 2.3 明确日志字段：`[frame] role=... pts=... presentAge=...`、`Timecode ... ptsUs=...`、`start room=... startAt=...`

## 阶段 3：复测

- [x] 3.1 校时后复跑 4K/90 s（`run_windows_scenario.ps1 -Tag 4k-phase-sync -Material 4k -Seconds 90`）
- [x] 3.2 不加校时复跑一次（`-Tag 4k-phase-nosync`）作对照
- [x] 3.3 验收：
  - 同轮“开始播放”时间戳差 ≤50 ms（校时组）
  - 同刻内容位置差 ≤33 ms（两组都应满足）
  - 签名 13/13、分播 dropped=0、presentAge ≤45 ms
- [x] 3.4 更新 `e2e-rk3576/RK3576-renderer-record-20261202.md` §4 与新增复测小节

## 完成定义

- 报告结论从“存在 0.5–0.8 s 轮次相位差”改为“时钟偏差 0.51 s；计划轴对齐 ≤20 ms”，并有校时前后两组数据佐证。
