# 房间名额回收与分播重连准入（Room Member Reclaim Spec）

## 1. 背景与实测结论

2026-12-03「RK 主播 + PC 分播 + 平板分播」实测（服务端 `sp_server_ui` pid 40428，房间 1，`SP_SYNC_STRICTNESS=1`）：

- RK 端**没有画面**的直接原因不是渲染：`run_rk_host.ps1` 上传 `start_rk_host.sh` 静默失败，
  `nohup sh /root/start_rk_host.sh` 报 `cannot open /root/start_rk_host.sh`，RK 上根本没有 `sp_host_ui` 进程。
  补传脚本后 RK 主播正常出画：`dmabuf-gl 初始化完成（…Mali-G52）`、`呈现诊断 … 已呈现=144`、
  `[frame] role=host pts=6485ms presentAge=36ms presented=156 state=Playing`。
- 服务端 Sync-Lock 起播闸门修复（`ServerRoomCatalog.cpp:2118` 对 synclock 跳过 `scheduled()`）**已验证生效**：
  日志出现 `start room=1 mode=synclock playbackId=1 controlRev=0`、`control-tx cmd=3`，
  连续自动轮播到 `switch room=1 from=8 to=9 reason=eos`，不再出现 `start-reject phase=1` 死循环。
- PC 分播正常：`[frame] role=replica pts=13845ms presentAge=24ms presented=226 state=Playing`。
- 平板中途出现 `runtime error "加入房间被拒绝"`，服务端对应：
  `enter-room room=1 role=1 sid=… bind=failed members=6 max=6`。
  同期同一房间先后绑定过两个主播会话（旧主播被新主播替换），以及平板进程重启产生的第二条分播会话，
  旧会话未释放，名额被占满，导致重启后的平板直到旧会话心跳超时前都无法回房。

结论：起播链路已通；剩余问题是**房间名额与会话存活**，以及**测试脚本的启动可靠性与单主播约束**。

## 2. 目标与非目标

### 2.1 目标

1. 同一物理端（稳定 `endpointGuid`）重连/重启时接替旧绑定，不额外占用名额，回房立即成功。
2. 服务端启动恢复房间状态时，不把上一进程的活会话绑定带入本轮，避免开机即满员。
3. 测试脚本保证“一次只有一个主播进程”，且远端启动脚本上传失败时立即失败退出，不再产生“无进程所以无画面”的假象。

### 2.2 非目标

- 不改 Sync-Lock 轮次、起播、纠偏、末帧保留等已验收逻辑。
- 不改房间数量/人数上限配置语义（`maxMembers` 仍含主播，默认 6）。
- 不为分播引入额外配额。

## 3. 需求

| # | 需求 | 验收 |
| --- | --- | --- |
| R1 | 同 `endpointGuid` + 同角色的新 Join 到达时，踢掉并摘除旧绑定，新会话占用同一名额 | 服务端日志 `bind=ok`，`members` 不因重连增长 |
| R2 | 服务端启动/房态恢复后，活会话绑定为空；保留 `epoch`、`controlRev` | 重启后首个分播 `bind=ok`，无 `members=6 max=6` 拒绝 |
| R3 | 名额判定基于“绑定数”，但绑定必须能被 R1 替换；不做定时扫描，心跳超时继续兜底 | 旧会话断线 9 拍内被清理，期间同端重连走 R1 不受阻 |
| R4 | 场景脚本启动前清空本机与本房历史进程；上传后校验远端文件存在；只允许一个主播 | 脚本输出 `single host verified`，远端 `ps` 仅 1 个 `sp_host_ui` |

## 4. 设计

### 4.1 稳定端点身份贯通（R1 前置）

- `protocol::JoinRequest` 已含稳定字段：`endpointGuid`、`mac`、`name`（`protocol/include/syncplayer/protocol/WireTypes.h:384`）。
- `SessionRef`（`server/include/syncplayer/servercatalog/SessionRef.h`）新增 `protocol::Guid endpointGuid{}`。
- 会话层进入房间作业处（`ServerSessionService` 构造 `JobContext`/`EnterRoom` 的路径）把 `JoinRequest.endpointGuid` 填入 `SessionRef`；
  `ServerRoomCatalog::executeJob` 的 `JobKind::EnterRoom`（`server/src/servercatalog/ServerRoomCatalog.cpp:571`）透传该字段。
- 日志 `enter-room` 增加 `ep=<guid 前 8 位>`，便于复盘。

### 4.2 同端点替换旧绑定（R1、R3）

