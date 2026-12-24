# Sync-Lock 播放规范（Sync-Lock Playback Spec）

## 1. 范围与模式开关

- 模式开关：服务端 `SP_SYNC_STRICTNESS=1`（默认）。非 0 即 Sync-Lock，0 为 Follow。
- Sync-Lock 核心特征：
  - 单个房间由**主播（Host）唯一**驱动，分播（Replica）只跟随；
  - 采用 `Prepare → Ready → Loaded → Scheduled → Playing` 的严格轮次；
  - 不用 Follow 的 `Stopped` 屏障与轮间窗口，轮末由服务端“停播收尾”推进状态机；
  - 房间控制指令按 `controlRev` 严格单调应用，重复/过期指令丢弃。
- 相关规范：[进房前置文件检查](../room-entry-file-check/spec.md)。

### 1.1 核心规则（不可违背）

| # | 规则 | 实现机制 |
| --- | --- | --- |
| R1 | 分播只能在主播进房后进入 | `isRoomOpen`/`replicaJoinCheck`/`findOpenRoomForReplica` 均要求 `hasHost()`；无主播拒绝并进入 3 s 走廊轮询 |
| R2 | 主播起播前，分播要先同步素材 | Prepare 广播 → 各端下载/打开素材 → Ready；起播闸门收集 Ready（等待有上限，超时后按已就绪集合起播） |
| R3 | 主播起播后入房：先同步素材，再按同步帧播放 | 分播绑定后补发当前轮 Prepare（位置=当下播放位置）+ 带位置 Play；加载完成后 seek 到同步帧起播 |
| R4 | 播放 / 暂停 / 停止 / 换素材全链路同步 | 均由主播驱动，服务端以严格单调 `controlRev` 广播控制事件；分播只执行不发起 |
| R5 | 同步帧允许多次矫正 | 以**关键帧 + 帧数**为第一依据（时间码仅用于换算），小偏差按帧微调、跨关键帧回退重解码，多次收敛到同一帧序号 |
| R6 | 不要求同时开始，必须同时结束 | 分播任意时刻入房，按主播当前帧追赶即可，不要求同一起播时刻；本轮结束统一以主播 EOS + 服务端 Stop 为准，各端同时结束，分播本地 EOF 不触发房间级结束（越过片尾只做重同步） |

### 1.2 与 Follow 模式的关系（同构，核心不同）

两种模式各有“手动播放 / 自动播放”两个播放模式：

- **手动播放**：每轮由主播发起（选素材 / 按播放），服务端准备完成后统一起播。
- **自动播放**：`autoPlay=true`，轮末按播放列表自动准备并起播；自动播放模式下禁止手动切素材。

四个组合逐项对比：

| 阶段 | Follow·手动 | Follow·自动 | Sync-Lock·手动 | Sync-Lock·自动 |
| --- | --- | --- | --- | --- |
| 轮次触发 | 主播逐轮点起播（`manualStart`，全员 Ready 才允许） | 就绪即自动起播，轮末自动推进 | 主播手动发起本轮，准备完成后统一起播 | 轮末自动准备并起播下一项 |
| 分播进房 | 仅首窗（起播前）或轮间窗口 | 仅首窗（起播前），无轮间窗口 | **任意时刻**（主播在房 + 有空位） | 同左 |
| 第二主播进占用房 | 拒绝；客户端改投无主播空房并轮询 | 同 | 同 | 同 |
| 进房文件检查 | 未下载完不进房 | 同 | 同（含重连、被踢后回房路径） | 同 |
| Prepare | 首窗下发；轮间重建 | 首窗下发 | 每轮自动 Prepare；中途入房补发当前轮（位置=当下播放位置） | 同左 |
| Ready 收集 | 全员（含主播）Ready；回执重问 3 次，超时踢人 | 同 | 按 `expectedSessions` 收集；闸门最多再等约 2 s，超时按已就绪集合起播 | 同左 |
| 起播位置 | 轮次起点 | 轮次起点 | 轮次起点；迟到入房取主播当前位置 | 同左 |
| 播放中 seek | **禁止**，必须完整播完 | 同 | **允许**（入房对齐、漂移纠偏），可多次矫正 | 同左 |
| 暂停 / 恢复 | 支持，统一时刻恢复 | 同 | 同 | 同 |
| 停止（主播） | 广播 Stop，等全部 Stopped 回执 | 同 | tracked Stop → 停播收尾到 Idle | 同左 |
| 播完 → 下一轮 | Stopped 屏障 → 轮间窗口（可进房/换房）→ 主播手动再起播 | Stopped 屏障 → 直接自动下一轮（无轮间窗口） | Stop → `finishServerStop` → Idle → 自动准备，等主播发起 | Stop → `finishServerStop` → Idle → 自动准备并起播（约 300 ms） |
| 手动切素材 | 起播前允许；轮间窗口允许；播放中禁止 | 自动播放恒禁止 | 播放中触发停播→延时重 Prepare；空闲可切 | 自动播放恒禁止 |
| 换房 | 主播禁止；分播仅 Idle/轮间窗口 | 主播禁止；分播仅 Idle | 播放中禁止；其余阶段允许，目标房须有主播 | 同左 |
| 素材刷新 | 不打断当前轮，下一轮生效 | 同 | 同 | 同 |
| 出房 / 解散 | 主播离开即解散；分播保留连接、3 s 轮询 | 同 | 同 | 同 |
| 心跳 / 断线 | 3 s 心跳、9 轮无响应判死机 | 同 | 同 | 同 |
| **核心语义** | 同步播放 + 同帧播放（不可 seek、必须播完） | 同 | **同步帧**：不管何时入房，分播必须与主播同帧；不要求同时开始，必须同时结束 | 同左 |

