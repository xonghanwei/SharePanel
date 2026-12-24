# Tasks：Follow 动态轮间（动态优先 + 固定兜底）

> 状态：待用户批准后执行。每项完成后用 TodoWrite 标记；遇到语义冲突先停问。

## 阶段 1：测量基础设施
- [x] 1.1 `RoomContracts.h` 新增 `kDynamicInterRoundBufferUs = 1'000'000`。
- [x] 1.2 `ServerRoomManager.h` 新增 `followHostPrepareSentUs_`、`followHostReadyUs_` 与三个接口（`noteFollowPrepareSent`、`followDynamicStartDeadlineUs`、`followHostLoadPending`）。
- [x] 1.3 `ServerRoomManager.cpp` 实现 `noteFollowPrepareSent`（重置测量 + 武装主播加载超时）。
- [x] 1.4 `ServerRoomManager.cpp` 修改 `noteFollowLoaded` Host 分支：记录 Ready 并输出 `inter-round-load` 诊断。
- [x] 1.5 `ServerRoomManager.cpp` 实现 `followDynamicStartDeadlineUs`、`followHostLoadPending`。
- [x] 1.6 `ServerRoomManager.cpp` 两处房间复位（主播离开、房间转空）清零新字段。

## 阶段 2：起播门
- [x] 2.1 `ServerRoomCatalog.cpp` `beginRound` Follow 分支：发送 Prepare 前调用 `noteFollowPrepareSent(now)`。
- [x] 2.2 起播门改为动态优先 + 固定兜底；`followHostLoadPending` 为真时 continue，不踢人。
- [x] 2.3 起播前二次轮间检查改用同一套有效截止。
- [x] 2.4 起播成功追加 `inter-round-start` 诊断（是否使用动态值）。
- [x] 2.5 固定兜底统一走配置项（默认 10s）：移除自动播放 1s 硬编码，`server.ini`/`ServerConfig`/Catalog/Manager 默认值对齐 10s。

## 阶段 3：构建与回归
- [x] 3.1 `cmake --build build`，记录退出码与目标。
- [x] 3.2 复制产物到 `build\deploy\SyncPlayer`。
- [x] 3.3 `ctest`（catalog 相关）并记录通过数/退出码。

## 阶段 4：全场景验证
- [x] 4.1 准备 720p / 2K / 4K 素材与限速、延迟代理。
- [x] 4.2 直连 × {720p,2K,4K} × {manual,auto}，1 主播 + 2 分播。
- [x] 4.3 限速（25 Mbps）× {720p,2K,4K} × {manual,auto}。
- [x] 4.4 延迟（约 150ms RTT）× {720p,2K,4K} × {manual,auto}。
- [x] 4.5 auto 5 分播全量程一次。
- [x] 4.6 逐轮核对：起播时刻 ≈ Prepare + load + 1s；动态短于固定时提前；无踢人/解散；Playing 偏差。

## 阶段 5：报告与清理
- [x] 5.1 输出 `reports/follow-dynamic-interval-20261201.md`（含可行性/稳定性/体验结论）。
- [x] 5.2 清理临时素材、临时脚本、残留进程。

## 完成标准
- 代码仅改动 4 个文件，Sync-Lock 路径无行为变化。
- 全场景每轮满足 `起播 ≈ load + 1s`（调度拍容差内），动态值可短于固定配置且生效。
- 无「主播未 Ready 被踢 / 房间解散」；加载超时仍能兜底。
- 报告给出明确可行性结论与残余风险。
