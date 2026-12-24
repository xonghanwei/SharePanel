# Spec：取消 8 位掩码，成员显式列示；槽位与会话 id 解耦；房间/人数配置化

> 状态：待用户批准后执行。依据：用户 2026-11-30 逐条裁定（见 §1）。
> 纪律：整文件备份（.bak-maskless）→ 逐处 Edit → 旧代码注释保留 → 《开发记录》六列台账。

## 1. 口径（已由用户裁定，不再讨论）

1. **8 位掩码整体取消**：心跳 `queryMask`/`replyMask`、`Prepare.expectedMask`、`AllReady.readyMask`、`RoomSnapshot.expectedMask/readyMask/stoppedMask` 全部删除；服务端状态机不再出现 `1u << sessionId`。
2. **心跳逐连接单播**：查询/回复只带 `roundId`；按连接绑定的会话 id 判定在线，不做整房位图对齐。
3. **房间层显式成员列表**：就绪、停止、成员快照都列出会话标识及其状态，不用位号编码。房间内槽位只用于容量计数与展示。
4. **会话 id 与槽位解耦**：会话 id 全局唯一，只由会话层创建/销毁；其他层只持有引用。槽位由管家在进房时分配（0..每房人数-1），`SessionRef` 同时带 id 与 slot；`JoinReply`/`ResumeReply` 下发 slot；切房保持同一 id，先出后进，重新分配槽位。
5. **容量配置化**：默认 4 个房间、每房 6 人（含主播，即分播 5 人，槽位 0..4）。房间数与每房人数由配置决定，不得写死编译期常量或数组尺寸；改成 2 房 × 8 人（含主播，即分播 7 人）只改配置、不重编。
6. **协议升版**：`kVersionMinor` 5 → 6；金帧重生成；服务端、客户端、SDK 同步。
7. **旧文档约定改写**：把「位掩码 `1u<<sessionId`」改为「无掩码，成员显式列示」，并记录变更。
8. **配置硬上限（追加裁定）**：房间数最多 4 个；所有房间容量相加最多 30 人。配置超限时拒绝启动并给出明确原因，不允许静默截断。2 房 × 8 人合法；4 房 × 8 人（合计 32）必须被拒绝；默认仍为 4 房 × 6 人。运行时也要守住总人数上限，不能只靠配置校验。

## 2. 协议层

### 2.1 `protocol/include/syncplayer/protocol/WireTypes.h`
- `kVersionMinor = 6`，新增注释条目“v5.6：取消 8 位掩码，成员显式列示；JoinReply/ResumeReply 增加 slot”。
- 删除 `kMaxReplicaSessionId`，新增：
  - `kMaxSessionId = 254`（并发会话上限；255 保留为 `kUnassignedSessionId`）
  - `kUnassignedSlot = 0xFF`
- 新增结构体：
  ```cpp
  struct RoomMemberInfo {
      SessionId sessionId = 0;
      std::uint8_t slot = kUnassignedSlot;
      Role role = Role::Replica;
      bool ready = false;
      bool stopped = false;
      auto tie() const { return std::tie(sessionId, slot, role, ready, stopped); }
  };
  ```
- `HeartbeatQuery`：只保留 `roundId`（删 `queryMask`，`tie` 同步）。
- `HeartbeatReply`：只保留 `roundId`（删 `replyMask`）。
- `RoomSnapshot`：删除 `expectedMask/readyMask/stoppedMask`；新增 `std::vector<RoomMemberInfo> members;`（放在 `volume` 之后，`tie` 加入）。
- `Prepare`：删除 `expectedMask`（`tie` 同步）。
- `AllReady`：删除 `readyMask`；新增 `std::vector<SessionId> readySessions;`。
- `JoinReply` / `ResumeReply`：在 `sessionId` 之后新增 `std::uint8_t slot = kUnassignedSlot;`（`tie` 加入）。

### 2.2 `protocol/src/WireCodec.cpp`
- `HeartbeatQuery`：`writeU32(roundId)`，删 `writeU8(queryMask)`；decode 同步。
- `HeartbeatReply`：`writeU32(roundId)`，删 `writeU8(replyMask)`；decode 同步。
- `RoomSnapshot`：删三处 `writeU8/U8/U8`；改为 `writeU16(count)` + 每条 `u8 sessionId, u8 slot, u8 role, bool ready, bool stopped`；decode 读取 count（上限 254）并逐条读。
- `Prepare`：删 `writeU8(expectedMask)`；decode 同步。
- `AllReady`：`writeU16(count)` + 逐条 `u8 sessionId`；decode 同步（上限 254）。
- `JoinReply`/`ResumeReply`：在 `sessionId` 之后 `writeU8(slot)`；decode 同步。