共同基础（四个组合一致）：固定房间与管家、会话/房间分层、准入与文件检查、Prepare/Ready、统一服务端时钟域、严格单调 `controlRev`、时间码与帧身份、镜像时间码、主播离开解散、3 s 走廊轮询。

四个组合的差异只来自两条轴：

- **模式轴**（Follow vs Sync-Lock）：入房时机、seek 策略、轮末收尾（Stopped 屏障/轮间窗口 vs 停播收尾）。
- **播放模式轴**（手动 vs 自动）：轮次触发方式与手动切素材的允许范围；Sync-Lock 的两种播放模式都保留“任意时刻入房 + 同步帧追赶”。

## 2. 角色与房间准入

| 角色 | 约定 |
| --- | --- |
| Host（主播） | 每个房间唯一；负责选播放列表、起播、暂停、停止；上报 10 Hz 播放快照与 20 Hz 时间码 |
| Replica（分播） | 不下发控制；执行 Prepare / Play / Pause / Stop，并做同帧纠偏 |

准入规则：

1. 房间开放以“主播在房”为准，Follow / Sync-Lock 一致（`ServerRoomCatalog::isRoomOpen`）。
2. **没主播，分播不能入房**；有主播时，分播可在任意时刻入房（播放中、暂停中均可），仅受空位上限约束。
3. 主播与分播进房前都必须完成本地素材文件检查（见进房前置文件检查规范）；文件未就绪只建文件通道、不 Join。
4. 分播被拒/被踢出房间后**不视为断线**：连接保留，进入会话层走廊，每 3 s 轮询开放房间，由服务端推送 `JoinReply` 自动回房。
5. 分播在某一轮中途入房：服务端补发当前轮的 Prepare（`startPositionUs` 取当前播放位置），播放中再补发一条带位置的 Play；分播加载完成后 **seek 到同步帧并起播**。
6. 容量：房间数上限 4（`maxRooms`）；每房只限制总人数（含主播），与 Follow 共用同一套人数配置，分播不占用额外的“分播槽位”配额。
7. 主播进已被占用的房间：客户端自动改为“服务端自动分房”，每 3 s 轮询无主播的空房，不无限重试同一房间。

### 2.1 房间生命周期（固定房间）

- **启动即创建**：服务端按配置的房间全集（默认 `1..maxRooms`，上限 4）一次性创建房间与管家；房号与房间 GUID 在创建时固定。
- **运行期不新建、不销毁**：`SP_ROOM_RUNTIME_CREATE=false`（默认）时查不到即 `RoomNotFound`；房间对象只在服务关闭时解绑，运行期不回收。
- **分层职责**：
  - 会话层（`ServerSessionService`）：连接、心跳、入房/切房作业、走廊 3 s 轮询；
  - 房间层（`ServerRoomCatalog`）：准入判定、轮次推进、控制事件广播、目录级轮次缓存；
  - 房间（`RoomActor` / `RoomState`）：阶段、播放位置、成员 Ready 集合、epoch / controlRev；
  - 管家（`ServerRoomManager`）：会话绑定、镜像、计时器、槽位、房间转空初始化。
- **解散 ≠ 销毁**：主播离开/断线/心跳超时 → 踢出全部分播并释放绑定；成员清零后执行一次全量初始化（`resetRoom()` 保留 epoch，清空播放状态、镜像、计时器、槽位、Ready/Stopped 集合），并清理目录层该房的轮次缓存。房号、房间 GUID、管家对象全部保留，新主播可立即入房。

