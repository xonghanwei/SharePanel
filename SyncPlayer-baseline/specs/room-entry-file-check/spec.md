# 进房前置文件检查（Room Entry File Check）

## 1. 约定

主播（Host）与分播（Replica）在**进入房间之前**必须先完成素材文件检查。文件下载属于客户端的全局素材同步，**不属于房间内处理**；除非未来定义“每个房间素材不同”，否则素材库与房间解耦。

进房条件（唯一入口约束）：

1. 本地已有完整素材文件（清单命中 + 尺寸校验通过）→ **直接进房**。
2. 本地文件不完整 → 先完成全部素材同步（下载/本地复制/校验），**全部就绪后才进房**。
3. 文件未就绪期间：不 Join、不接收 `Prepare`、不起播、不自动选播。

## 2. 客户端状态机

新增起始状态 `StartupPhase`：

| 状态 | 含义 | 行为 |
| --- | --- | --- |
| `FileCheck` | 起始状态，检查本地清单文件 | 命中且尺寸正确 → `InRoom`；缺文件 → `FileSync` |
| `FileSync` | 全局素材同步中（尚未进房） | 文件通道以 `roomId=0` 同步身份拉清单/下载；完成→`InRoom` |
| `InRoom` | 文件全部就绪，允许进房 | 发起/恢复控制连接，允许 `Prepare`、选播、起播 |

进入 `InRoom` 时调用 `PlaybackController::setAdmissionOpen(true)`；处于 `FileSync` 时保持关闭，SDK 将 `Prepare` 挂起为 `deferredPrepare_`，准入打开后重放最新一轮。

## 3. 时序

```
启动
  └─ FileCheck：读取本地 fileserver-manifest.json，逐项 lookup（存在 + 尺寸）
       ├─ 全部命中 ──────────────► 直接 Join（控制通道）
       └─ 有缺失
            └─ 文件通道以 roomId=0 / 独立 sessionId 连接
                 └─ MaterialListRequest → 分页清单
                      └─ 缺失素材：远程下载或本地源目录复制（启动即开始）
                           └─ 全部 Ready
                                └─ 发起 Join → Ready → InRoom
```

关键点：素材同步先于 Join，房间会话建立时文件已经是完整状态，避免“进房后才开始下载”导致的轮间迟到/掉帧。

## 4. 协议与文件通道

- 同步身份：`AuthBlock { roomId = 0, role, sessionId = newGuid(), token = 0 }`。
- 服务端 `FileTransferServer` 在 `roomId==0` 且 `sessionId` 非空时保留该会话号。
- 服务端 `ServerCore` 以 `sessionId → connectionId` 记录同步连接；`roomId==0` 的文件回程（`MaterialList` / `MaterialData` / 操作结果）直接发回该文件连接，不依赖房间会话。
- `roomId==0` 的清单请求不受房内刷新节流（`listRefreshGuard`）限制。
- 进房后文件通道切换到真实会话身份（`roomId/token`），房间内刷新/点选走原有会话路由。
- 后续将 fileserver 拆为独立进程时，该同步链路仍然成立：客户端只需要文件服务地址与同步身份，不依赖房间服务。

## 5. 文件判定与重试

- 本地判定：`FileClient::lookup(spec, path)`，按素材清单逐项校验文件存在与大小。
- 本地源目录已有同名同大小文件：也纳入启动阶段复制入缓存，不再推迟到 `Prepare`/轮间。
- 同步期间清单项状态：
  - 已在缓存 → `Ready`
  - 后台传输中 → `Downloading`（进度）
  - 本地源文件待复制 → `Downloading`（0%）
  - 下载失败 → `Error`；启动检查每 10 秒重拉一次清单并重新排队。
- 进房连接失败：每 3 秒重试，不因连接失败回退文件状态。

## 6. 涉及代码

- `player/src/PlayerRuntime.cpp`
  - `PlayerRuntime::start()`：`FileCheck` 起始状态、`roomId=0` 同步身份、按检查结果决定是否立即 Join。
  - `PlayerRuntime::localLibraryComplete()`：本地清单文件校验。
  - `PlayerRuntime::pumpMaterialStartupCheck()`：同步进度、全部就绪后 Join + 打开准入。
- `player/src/QtMultimediaPlayerRuntime.cpp`（Android/桌面 Qt Multimedia）
  - 同一状态机与进房条件；文件通道在 Join 前以 `roomId=0` 同步，全部就绪后再连接。
- `sdk/src/PlaybackController.cpp`：`setAdmissionOpen`，`Prepare` 挂起/重放。
- `fileserver/src/FileClient.cpp`：本地源文件启动即复制、后台传输本地/远程分流、源文件待复制状态。
- `server/core/ServerCore.cpp`：`roomId==0` 文件回程路由与连接映射清理。
- `server/src/transport/FileTransferServer.cpp`：保留 `roomId==0` + 非空 `sessionId` 的同步身份。
- `fileserver/src/FileServer.cpp`：`roomId==0` 跳过房内刷新节流。

## 7. 验收

1. 冷缓存 + 无本地源目录：日志顺序为「启动检查：本地素材不完整」→「syncing N changed material(s)」→「启动检查完成」→「连接状态变更：Connecting/Handshaking/Ready」。Join 必须晚于同步完成。
2. 本地缓存完整：启动即输出「启动检查：本地素材齐全，直接进房」，随后立即 Join，无额外下载。
3. 同步阶段服务端日志应出现文件通道的清单/分块请求，且控制通道尚未 Join。