### 2.3 `protocol/src/MessageValidator.cpp`
- `validateSessionForRole`：Host 与 Replica 均允许 `1..kMaxSessionId`（Host 不再强制 0）；仅 `allowUnassigned` 时允许 `0xFF`。
- `validateOne(HeartbeatReply)`：删除 `replyMask != 0` 校验。
- `validateOne(RoomSnapshot)`：逐条校验成员：`sessionId != 0`、`slot == kUnassignedSlot || slot < kMaxSessionId`、`role` 合法、`sessionId` 不重复。
- `validateOne(AllReady)`：每个 id 合法且不重复。
- `validateOne(JoinReply/ResumeReply)`：`result == Ok` 时要求 `sessionId` 为 `1..254`、`slot != kUnassignedSlot`。
- 保留 `withinRange(result, 12)`：它对应 `JoinResultCode` 枚举上界（`SessionOffline = 11`），与房间数×人数无关，未硬编码房间容量。

### 2.4 金帧与协议单测
- `tests/golden/protocol_frames.txt`：帧头 `05 05` → `05 06`；`HeartbeatQuery` 载荷由 5 字节改为 4 字节（去掉尾字节 `81`）；标题改 v5.6。
- `tests/unit/protocol/protocol_tests.cpp`：删除所有 `*Mask` 赋值/断言；新增成员列表与 `AllReady.readySessions` 的往返/边界用例；`HeartbeatReply` 只校验 `roundId`。

## 3. SDK 与传输层

### 3.1 `server/include/syncplayer/transport/Connection.h`
- `ConnectionIdentity` 新增 `std::uint8_t slot = protocol::kUnassignedSlot;`
- `bindIdentity` 增加 slot 参数；`clearIdentity` 一并复位。

### 3.2 `sdk/src/PlayerClient.cpp`
- Join/Resume 成功后保存 `reply.slot`；`AuthBlock.sessionId` 继续使用服务端分配的 id。
- 心跳回复只填 `roundId`（删 `1u << sessionId`）；查询消息不再带掩码。
- 日志输出 id/slot，便于验收。

### 3.3 `sdk/.../SyncLockPlaybackSession.{h,cpp}`
- 用 `AllReady.readySessions` 判断全员就绪（是否包含本端 id）。
- 用 `RoomSnapshot.members` 的 `ready/stopped` 字段判断状态，删除 `expectedMask/readyMask/stoppedMask` 与位运算。

## 4. 会话层（新栈）

### 4.1 `server/include/syncplayer/session/ServerSessionRegistry.h` + `.cpp`
- 登记表改为**全局**：键从 `ServerSessionKey{roomId,role,sessionId}` 改为 `SessionId`；记录内保存 `roomId/role/slot`。
- id 分配：`1..254` 中取最小空闲（Host/Replica 共用，Host 不再固定 0）；`0xFF` 仅表示未分配。
- 新增/调整接口：
  - `join(request, generation, now)`：分配 id，房间字段暂空。
  - `bindRoom(sessionId, roomId, role, slot)` / `unbindRoom(sessionId)`：切房用，id 不变。
  - `find(sessionId)`、`records(roomId)`、`replicaCount(roomId)`、`sessionCount()`。
  - 删除 `onlineReplicaMask/memberReplicaMask`。
- 销毁只在本类 `leave/evict` 内发生。

### 4.2 `ServerHeartbeatScheduler.h` + `.cpp`
- 删除 `std::array<int, kMaxReplicaSessionId+1>` 与全部掩码字段。
- 改为 `std::set<SessionId> expected_/received_` + `std::map<SessionId,int> missed_`。
- 接口改为逐会话：`onReply(SessionId, const HeartbeatReply&)`、`onSessionOnline/Removed(SessionId)`、`expectedSessions()/receivedSessions()/missingSessions()`。
- `IServerHeartbeatSink`：`activeSessions()` 返回 `std::vector<SessionId>`；`onHeartbeatQuery(SessionId, roundId)` 单播；`evictSession(SessionId)`；轮次结束回传三个 id 列表。