## 3. 房间状态机

| 相位 | 含义 | 进入条件 / 迁移 |
| --- | --- | --- |
| `Idle` | 无进行中的一轮 | 初始；停播收尾；房间解散重置 |
| `Preparing` | 已下发 Prepare，等待目标端 Ready | 主播入房后的自动准备；待播列表变化；轮末换轮 |
| `Loaded` | 目标端全部 Ready | 目标端 Ready 齐 |
| `Scheduled` | 已排定起播时刻 | 起播闸门打开（准时或等待就绪超时） |
| `Playing` | 播放中 | Play 提交 |
| `Paused` | 暂停 | 主播 Pause；或主播在 Stop 后上报 playing=false |

不变量：

- `controlRev` 严格单调递增；房间侧 Stop 广播占用一个修订号后，停播收尾必须把房间修订推进到同一值（`RoomStateMachine::finishServerStop`）。
- 房间重置（主播离开解散）时必须保留任期 `epoch`，否则后续 CAS 会以更低任期写入并触发 `stepDown`，房间永久不可入。
- Ready 集合按本轮的 `expectedSessions` 统计；中途入房的分播不计入本轮起播判定。

## 4. 状态机时序图

```mermaid
sequenceDiagram
    autonumber
    participant H as 主播
    participant S as 服务端（RoomStateMachine）
    participant R as 分播

    Note over S: Phase = Idle
    H->>S: Join(room)
    S-->>H: JoinReply(sessionId, token)
    R->>S: Join(room)（主播在房，任意时刻可进）
    S-->>R: JoinReply
    Note over S,R: 若在 Playing/Paused 中途入房：补发当前轮 Prepare + Play（带位置），加载后 seek 到同步帧
    Note over S: Idle → Preparing（自动准备）
    S->>H: Prepare(playbackId=1)
    S->>R: Prepare(playbackId=1)
    H-->>S: Ready
    R-->>S: Ready
    Note over S: Preparing → Loaded → Scheduled
    S->>H: ControlEvent(Play, rev=N, startAtServerMonoUs)
    S->>R: ControlEvent(Play, rev=N, startAtServerMonoUs)
    Note over S: Phase = Playing
    H->>S: HostPlaybackSnapshot(10Hz) / Timecode(20Hz)
    S->>R: 时间码中继 + 镜像时间码(5Hz，逐轮重锚)
    H->>S: Pause
    S->>R: ControlEvent(Pause, rev=N+1)
    Note over S: Phase = Paused
    H->>S: Play
    S->>R: ControlEvent(Play, rev=N+2)
    Note over S: Phase = Playing
    H->>S: PlaybackFinished(EOS)
    S->>H: ControlEvent(Stop, rev=M)
    S->>R: ControlEvent(Stop, rev=M)
    Note over S: 主播上报 playing=false → Paused<br/>停播收尾 finishServerStop → Idle（rev 对齐）
    Note over S: Idle → Preparing：自动准备下一轮（playbackId+1）
    H-xS: 主播离开 / 断线 / 心跳超时
    Note over S: 解散房间：踢出分播、清空绑定、resetRoom（保留 epoch）
    S->>R: SessionKicked(reason=2)（连接保留）
    R->>S: 每 3s 轮询 Join（无主播被拒，等待新主播）
```

## 5. 进房（Join）

主播：

1. 客户端完成启动文件检查 → Join。
2. 服务端校验角色、同房间主播唯一、容量；绑定成功即 `hostBound_=true`，房间对外开放。
3. 主播完成素材同步后自动选播放列表并进入 Prepare。

分播：

1. 完成启动文件检查 → Join。
2. 服务端校验：`isRoomOpen(主播在房)`、空位；通过后绑定并返回 `JoinReply`。
3. 被拒（无主播/满房）→ 连接保留，进入会话层走廊，每 3 s 轮询；房间开放后服务端推送 `JoinReply`。
4. 中途入房：服务端在绑定后补发当前轮 Prepare（位置=当前播放位置）与 Play（位置=当前播放位置），加载完成后 seek 到同步帧起播。
5. 第二主播进已被占用的房间：客户端自动改为自动分房（roomId=0）并每 3 s 轮询无主播的空房。

## 6. 加载素材（Prepare → Ready）