修改 `ServerRoomManager::bindSession(const SessionRef&, std::uint8_t*)`（`server/src/servercatalog/ServerRoomManager.cpp:182`），
在容量校验（第 205 行 `boundSessions_.size() >= maxMembers_`）**之前**插入：

1. 遍历 `boundSessions_`，找 `entry.second.role == session.role &&
   session.endpointGuid != Guid{} && entry.second.endpointGuid == session.endpointGuid &&
   entry.second.sessionId != session.sessionId`（或 `connectionId` 不同）的旧绑定；
2. 对旧绑定执行 `enqueueKick(old, steadyNowMonoUs())`，并从 `boundSessions_` 删除、释放其槽位；
3. 再走既有容量校验与槽位分配。
4. 旧绑定的房态收尾（停播、Ready 集合、镜像）统一由既有踢人/`releaseSession` 路径处理，不在 `bindSession` 内直接改房态。

效果：主播同端重连即接替（维持“主播唯一”）；分播进程重启后同 `endpointGuid` 回房不再被 `members=max` 拒绝。

### 4.3 启动恢复清空活绑定（R2）

- 房态持久化只用于轮次与任期恢复，不用于恢复“活会话”。
- 在 `ServerRoomManager` 完成房态加载后（构造/`resetRoom()` 调用点，`ServerRoomManager.cpp:364` 附近）统一清空：
  `boundSessions_`、`runtime->memberSlots`、`hostBound_`、`followJoinWindowArmed_`、`followJoinWindowDeadlineMonoUs_`。
- 保留：`epoch`、`controlRev`、`playbackId`、`materialHash`、播放列表修订。
- 若 `SqliteRoomStateStore` 现持久化了成员集合，加载时忽略成员字段（写入保持兼容，读取不采用）。

### 4.4 测试脚本收紧（R4）

`C:\Users\50853\AppData\Local\Temp\run_rk_host.ps1`（及后续同类脚本）：

1. 启动前：`Get-Process sp_server_ui, sp_host_ui, sp_replica_ui | Stop-Process -Force`；
   远端先 `pkill -f sp_host_ui`、`pkill -f sp_replica_ui`，再启动，避免两个主播同时绑房。
2. `sp_put.py` 上传 `start_rk_host.sh` 后，远端 `test -s /root/start_rk_host.sh` 校验；失败立即抛错退出。
3. 启动后断言远端 `ps aux | grep -c "[s]p_host_ui"` 等于 1，输出 `single host verified`。
4. 平板启动前 `adb shell am force-stop com.syncplayer.client` 并等待 2 s，避免旧会话残留。

## 5. 涉及文件

- `server/include/syncplayer/servercatalog/SessionRef.h`：新增 `endpointGuid`。
- `server/src/session/ServerSessionService.cpp`：`JoinRequest.endpointGuid` → 入房作业上下文。
- `server/src/servercatalog/ServerRoomCatalog.cpp:571`：`EnterRoom` 透传 `endpointGuid`，`enter-room` 日志补端点。
- `server/src/servercatalog/ServerRoomManager.cpp:182`：同端点替换旧绑定；启动恢复清空活绑定。
- `C:\Users\50853\AppData\Local\Temp\run_rk_host.ps1`：单主播与上传校验。

## 6. 验证

1. 重新编译 Windows：`sp_server_ui`、`sp_replica_ui`、`sp_host_ui`，复制到 `build\deploy\SyncPlayer\`。
2. RK 端不改代码（本次不涉及客户端），沿用现有二进制。
3. 运行 `run_rk_host.ps1 -Seconds 180`，检查：
   - 服务端日志：无 `start-reject`；`start room=1 mode=synclock` 后连续 `switch … reason=eos`；无 `bind=failed members=6 max=6`；
     平板重启期间出现同 `ep` 的 `enter-room … bind=ok`。
   - RK 主播日志：`dmabuf-gl 初始化完成`、`[frame] role=host … state=Playing`、`呈现诊断 … 已呈现>0`。
   - PC 分播日志：`[frame] role=replica … state=Playing`，无 `窗口绘制落后` 卡死。
   - 平板 logcat：`replica tc rx` 持续出现，无 `加入房间被拒绝`。
4. 断网/杀进程复测：强行 kill 平板进程后立即重启，观察 3 s 内回房成功（R1）。

## 7. 验收标准

- RK 主播画面持续输出，自动轮播 ≥ 3 轮无卡住。
- 平板重启后 ≤ 3 s 回房并出画，不依赖旧会话心跳超时。
- 服务端重启后首个分播立即 `bind=ok`。
- 脚本失败（上传/进程数不符）时以非 0 退出并打印明确原因。
