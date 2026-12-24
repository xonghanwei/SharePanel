# Tasks：取消位掩码 + 成员显式列示 + 槽位/会话 id 解耦 + 容量配置化

> 每项完成后用 TodoWrite 标记；每处编辑前先复制 `.bak-maskless`。遇到语义冲突先停下询问。
> 2026-11-30 状态：代码阶段 A–F、H1/H2 已完成并通过全量构建与 ctest；文档与台账（G）最后补。

## 阶段 A：协议与金帧
- [x] A1 备份并改 `protocol/include/syncplayer/protocol/WireTypes.h`（删五个掩码字段、加 `RoomMemberInfo`/`members`/`readySessions`/`slot`、`kVersionMinor=6`、替换 `kMaxReplicaSessionId`）。
- [x] A2 改 `protocol/src/WireCodec.cpp` 编解码（全部对应字段）。
- [x] A3 改 `protocol/src/MessageValidator.cpp`（会话 id 范围、删 replyMask、成员列表校验、slot 校验）。
- [x] A4 重生成 `tests/golden/protocol_frames.txt`（帧头 05 06、HeartbeatQuery 载荷 4 字节、v5.6 注释）。
- [x] A5 改 `tests/unit/protocol/protocol_tests.cpp`（删掩码用例，加成员列表/readySessions/slot 用例）。
- [x] A6 编译并跑 `sp_protocol_tests`（all protocol tests passed，exit 0）。

## 阶段 B：SDK 与传输
- [x] B1 `server/include/syncplayer/transport/Connection.h`：`ConnectionIdentity` 加 slot，`bindIdentity` 加参数；同步 `Connection.cpp` 调用点。
- [x] B2 `sdk/src/PlayerClient.cpp`：保存 slot、心跳只发 roundId。
- [x] B3 `sdk/.../SyncLockPlaybackSession.{h,cpp}`：用 `readySessions`/`members` 判就绪与停止。
- [x] B4 更新 SDK 相关单测（`tests/unit/sdk/player_client_tests.cpp`、`playback_controller_tests.cpp` 等）并编译；Ok 回包补 slot、主播 id 改 1。

## 阶段 C：会话层（新栈）
- [x] C1 `ServerSessionRegistry.{h,cpp}`：全局 id 分配 1..254、键改 SessionId、`joinWithId/adopt/detach`、删掩码接口。
- [x] C2 `ServerHeartbeatScheduler.{h,cpp}`：逐会话 set/map、删 array 与掩码。
- [x] C3 `ServerSessionService.{h,cpp}`：全局 registry/heartbeat、先建 id 再 enter、心跳逐连接、slot 回填、去 `sessionId==0` 主播假设。
- [x] C4 `ServerSessionServiceConfig` 默认 4 房 / 5 分播 / 6 人；房间全集按配置生成。
- [x] C5 `ServerConfig.h`/`ServerCore.cpp`/`config/server.ini`：`rooms`/`maxReplicasPerRoom` 配置项与默认值；每房人数 = 分播 + 1。
- [x] C5b 容量硬上限：≤4 房、总人数≤30；启动校验超限拒绝并给原因；运行时总在线数超 30 拒绝进房。
- [x] C6 编译 `sp_server_session_service` 与 `sp_server_session_service_tests`，跑测试（passed，exit 0）。

## 阶段 D：房间层（新栈 servercatalog）
- [x] D1 `RoomContracts.h`：`SessionRef.slot`。
- [x] D2 `RoomState.h`/`RoomEvent`：掩码改 id 向量。
- [x] D3 `BarrierTracker.{h,cpp}`：集合化。
- [x] D4 `IRoomMachine.h`/`RoomStateMachine.{h,cpp}`：成员集合、删 sessionBit/memberMask。
- [x] D5 `RoomRuntime.h`：`memberMask` → `memberSlots`。
- [x] D6 `ServerRoomManager.{h,cpp}`：容量 `maxMembers`、槽位分配、只引用不销毁。
- [x] D7 `ServerRoomCatalog.{h,cpp}`：进/出/切房回填 slot、snapshot 成员列表、AllReady readySessions、去掩码。
- [x] D8 `ServerStateCodec.cpp`：序列化 id 列表。
- [x] D9 编译 `sp_server_catalog` / `sp_server_catalog_stage2_tests` / `stage3_tests`，跑测试（passed，exit 0）。

## 阶段 E：旧栈编译对齐
- [x] E1 `server/src/room/*` 与 `server/include/syncplayer/room/*`：去位运算，集合化，旧行注释保留。
- [x] E2 `server/src/session/{SessionService,SessionRegistry,HeartbeatScheduler}.cpp` 与头文件：同口径。
- [x] E3 `server/src/storage/StateCodec.cpp`：同步序列化为 id 列表。
- [x] E4 全量编译，修复旧栈剩余引用（sp_room_tests / sp_storage_tests / sp_server_ui 均 exit 0）。

## 阶段 F：UI / 观测
- [x] F1 `ServerViewData.h`、`ServerWindow.cpp`、`ServerMemoryDomains.{h,cpp}`：掩码展示改成员数/列表。
- [x] F2 编译 `sp_server_ui`（exit 0）。

## 阶段 G：文档与台账
- [x] G1 第 81/82/83/84、21.3/21.4、13/14/15/20/132 章改写掩码约定，记录变更。
- [x] G2 `docs/architecture/房间状态与故障模型.md`、`protocol-versioning.md` 同步。
- [x] G3 `docs/devdoc-v3/开发记录.md` 追加六列台账行并升版本（v23/v24）。

## 阶段 H：容量验收与总验证
- [x] H1 新增容量配置单测：默认 4 房 × 6 人；2 房 × 8 人时第 8 个成功、第 9 个 `SessionFull`；4 房 × 8 人配置被拒绝；运行时总人数超 30 被拒绝（`serviceCapacityConfiguration`）。
- [x] H2 全目标构建（`cmake --build build` exit 0）并跑全部单测（`ctest` 22/22 passed，exit 0）。
- [x] H3 汇总报告（含 2 房 × 8 人进房与满员拒绝结果）。

## 完成标准
- 编译目标不再引用已删除的掩码字段；协议/状态/UI/旧栈可编译（未参与构建的历史测试文件仍保留旧引用，不影响构建）。
- 协议 v5.6 金帧与单测通过。
- 默认 4 房 × 6 人与 2 房 × 8 人两种配置均由测试证明无需重编。
- 所有改动文件有 `.bak-maskless`，台账六列待补录。