1. 服务端按“待播列表 + 当前索引”生成 Prepare（`playbackId` 递增，携带 epoch、目标位置与播放列表信息），广播房内全部端。
2. 客户端收到 Prepare：文件就绪则打开/取首帧并回 Ready；文件缺失则推迟 Prepare（准入关闭），下载完成后自动就绪。
3. 服务端按 `expectedSessions` 收集 Ready；齐则 `Loaded`，否则等到起播闸门超时后按已就绪集合起播（日志 `ready=N expected=M`）。
4. 中途入房的分播不阻塞本轮 Ready 判定。

### 6.1 分播入房后、主播起播前的素材同步与帧矫正

前置：分播已通过“主播在房 + 文件检查完成”的准入；房间处于 Preparing（尚未起播）。

1. **补发当前轮 Prepare**：分播绑定成功后，服务端向该会话单播当前轮 Prepare（`startPositionUs` 取本轮起播位置，通常为 0），并携带 epoch、`playbackId`、播放列表修订与索引。
2. **本地素材核对**：分播用 Prepare 的素材 ID/哈希与本地库比对：
   - 已存在且完整 → 直接打开素材；
   - 缺失/损坏 → 通过文件通道下载，Prepare 挂起（准入关闭）；下载按 500 ms 间隔重试，最多 120 次（约 60 s），超时上报加载失败。
3. **预热取首帧**：素材打开后定位到 `startPositionUs`，解码出首帧并缓存；首帧就绪后向服务端上报 Ready（携带 `playbackId`、epoch、会话身份）。
4. **Ready 收集与起播闸门**：服务端按本轮 `expectedSessions` 收集 Ready，齐则 `Loaded`；到起播时刻下发 Play（`controlRev` 严格 +1，携带 `startAtServerMonoUs` 与目标位置）。
5. **按时起播**：分播把 `startAtServerMonoUs` 换算为本地单调时钟：
   - 未到点 → 进入 PendingStart，到点从目标位置起播；
   - 已过点（迟到）→ 目标位置 + 迟到量，seek 到该内容位置后起播；迟到量超过调度超时（2 s）则按“已起播”直接对齐当下位置。
6. **起播前的帧对齐依据**：同一目标位置 + 同一服务端起播时刻，并且都从“包含目标位置的最近关键帧”起逐帧解码，保证各端落在同一帧序号；首帧就绪前收到的 Play 不会丢弃，而是转为 PendingStart，Ready 后补起播。

起播后的持续帧矫正（同样适用于中途入房、暂停恢复）。同步的主依据是**关键帧 + 帧数**，时间码只用于换算目标帧、判断超前/落后：

| 偏差（按帧计） | 动作 |
| --- | --- |
| 0 帧 | 视为同步，清零连续计数 |
| 1 ~ 15 帧 | 丢帧/补帧：按 1.0±0.25 速率微调主时钟（每拍最多 3 帧，200 ms 限流一次），分多步收敛，不冲刷解码管线 |
| 超过 15 帧（≈0.5 s）或跨关键帧 | `seekExact` 到“关键帧 + N × 帧时长”的目标帧；2 s 冷却，避免精确 seek 反复冲刷 |

- 为什么小偏差不 seek：Android MediaCodec 单次精确 seek 需 0.4 s 以上（大 GOP 更久），
  若按帧差频繁 seek，会形成“seek → 掉帧 → 偏差更大 → 再 seek”的雪崩，呈现帧率跌到个位数。
  因此只有超过 0.5 s 的大偏差（多为中途入房/解码卡顿）才做精确定位。

- 帧身份：`(playbackId, keyframePtsUs, frameIndexFromKeyframe)`；`nextKeyframeUs` 给出关键帧边界，`lastFramePtsUs` 与 `presentedFrames` 用于核对帧数。
- `expected`：由主播帧序号（关键帧 pts + 帧数）换算出的目标帧序号；时间码只用于把主播内容轴映射到本地时钟。
- `actual`：分播当前呈现帧的帧序号，由“关键帧 pts + 已解码帧数”得出，不用播放器时间近似。
- 定位一律“seek 到关键帧 + 逐帧解码到目标帧”，禁止只按时间 seek 的模糊定位；跨关键帧纠偏必须重新解码，帧数必须精确。
- **seek 规则（与 Follow 一致）**：目标位置 = 时间码换算位置，再按**帧数**量化到帧边界（`keyframePtsUs + N × 帧时长`，N 为目标帧序号）；起播调用 `start(positionUs, startAtServerMonoUs)`，纠偏/入房调用 `seekExact(positionUs)`。禁止使用非精确 `seek`——它会退回关键帧再追帧，大 GOP 下固定落后，无法保证同帧。
- **实现与兜底**：帧时长由主播时间码连续采样学习（`Δpts / ΔpresentedFrames`，限定 5~100 ms，指数平滑，换轮重置）；帧时长未知或缺帧 pts 时，自动回退到“帧 pts + 呈现后流逝”的时间轴阈值纠偏，不阻塞播放。
- 矫正可反复执行，直到帧序号完全一致，即“同步帧可分多次矫正”。