### 4.3 `ServerSessionService.h` + `.cpp`
- 删除每房 `RoomRuntime` 中的 registry/scheduler，改为本对象持有**一个全局** `ServerSessionRegistry registry_` 与 `ServerHeartbeatScheduler heartbeat_`。
- `ServerSessionServiceConfig`：`maxRooms = 4`、`maxReplicas = 5`、新增 `maxMembersPerRoom = 6`；`allowedRoomIds/autoRoomIds` 为空时按 `1..maxRooms` 生成。
- `handleJoin`：先 `registry_.join` 创建真实 id → 再向房间队列提交 `enter`（带 id，无占位 0）→ 成功后 `bindRoom` 并回 `JoinReply{sessionId, slot}`；失败由本层销毁刚建会话。
- `handleResume`：校验后重新绑定连接，回 `ResumeReply{sessionId, slot}`（slot 由房层提供）。
- `handleHeartbeat`：按 `connectionId` 找绑定会话 → `heartbeat_.onReply(sessionId, reply)`。
- `sendHeartbeat`：遍历在线会话，逐连接发送只带 `roundId` 的 `HeartbeatQuery`（主播/分播一致）。
- `tickLiveness`：主播不再按 `sessionId == 0` 查找，改按 `(roomId,Host)` 取当前绑定。
- `bindings_`/`ConnectionIdentity` 带 slot；`completeJoin` 把 slot 写回连接身份。

### 4.4 `server/core/ServerConfig.h` / `ServerCore.cpp`
- `maxRooms` 默认 4，`maxReplicasPerRoom` 默认 5，新增 `maxMembersPerRoom` 默认 6。
- `makeSessionConfig` 传入 `maxMembersPerRoom`；不再用 8 → 5 的编译期压制。
- `config/server.ini` 增加/读取 `rooms`、`room_members`（缺省 4 / 6），改配置即可 2 房 × 8 人。
- **配置硬上限**：`kMaxConfiguredRooms = 4`、`kMaxTotalRoomMembers = 30`。启动时校验：房间数 > 4，或 房间数 × 每房人数 > 30，直接拒绝启动，输出明确原因（含实际值与上限），不截断、不降级。
- **运行时总容量**：会话层维护全局在线会话数，进房前若“当前总在线 + 1 > 30”按 `SessionFull` 拒绝；房间层仍按每房人数拒绝。

### 4.5 容量常量集中
- 新增 `server/include/syncplayer/session/ServerCapacity.h`（或等价头）：`kMaxConfiguredRooms = 4`、`kMaxTotalRoomMembers = 30`、`kDefaultRooms = 4`、`kDefaultMembersPerRoom = 6`。协议层不定义房间数。

## 5. 房间层（新栈 `servercatalog`）

### 5.1 `RoomContracts.h`
- `SessionRef` 新增 `std::uint8_t slot = protocol::kUnassignedSlot;`（只读引用，不参与生命周期）。

### 5.2 `RoomState.h` / `RoomEvent`
- 删除 `expectedMask/readyMask/stoppedMask`。
- 新增 `std::vector<SessionId> expectedSessions/readySessions/stoppedSessions`（去重升序）。
- `RoomEvent` 删除 `mask`，新增 `std::vector<SessionId> sessions`。

### 5.3 `BarrierTracker.h/.cpp`
- `reset/restore/setExpectedMask` 改收 `std::vector<SessionId>`；内部 `std::set<SessionId> expected_/received_`。
- `missingSessions()` 返回差集；`isExpected/acknowledge/clearReceived/revoke` 按 id 判定。

### 5.4 `IRoomMachine.h` / `RoomStateMachine.h/.cpp`
- 删除 `memberMask()/seedMemberMask/memberMask_/sessionBit`。
- 新增 `std::vector<SessionId> members() const`、`void seedMembers(std::vector<SessionId>)`，内部 `std::set<SessionId> members_`。
- `takeReadyEvictedMask/stopBarrierMissingMask` 改为返回 `std::vector<SessionId>`。
- Follow 同口径改为集合。

### 5.5 `RoomRuntime.h`
- `std::uint8_t memberMask` 改为 `std::map<SessionId, std::uint8_t> memberSlots`（槽位只在房间内用于计数/展示）。

### 5.6 `ServerRoomManager.h/.cpp`
- 构造/配置新增 `maxMembers`（默认 6）。
- `bindSession`：已绑定数 `>= maxMembers_` 拒绝（`SessionFull`）；分配最小空闲槽位 `0..maxMembers_-1`，主播优先 0，写入 `SessionRef.slot`；返回 slot。
- `releaseSession` 只摘绑定，不销毁会话（沿用既有纪律）。
- 新增 `bool slotOf(role, sessionId, std::uint8_t* out) const`。

