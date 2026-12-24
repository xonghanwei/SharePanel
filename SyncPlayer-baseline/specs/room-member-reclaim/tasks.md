# 任务清单：房间名额回收与分播重连准入

> 依据：[spec.md](./spec.md)。完成一项即按“验证”列自测，全部完成后再跑端到端场景。

## T1 稳定端点身份贯通

- [x] `SessionRef` 新增 `protocol::Guid endpointGuid{}`（落位于 `server/include/syncplayer/servercatalog/RoomContracts.h:41`）。
- [x] `server/src/session/ServerSessionService.cpp`：`Binding` 记录 `endpointGuid`/`mac`/`name`/`peerAddress`，入房作业与 `onSessionBound` 透传。
- [x] `ServerRoomCatalog` 的入房日志带 `ep=` 前缀；`bindSession` 用 endpointGuid/peer 判定同端。
- 验证：单端正常入房，日志可见 `ep=` 且与客户端上报一致。
- 附加修复：`protocol::newGuid()` 在 MinGW 下随机源固定种子，导致跨进程 GUID 序列相同；已用时钟+栈地址熵修正。

## T2 同端点替换旧绑定

- [x] `server/src/servercatalog/ServerRoomManager.cpp bindSession`：容量校验前，对同角色主播或同非空 `endpointGuid` 的旧绑定 `enqueueKick` 并 `boundSessions_.erase`。
- [x] 不在此处直接修改房态；停播/Ready/镜像收尾仍由既有踢人→`releaseSession` 路径完成。
- 验证：平板 `am force-stop` 后立即重启，3 s 内 `bind=ok`，且 `members` 不增长。
- 实测：`bind=ok` 3 次（主播+2 分播），`bind=failed` 0 次。

## T3 启动恢复清空活绑定

- [x] `ServerRoomManager::ensureRuntime` 清空 `boundSessions_`、`memberSlots`、`hostBound_`、Follow 窗口与镜像状态。
- [x] `ServerRoomCatalog::prepareRoom` 在 leader 建立后 `resetRoom()`，轮次复位为空闲；保留 `epoch`/`roomId`/`mode`。
- [x] **根因修复**：`RoomStateMachine::resetRoom()` 原先 `state_ = RoomState{}` 把 `roomId` 清零，持久化快照无法解码 → 下次 `load()` 报 `StorageCorrupt`、`becomeLeader` 报 `StorageConflict`，房间永远没有 leader（所有 Join 收到 `NotLeader` 并 3 s 重试，房间名额被占满到 6）。现保留 `roomId`、`syncStrictness`、`hostDisconnectAction`。
- 验证：重启服务端后，PC/平板分播首个 Join 均为 `bind=ok`，无 `members=6 max=6`。

## T4 测试脚本收紧

- [x] `C:\Users\50853\AppData\Local\Temp\run_rk_host.ps1`：启动前 `Stop-Process` 全部本地播放器进程 + 远端按 pid 清理。
- [x] 上传 `start_rk_host.sh` 后远端 `test -s /root/start_rk_host.sh`，失败即 `throw` 退出（带 3 次重试）。
- [x] 启动后断言远端 `ps -eo comm` 中 `sp_host_ui` 为 1，打印 `single host verified`。
- [x] 平板启动前 `adb shell am force-stop com.syncplayer.client`，等待 2 s。
- 验证：连续运行两次脚本，第二次不再出现“RK 无进程/无画面”。

## T5 编译与端到端复测

- [x] 编译 Windows `sp_server_ui` → 复制到 `build\deploy\SyncPlayer\`（客户端本轮无改动）。
- [x] 运行 `run_rk_host.ps1 -Seconds 150`（RK 主播 / PC 分播 / 平板分播）。
- [x] 日志断言：
      - 服务端：`start-reject=0`；`start room=1 mode=synclock`=1；`switch … reason=eos`=6；`bind=failed`=0；`bind=ok`=3。
      - RK 主播：`[frame] role=host … state=Playing`、`presented>0`、`dropped=0`。
      - PC 分播：`[frame] role=replica … state=Playing`，`presented` 持续增长。
      - 平板：持续 `replica tc rx … playing=1`，25 fps，无 `加入房间被拒绝`。
- 验证：三方同轮同素材，eos 连续切换 ≥ 3 轮已达成。