#### 6.1.1 端到端时序（入房 → 素材同步 → 起播 → 同步帧 → 结束）

```mermaid
sequenceDiagram
    autonumber
    participant R as 分播 SDK
    participant FC as 素材库/文件通道
    participant PL as 分播播放引擎
    participant SS as 会话层
    participant SC as 房间层/管家
    participant H as 主播

    Note over R: 启动检查：本地素材清单完整才允许 Join
    R->>SS: Join(roomId, role=Replica, token)
    SS->>SC: isRoomOpen(主播在房) + 容量校验
    alt 无主播或满房
        SS-->>R: JoinRejected(reason)
        Note over R,SS: 连接保留，走廊每 3s 轮询；房间开放后服务端推送 JoinReply
    else 准入通过
        SS->>SC: bindSession(sessionId, endpointGuid)
        SS-->>R: JoinReply(sessionId, token)
        SS-->>R: RoomSnapshot(phase, playbackId, controlRev, positionUs, nextKeyframeUs)
    end

    Note over SC: Phase=Preparing，已缓存当前轮 Prepare
    SC->>R: Prepare(epoch, playbackId, materialId/hash, playlistRevision/index, startPositionUs, syncStrictness=1)
    R->>FC: 按 materialHash 校验素材
    alt 素材缺失或哈希不匹配
        loop 每 500ms 重试，最多 120 次
            R->>FC: 请求下载(materialId)
            FC-->>R: 下载进度/完成
        end
        Note over R: 约 60s 仍未完成 → Ready(ready=false)，等下一轮 Prepare
    end
    R->>PL: open(materialId, startPositionUs)
    PL-->>R: 首帧就绪(firstFrame=true)
    R->>SS: Ready(epoch, playbackId, materialHash, ready=true)
    SS->>SC: 汇总 Ready（expectedSessions）
    Note over SC: Ready 齐 → Loaded → Scheduled
    Note over SC: 起播闸门最多再等约 2s，超时按已就绪集合起播
    alt 自动播放（主播 autoPlay=true）
        SC->>H: ControlEvent(Play, rev=N, startAtServerMonoUs, value=target)
        SC->>R: ControlEvent(Play, rev=N, startAtServerMonoUs, value=target)
    else 手动播放（主播 autoPlay=false）：闸门不自动起播
        Note over SC: 房间停在 Loaded，等待主播发起
        H->>SC: HostCommand(Play)（Loaded → Playing）
        SC->>H: HostCommandResult(committed, rev=N)
        SC->>R: ControlEvent(Play, rev=N, value=target)
    end

    R->>R: 将 startAtServerMonoUs 换算到本地单调时钟
    alt 未到起播时刻
        R->>R: PendingStart(target)，到点起播
    else 已过起播时刻（迟到入房/起播慢）
        R->>R: target = target + (now - startAt)，立即 seek
    end
    R->>PL: 定位关键帧 + 逐帧解码到 target 帧 + play()
    PL-->>R: 首帧呈现(lastFramePtsUs, lastFramePresentUs)

    H->>SC: HostPlaybackSnapshot(10Hz) + Timecode(20Hz)
    SC-->>R: 主播时间码中继(20Hz) + 镜像时间码(5Hz)
    loop 每拍纠偏（以关键帧 + 帧数为准）
        R->>PL: status()
        alt 帧序号完全一致
            Note over R: 视为同步，清零连续计数
        else 偏差 1~15 帧
            R->>PL: 时钟微调（≤3 帧/拍，200ms 限流）
        else 偏差超过 15 帧或跨关键帧
            R->>PL: seekExact 到关键帧 + 帧序号（2s 冷却）
            Note over R: 精确 seek 单次 0.4s+，严格限流
        end
    end
    opt 主播暂停/恢复
        H->>SC: HostCommand(Pause)
        SC->>R: ControlEvent(Pause, rev=N+1)
        R->>PL: pause()（时间码冻结，不纠偏）
        H->>SC: HostCommand(Play)
        SC->>R: ControlEvent(Play, rev=N+2, startAtServerMonoUs)
        R->>PL: 恢复播放，回到纠偏循环
    end

    Note over H,SC: 本轮结束：只有主播 EOS 触发，必须同时结束
    H->>SC: PlaybackFinished
    SC->>H: ControlEvent(Stop, rev=M)
    SC->>R: ControlEvent(Stop, rev=M)
    R->>PL: stop()（与主播同一时刻停止）
    opt 分播本地提前 EOF（越过片尾）
        Note over R: 不结束本轮，也不上报结束
        R->>R: 重同步一次（endResyncPlaybackId 去重）→ 回到主播当前帧
    end
    Note over SC: tracked Stop → 停播收尾 → Idle → 自动准备下一轮（playbackId+1）
    Note over R: 分播不发送 PlaybackFinished；下一轮 Prepare 到达后重新 Ready
```