### 5.7 `ServerRoomCatalog.h/.cpp`
- `Config` 新增 `maxMembersPerRoom = 6`，建房时传给每个 `ServerRoomManager`。
- `enter/leave/switchRoom` 的结果结构 `ServerRoomCommandOutcome` 增加 `std::uint8_t slot`，由房层回填。
- 进房：`bindSession` 成功即回 slot；失败不保留引用。
- 切房：先 `releaseSession` 旧房，再 `bindSession` 新房，id 不变，回新 slot。
- `snapshot(roomId)`：用状态机 `readySessions/stoppedSessions` + 运行时 `memberSlots` 组装 `RoomSnapshot.members`。
- `beginRound`：`Prepare` 不再填 `expectedMask`；期望成员 = 当前在线分播 id 列表。
- `onEvent(AllReady)`：填 `AllReady.readySessions`。
- `addReplica/removeReplica`：改用 id 集合，不再算位。
- `roomIds()`/建房：从配置房间全集生成，无编译期固定数量。
- `ServerStateCodec.cpp`：序列化改为成员/就绪/停止 id 列表。

## 6. 旧栈（保留编译，不在生产路径）

以下文件同步去位运算与掩码，改为 `std::set/map`，只保证编译与单测通过；行为不再作为基线：
`server/src/room/{BarrierTracker.cpp,RoomStateMachine.cpp,follow/FollowRoom.cpp,RoomPlaybackService.cpp}`、
`server/include/syncplayer/room/{RoomState.h,RoomContracts.h,BarrierTracker.h,RoomStateMachine.h}`、
`server/src/session/{SessionService.cpp,SessionRegistry.cpp,HeartbeatScheduler.cpp}`、
`server/include/syncplayer/session/{SessionService.h,SessionRegistry.h,HeartbeatScheduler.h}`、
`server/src/storage/StateCodec.cpp`。

旧代码逐处用注释保留原行并标 `[LEGACY-MASKLESS]`。

## 7. UI / 观测

- `server/core/ServerViewData.h`、`server/ui/ServerWindow.cpp`、`server/src/serverstate/ServerMemoryDomains.{h,cpp}` 中所有掩码展示改为成员数或成员列表；只做展示，不参与判断。

## 8. 文档与台账

- 第 81 章（版本）、第 82 章（消息号/版本位）、第 83 章（心跳字段）、第 84 章（房间与会话字段）、第 21.3/21.4 章、第 13/14/15/20/132 章：删除掩码约定，改为“成员显式列示 + slot 字段 + 全局会话 id”。
- `docs/architecture/房间状态与故障模型.md`、`docs/architecture/protocol-versioning.md`：同步口径。
- `docs/devdoc-v3/开发记录.md`：追加六列台账行（步骤/日期/改动文件/依据文档/验证结果/回退点），记录本次变更与验证；版本号递增。
- 所有被改文件先复制 `.bak-maskless`。

## 9. 验证

1. 编译：`cmake --build build --target sp_protocol_tests sp_server_session_service sp_server_catalog sp_server_session_service_tests sp_server_catalog_stage2_tests sp_server_ui sp_client_player`，记录退出码。
2. 协议：`build/tests/sp_protocol_tests tests/golden/protocol_frames.txt`（按实际产物路径），要求金帧与往返/边界用例全过。
3. 会话：`sp_server_session_service_tests`；房间：`sp_server_catalog_stage2_tests`。
4. 容量配置验收（新增单测，不依赖 GUI）：
   - 默认配置断言房间数 4、每房 6（含主播）。
   - 配置 2 房 × 8 人：房间数 2；第 8 个会话进房成功，第 9 个返回 `SessionFull`；主播占 1 席。
   - 配置 4 房 × 8 人（合计 32）：配置校验失败，拒绝启动并给出原因。
   - 运行时总容量：累计在线超过 30 时进房返回 `SessionFull`。
5. 报告：编译命令、退出码、测试输出摘要。

## 10. 风险与边界（执行中如遇冲突先停问）

- 并发会话上限受 `SessionId = uint8` 约束为 254；超过需再升协议，本轮不做。
- slot 线缆为 `uint8`，取 `0..maxMembers-1`，`0xFF` 表示未分配。
- 旧栈只做编译级对齐，不承诺运行时行为（其已退出生产路径）。
- `JoinReply` 结果区间由枚举上界决定，不存在“房间数×人数”的硬编码；如用户所指为其他常量，执行时按实际代码定位后再报。

## 11. 回退

所有改动文件均有 `.bak-maskless`；文档可用 `docs/devdoc-v3/开发记录.md.bak-hb-revert` 之前的版本对照；整体回退按备份逐文件覆盖。