#### 6.1.1b 中途入房（房间已在播放，不要求同时开始）

```mermaid
sequenceDiagram
    autonumber
    participant R as 分播 SDK
    participant FC as 素材库/文件通道
    participant PL as 分播播放引擎
    participant SS as 会话层
    participant SC as 房间层/管家
    participant H as 主播

    Note over R: 房间处于 Playing，任何时刻都可入房（主播在房 + 有空位）
    R->>SS: Join(roomId, role=Replica, token)
    SS->>SC: 准入校验（有主播、有容量）
    SS-->>R: JoinReply(sessionId, token)
    SS-->>R: RoomSnapshot(Phase=Playing, playbackId, controlRev, positionUs)
    Note over SC: 本轮已在播放，补发当前轮信息
    SC->>R: Prepare(本轮, startPositionUs = 主播当前播放位置)
    alt 素材缺失或哈希不匹配
        loop 每 500ms 重试，最多 120 次
            R->>FC: 请求下载(materialId)
            FC-->>R: 下载进度/完成
        end
    end
    R->>PL: open(materialId) + seek(startPositionUs)
    PL-->>R: 首帧就绪(firstFrame=true)
    R->>SS: Ready(epoch, playbackId, materialHash, ready=true)
    SC->>R: ControlEvent(Play, rev=controlRev, value=startPositionUs, startAtServerMonoUs=now)
    R->>PL: 定位关键帧 + 按到达延迟逐帧解码到目标帧 + play()
    Note over R: 不参与统一起播排程，直接追到主播当前帧

    loop 每拍纠偏（以关键帧 + 帧数为准）
        R->>PL: status()
        alt 帧序号完全一致
            Note over R: 视为同步
        else 偏差 1~15 帧
            R->>PL: 时钟微调（≤3 帧/拍）
        else 偏差超过 15 帧或跨关键帧
            R->>PL: seekExact 到关键帧 + 帧序号（2s 冷却）
        end
    end

    Note over H,SC: 结束规则不变：只有主播 EOS 触发 Stop
    H->>SC: PlaybackFinished
    SC->>R: ControlEvent(Stop, rev=M)
    R->>PL: stop()（与主播同一时刻停止）
    opt 分播本地提前 EOF（越过片尾）
        R->>R: 不结束本轮，只重同步一次回到主播当前帧
    end
    Note over SC: 停播收尾 → Idle → 下一轮
```

#### 6.1.2 关键消息与字段

| 消息 | 方向 | 关键字段 | 用途 |
| --- | --- | --- | --- |
| Prepare | 服务端 → 端 | `epoch`、`playbackId`、`materialId/hash`、`playlistRevision/index`、`startPositionUs`、`syncStrictness` | 指定本轮素材与起播位置 |
| Ready | 端 → 服务端 | `auth`、`epoch`、`playbackId`、`materialHash`、`ready` | 素材+首帧就绪回执 |
| RoomSnapshot | 服务端 → 端 | `phase`、`playbackId`、`controlRev`、`positionUs`、`nextKeyframeUs`、`playlistIndex` | 入房即对齐轮次与游标 |
| ControlEvent(Play) | 服务端 → 端 | `controlRev`、`startAtServerMonoUs`、`value`（目标位置） | 统一起播/恢复 |
| Timecode | 主播经服务端 → 分播 | `sampleSeq`、`serverMonoUs`、`positionUs`、`playing`、`nextKeyframeUs`、`lastFramePtsUs`、`lastFramePresentServerUs`、`presented/droppedFrames` | 帧身份与纠偏依据 |

#### 6.1.3 客户端阶段与各阶段的帧对齐依据

| 阶段 | 进入条件 | 帧对齐依据 |
| --- | --- | --- |
| Loading | 收到 Prepare，素材下载/打开中 | 无（仅准备第一帧） |
| Ready | 首帧解码完成并缓存 | 定位 `startPositionUs` |
| PendingStart | 已收到 Play 但未到 `startAtServerMonoUs` | 本地时钟到点，从目标位置起播 |
| Playing（起播瞬间） | 到点或迟到 seek 完成 | 同一 `startAtServerMonoUs` + 同一目标位置 → 同一帧序号 |
| Playing（稳态） | 主播时间码持续到达 | 关键帧 + 帧序号优先（时间码辅助换算），按 6.1 阈值表多步收敛 |
| 结束 | 收到 Stop（仅主播 EOS 触发） | 全部端按同一 Stop 停止；分播本地 EOF 只重同步，不结束本轮 |

- 起播前主播尚未播放，没有时间码；此时对齐完全依赖“统一起播时刻 + 统一目标位置”。
- 主播起播后第一帧时间码到达即进入稳态矫正；迟到入房的分播先按“目标位置 + 迟到量”粗对齐，再由时间码精调。
- 暂停期间时间码冻结、不矫正；恢复播放后沿用 Play → 稳态矫正路径。
- 手动播放：起播由主播 Play 发起，**不要求同时开始**（迟入房按当前帧追赶）；但**必须同时结束**（主播 EOS → 服务端 Stop 广播到全部端）。

#### 6.1.4 失败与重试

| 场景 | 处理 |
| --- | --- |
| 素材下载超时（约 60 s） | 上报加载失败，等下一轮 Prepare 重试 |
| 首帧/引擎进入 Error/Stopped | 重新预热；仍失败则清理缓存重下 |
| 调度过期（超过 2 s） | 按“已起播”处理，直接对齐当下位置 |
| seek 后未稳定 | 300 ms 冷静期内不纠偏；3 s 超时后重试，必要时触发结束重同步（2 s 重试） |

## 7. 准备播放（Scheduled → Play）

1. 起播闸门打开后下发 Play，携带服务端单调时钟起播时刻 `startAtServerMonoUs`。
2. 各端按本地时钟偏移换算开播时刻；已过点则换算迟到量并 seek 到目标内容位置。
3. 主播自身 Play 经 HostCommand 提交，房间修订号 +1 并广播 ControlEvent(Play)；分播同修订号应用。
4. 三端在统一服务端时间轴上同帧起播，不要求设备时钟一致。
5. 手动播放（主播 `autoPlay=false`）：起播闸门不自动广播 Play，房间停在已就绪的轮次；主播按播放后，Play 从 Loaded 进入 Playing 并广播给分播。自动播放（`autoPlay=true`）由闸门在编排时刻自动起播。

## 8. 素材播放（Playing）

1. 主播上报 10 Hz 快照与 20 Hz 时间码（含帧 pts）。
2. 服务端向分播中继主播时间码；同时维护 5 Hz 服务端镜像时间码。
3. 镜像时间码锚点必须跟随主播快照/时间码，且**每轮重锚**；否则会从首轮锚点外推出假位置。
4. 分播纠偏优先级：最近帧 pts + 呈现后经过时间（帧身份）> 位置 + 经过时间（时钟推算）；小偏差平滑微调，大偏差 seek。
5. 控制指令按 `controlRev` 应用；`rev ≤ appliedRev` 丢弃；Stop 幂等。

## 9. 素材暂停（Paused）

1. 主播 Pause → HostCommand 提交 → 相位 `Paused`、`playing=false`，广播 ControlEvent(Pause)（新修订号）。
2. 分播停在当前内容位置、停止渲染；不退出房间、不释放素材。
3. 恢复：主播 Play → 新修订号与起播时刻，分播同帧恢复。
4. 暂停期间保持成员与当前 `playbackId`，不换轮，直到 Play 恢复或 Stop。

## 10. 素材播完（EOS → 停播收尾 → 下一轮）

1. 主播上报 `PlaybackFinished`。
2. 服务端（Sync-Lock）下发 tracked `Stop`（新修订号），登记待切项（下一轮 Prepare，延迟停播引导时长，实测约 300 ms）。
3. 主播应用 Stop 后上报 playing=false，房间进入 `Paused`（正常中间态）。
4. 待切项到期且无在途 HostAck：执行停播收尾 `finishServerStop` → `Idle`，清空 Ready/Stopped 集合、位置归零、**推进 `controlRev`**。
5. 随即自动 `beginRound` 准备下一轮（playbackId+1）。
6. 待切项到期时若房间已无主播（已解散），直接作废，不为空房准备。
7. **同时结束**：本轮结束只由主播 EOS 触发（服务端 Stop 广播到全部端）；分播不向房间上报结束，本地提前 EOF（如越过片尾）只做一次重同步回到主播当前帧，不会结束本轮、也不会进入下一轮；各端在收到 Stop 的同一时刻停止。
7. 分播收到 Stop 停止渲染，收到下一轮 Prepare 后 Ready → Play。

## 11. 换房（Room Switch）

1. 客户端以新房间号重新 Join；服务端先释放原房间绑定，再按新房间规则准入。
2. Sync-Lock 换房目标同样要求“有主播”；目标房间未开放时换房被拒，客户端回走廊每 3 s 轮询。
3. 分播换房不影响原房间；主播换房等同离开原房间，原房间解散。
4. 换房期间清空本地播放状态，进新房间后按第 5~7 节重新加载与起播。

## 12. 出房与房间解散

| 事件 | 服务端行为 | 客户端表现 |
| --- | --- | --- |
| 分播主动离开 / 断线 | 释放该会话绑定，房间继续 | — |
| 分播心跳超时 | 只移除该分播 | 连接关闭，重连后按新会话进房 |
| 主播主动离开 / 断线 / 心跳超时 | 解散房间：踢出全部分播、清空绑定、`resetRoom()`（保留 epoch）、相位回 Idle | 分播收到 `SessionKicked(reason=2)`，连接保留，3 s 轮询；新主播入房后自动回房 |
| 主播被管理员踢出 | 关闭连接 | 主播按 3 s 重连，不自动回房 |

要点：房间解散 ≠ 断线。分播被解散时只回收房内绑定，连接保留并继续轮询。

## 13. 素材刷新

1. 服务端重扫素材目录 / 播放列表变化 → 生成新播放列表修订并广播。
2. 刷新不打断当前轮：当前 `playbackId` 继续播完，新列表从下一轮 Prepare 生效。
3. 客户端收到更新后经文件通道补下缺失文件；未下载完的端不完成进房，已进房的端对缺失素材推迟 Prepare，下载完成后自动 Ready。
4. 所有入房路径（首次、换房、重连、被踢后回房）均以文件检查完成为前提。

## 14. 关键不变量清单

1. 主播唯一；无主播则分播不入房；主播离开即解散。
2. 容量只限制每房总人数（与 Follow 共用配置），房间数上限 4；分播不占额外槽位。
3. `controlRev` 严格单调；Stop 占用修订号后收尾必须对齐，避免下一轮 Play 被丢弃。
4. 房间重置保留 `epoch`，避免 CAS 判定 NotLeader 与 `stepDown`。
5. 镜像时间码逐轮重锚并跟随主播快照。
6. 中途入房：补发当前轮 Prepare + Play（位置=当前播放位置），加载后 seek 到同步帧。
7. 被解散/被拒的分播保留连接，3 s 轮询重新请求入房；第二主播自动改投无主播的空房。
8. 起播以服务端时钟 `startAtServerMonoUs` 为准，迟到按内容位置换算。
9. 文件未就绪不进房；准入关闭期间 Prepare 挂起，就绪后重放。

## 15. 涉及代码

- 服务端
  - `server/src/servercatalog/ServerRoomCatalog.cpp`：准入（`isRoomOpen` / `replicaJoinCheck` / `findOpenRoomForReplica`）、自动准备与起播、待切项、停播收尾、解散后的待切项作废。
  - `server/src/servercatalog/ServerRoomManager.cpp`：绑定/释放、主播离开踢出分播、空房重置、镜像消息应用。
  - `server/src/servercatalog/RoomStateMachine.cpp`：相位迁移、`finishServerStop`、`resetRoom`（保留 epoch）。
  - `server/src/servercatalog/RoomMirror.h`：镜像时间码、逐轮重锚。
  - `server/src/servercatalog/RoomActor.cpp`：克隆-持久化-安装与提交发布。
  - `server/src/session/ServerSessionService.cpp`：入房作业与走廊轮询、房间解散通知（`SessionKicked reason=2`）、异常断线处理。
- 客户端
  - `sdk/src/synclock/SyncLockPlaybackSession.cpp`：控制指令应用、起播目标换算、时间码纠偏。
  - `player/src/PlayerRuntime.cpp`、`player/src/QtMultimediaPlayerRuntime.cpp`：启动文件检查、准入闸门、重连进房闸门。
  - `sdk/src/PlaybackController.cpp`：`setAdmissionOpen` 与 Prepare 挂起/重放。
