# 播放器分组服务器（拆分自 SyncPlayer Server）— 独立模块实施方案

> 版本：v1.7（2026-12-22）
> 架构决策：
> 1. **播放业务另建独立分组 `1002`**，与网关 `1001` 按分布式控制方式隔离；
> 2. **播放器统一接入 `SharePanelClientSdk`**，天然带 `BusinessPayload` 数据负荷；
> 3. **管理端 = 分组服务器**（即拆分出来的原 SyncPlayer Server），通过 `group_servers` 绑定提升；
> 4. **LightShowServer 是控制中心，不是播放器管理平台**，与主播播放器之间不可见，仅通过协议（设备地址）通知哪个分组、哪个主播放器工作。
> 独立目录：`D:\CodeBudd\SHarePanelPlayerGroupServer`
> 源文件：`D:\TraeCode\SyncPlayer`（**从当前工作目录复制**，禁止 `git archive HEAD`）
> 总架构不变：上层服务器 → 分组服务器 → 客户端。

---

## 1. 角色与边界定义

| 组件 | 定位 | 与分组的关系 |
|---|---|---|
| **本模块（管理端 = 分组服务器）** | 原 SyncPlayer Server 拆分后的独立进程，内嵌 SharePanel 分组服务器 SDK + SyncPlayer 同步仲裁核心 | 作为分组 `1002` 的**管理端角色**账号按 `group_servers` 绑定提升为分组服务器，负责组内同步仲裁与 JSON 数据负荷编解码 |
| **LightShowServer** | **控制中心**，不是播放器管理平台 | 与主播播放器**不可见**；仅通过协议设备地址（`groupId / primaryGuid`）通知哪个分组的哪个主播放器工作 |
| **播放器（SharePanelClientSdk）** | 分组内客户端，带数据负荷 | 由上层服务器鉴权并分发到本分组服务器；一个 `primary` 主播放器 + N 个同步分播 |
| **上层服务器 `sharepanel-node`** | 鉴权 / 分发 / 跨组路由 | 按管理端提升规则注册本模块为 `1002` 的分组服务器 |

> **术语澄清**：业务角色「管理端」在此处指的就是**分组服务器进程本身**（对应 `group_servers` 绑定），不是人工操作台或控制端；LightShowServer 只是外部控制中心。
> **主播/分播表达**：复用 `ClientAccountInfo::primary`（`GroupTypes.h:54`「A group allows at most one primary」）与 `peers.is_primary` / `group.auth.resp.primary`，每组最多一个主播放器，其余为同步分播。

### 1.1 分布式控制拓扑（独立分组）

分组的意义是把**不同设备域的包含关系与控制关系分开处理**。网关域与播放域各自独立分组、账号、绑定与分组服务器进程：

```text
                          ┌────────────────────────────────────────┐
                          │           sharepanel-node             │
                          │  (上层服务器：鉴权 / 分发 / 跨组路由)   │
                          └───┬────────────────────────────┬──────┘
                              │                            │
         1001 / web-gateway 绑定                1002 / player-gs-mgmt 绑定
        (现有网关管理平台链路不变)                (播放域独立分组)
                              │                            │
                              ▼                            ▼
               ┌──────────────────────────┐   ┌────────────────────────────────────┐
               │  网关管理平台内嵌分组服务器 │   │  SHarePanelPlayerGroupServer       │
               └───────────┬──────────────┘   │  ├─ SharePanel 分组服务器 SDK 内嵌   │
                           │                  │  │   (成员面 / 上行 / 转发规则)       │
                      网关 / 网关客户端         │  ├─ SyncPlayer 同步仲裁核心          │
                                              │  │   RoomPlaybackService+SessionSvc  │
   ┌──────────────────────┐                   │  └─ PlayerCommand JSON 编解码/仲裁    │
   │  LightShowServer     │                   └───────┬──────────────────────┬───────┘
   │  控制中心（非管理平台）│  设备地址协议            │                      │
   │  16 张 AV 卡片       │ ──(groupId/primaryGuid)──►  │ BusinessPayload(Json)│
   └──────────────────────┘  与主播播放器不可见         ▼                      ▼
                                         主播放器(primary) + 同步分播(secondary)
                                         均通过 SharePanelClientSdk 接入
```

每个分组内部维持「**唯一主播放器 + 多个同步分播**」的定义不变；控制关系只由本分组的分组服务器仲裁，不跨组直接控制设备。

### 1.2 注册方式与关键约束

与网关管理平台相同的注册链（见 `SHarePanelServer/docs/INTERMEDIATE_SERVER_DESIGN.md` §14.5）：

1. 为分组服务器进程在上层服务器数据库中创建**管理端角色**账号（`account / guid / password`）。
2. 在 `group_servers(group_id, account, guid, enabled, created_us)` 写入绑定。
3. 进程启动时调用 `SharePanelServerSdk::startIntermediateServer()`：
   - `centerAuthRole = ""`（不发送 `role=group_server`）
   - `uplinkEnabled = true`，`centerAccount / centerGuid / centerPassword`
   - `dispatchToken`、`centerClientHost`（客户端可达的 ingress 主机）
4. 上层服务器校验：**业务角色为 `管理端` + `(groupId, account, guid)` 命中 `group_servers` + 携带 `clientHost/clientPort/dispatchToken`** → 注册该连接为该分组的分组服务器。

> **分组决策（已定）**：`group_servers` 表定义了 `UNIQUE(group_id)` 与 `UNIQUE(guid)`，一个分组只能有一个提升的分组服务器。播放域**另建独立分组 `1002`**，与现有 `1001 / web-gateway` 并存，不替换原有绑定。
>
> 生产库已落地账号与绑定（先备份 `sharepanel_groups.sqlite3.bak-20261222-230739`，外键检查通过，实启验证通过）：
> - 分组：`group_id = 1002`，`group_account = player-gs-admin`，`display_name = PlayerGroupServer`
> - 分组服务器账号（管理端角色）：`player-gs-mgmt / guid-player-gs-mgmt / player-gs-secret`（`role_id = 2 / 管理端`）
> - 终端账号（终端角色）：`player-gs-term / guid-player-gs-term / player-gs-term-secret`（`role_id = 3 / 终端`）
> - 主播放器：`player-primary / guid-primary-player / player-primary-secret`（`role_id = 3 / 终端`，`group_role = 1`）
> - 同步分播：`player-replica-1 / guid-replica-1 / player-replica-1-secret`、`player-replica-2 / guid-replica-2 / player-replica-2-secret`（`role_id = 3 / 终端`，`group_role = 0`）
> - 绑定：`group_servers(1002, 'player-gs-mgmt', 'guid-player-gs-mgmt', 1, ...)`；`1001 / web-gateway` 保持不变

---

## 2. 独立目录与命名规范

### 2.1 目录结构（目标态）

```text
D:\CodeBudd\SHarePanelPlayerGroupServer\
├── config/
│   ├── player-group-server.example.json  # 房间管理端（分组服务器）账号/密码/guid 与端口配置
│   ├── player-primary.example.json       # 主播放器账号/密码/guid 配置
│   ├── player-replica-1.example.json     # 分播放器 1 配置
│   └── player-replica-2.example.json     # 分播放器 2 配置
├── docs/
│   └── PLAYER_GROUP_SERVER_PLAN.md       # 本方案文档
├── CMakeLists.txt                        # 顶层构建（独立目标前缀 spgs_）
├── core/                                 # 从 SyncPlayer/protocol + server 复制的原始文件
│   ├── CMakeLists.txt
│   ├── protocol/
│   │   ├── include/syncplayer/protocol/
│   │   └── src/
│   ├── include/syncplayer/               # room / session / storage / lighting / transport
│   └── src/                              # room / session / storage / lighting / transport
├── apps/
│   ├── player-group-server/
│   │   └── main.cpp                      # 分组服务器（房间管理）独立入口
│   └── sharepanel-player/
│       └── main.cpp                      # 主/分播放器统一入口（SharePanelClientSdk）
├── src/
│   ├── transport/                        # Qt6 / 纯 C++ 播放器面传输适配器（可选兼容）
│   ├── integration/                      # SharePanel 分组服务器 SDK 嵌入
│   ├── control/                          # PlayerCommand 模型、JSON 编解码与仲裁
│   └── player/                           # PlayerEndpoint（GroupRecoverySession 封装）
├── tests/                                # 基线单测 + 新模块单测 + 端到端测试
└── README.md                             # 启动参数与联调说明（步骤 6 产出）
```

### 2.2 命名隔离

| 项目 | 独立命名 | 说明 |
|---|---|---|
| 目录 | `SHarePanelPlayerGroupServer` | 与 `SHarePanelClient` 等同级独立目录 |
| 可执行 | `sharepanel-player-group-server` | 不与 `sharepanel-group-server` 混淆 |
| CMake 目标 | `spgs_protocol`、`spgs_room_core` … | 加 `spgs_` 前缀，避免与任何现有目标重名 |
| 环境变量 | `SHAREPANEL_PLAYER_GS_*` | 分组服务器 SDK 自身变量仍按 SDK 约定读取 |
| 代码命名空间 | 保留 `syncplayer::` | 源码原样复制，减少无谓重构；仅新增模块使用 `spgs::` |

### 2.3 复制范围

**保留（从当前工作目录原样复制）**：

- `protocol/CMakeLists.txt`、`protocol/include/`、`protocol/src/`
- `server/include/syncplayer/{room,session,storage,lighting,transport}/`
- `server/src/{room,session,storage,lighting,transport}/`
- `tests/unit/{protocol,room,session,storage,transport}/` 与 `tests/golden/protocol_frames.txt`
- `docs/protocol/`

**排除**：

- `server/lighting_ui/`（Qt5 Widgets 录制工作台 + ArtNet SDK + SuperPlayer Engine 强耦合）
- `server/app/main.cpp`（旧 `sp_server` 入口，由新独立入口替代）
- `server/src/transport/{QtTcpServer,QtConnection}.*`、`server/include/syncplayer/transport/{QtTcpServer,QtConnection}.h`（Qt5 专用，由新适配器替代）
- `player/`、`sdk/`、`tests/integration/`、`tests/unit/{player,lighting_ui,sdk}/`

> 复制完成后逐文件校验 SHA256，保证“拷贝原文件”无内容偏差；后续改动全部发生在新目录内，不影响 `D:\TraeCode\SyncPlayer`。

---

## 3. 分步实施计划

### 步骤 1：独立目录与原文件复制

- **目标**：建立独立目录，原样复制纯 C++ 核心与基线测试。
- **动作**：
  1. 建立 `core/protocol/`、`core/include/syncplayer/`、`core/src/`、`tests/`、`docs/`、`apps/player-group-server/`、`src/{transport,integration,control}/`。
  2. 从 `D:\TraeCode\SyncPlayer` 当前工作目录复制 §2.3「保留」清单。
  3. 用 SHA256 对全部复制文件与源文件做逐项比对。
- **验证/测试**：复制文件数一致，哈希全部一致，`core/` 内无 `lighting_ui/`、`player/` 文件。
- **产出**：可追溯的原始文件副本 + 校验记录。

### 步骤 2：核心库独立构建与基线单测

- **目标**：不依赖 Qt5，独立编译七个核心库并跑通原有单测，作为改动前的可信基线。
- **动作**：
  1. 编写顶层 `CMakeLists.txt` 与 `core/CMakeLists.txt`：C++17、目标统一 `spgs_` 前缀、`SPGS_WITH_SQLITE` 可选项、Qt 默认关闭。
  2. 编写 `tests/CMakeLists.txt`，接入 10 个纯 C++ 单测目标：
     `protocol_tests`、`room_tests`、`room_playback_tests`、`actor_tests`、`session_tests`、`transport_tests`、`store_tests`、`sqlite_store_tests`、`lighting_asset_tests`、`lighting_binding_tests`。
  3. 编译并运行 `ctest --output-on-failure`。
- **验证/测试**：10/10 测试目标编译成功且 `ctest` 全绿。
- **产出**：独立可构建的同步核心 + 基线测试结果。

### 步骤 3：独立进程入口与播放器数据面传输

- **目标**：新模块可作为独立进程监听播放器端口，驱动 `SessionService` + `RoomPlaybackService`。
- **动作**：
  1. 编写 `src/transport/` 传输适配器：socket 字节 → `Connection::feed()`、20ms `tick()`、`popFrame()` 写出，替代 Qt5 `QtTcpServer`（优先 Qt6 Core/Network，与本项目 SDK 一致；必要时提供纯 C++ 版本）。
  2. 编写 `apps/player-group-server/main.cpp`，参数含 `--player-port 9100`、`--data-root`、`--lighting-dir`、`--state-db`、`--help`。
  3. 新增集成测试：2 个模拟播放器 `Join → Prepare → AllReady → Scheduled → Timecode` 闭环、心跳超时剔除、断线重连 `Resume`。
- **验证/测试**：新进程启动输出 `READY`，模拟播放器闭环测试通过。
- **产出**：可独立运行的播放器同步服务端（尚未接入 SharePanel）。

### 步骤 4：内嵌 SharePanel 分组服务器 SDK + 管理端提升注册

- **目标**：同一进程内同时成为上层服务器认可的分组服务器。
- **动作**：
  1. 顶层 CMake 接入已安装的 `SharePanelServer`（`D:\CodeBudd\SHarePanelServer\dist\g2`）：`find_package(SharePanelServer REQUIRED)` + `SharePanel::SharePanelServerSdk`。
  2. 新增 `src/integration/GroupServerEmbedder.{h,cpp}`：封装 `IntermediateServerOptions`，设置 `centerAuthRole = ""`、`centerClientHost`、`dispatchToken`、`uplinkEnabled = true`、`groupServer.enabled = true`、`groupId`、`clientPort`。
  3. 入口参数与 `sharepanel-group-server` 对齐：`--group-id`、`--client-port`、`--dispatch-token`、`--center-host/--center-port/--center-account/--center-guid/--center-password`、`--client-host`、`--management-promotion`、`--watchdog-timeout-ms` 等。
  4. 数据库准备：创建播放分组（推荐 `1002`）、管理端角色账号、`group_servers` 绑定；并暴露 `notifyOffline()` 优雅退出与 `ProcessWatchdog` 看门狗。
  5. 播放器统一接入 `SharePanelClientSdk`，因此**成员面即播放器数据面**：上层分发后的播放器通过 `IntermediateServerHandle::setDataHandler()` / `broadcast()` 收发 `BusinessPayload`；原 SyncPlayer 二进制 `PlayerTcpServer` 仅作为可选兼容入口（`--player-port`，默认关闭）。
- **验证/测试**：
  - `sharepanel-node` + 本进程真实链路启动；
  - 用管理端账号/GUID 鉴权，确认上层服务器把连接注册为对应分组的分组服务器；
  - 终端账号鉴权后收到 `groupServerHost/Port/dispatchToken`；
  - 看门狗自检与 `notifyOffline` 优雅退出通过。
- **产出**：作为分组 `1002` 管理端注册的分组服务器（内含拆分后的 SyncPlayer 同步仲裁核心）。

### 步骤 5：统一播放器控制数据模型 + JSON 数据负荷编解码

- **目标**：LightShowServer 控制中心的 16 张 AV 卡片与播放器操作动作一一对应，全部统一为数据模型对象，JSON 化后放入 `BusinessPayload` 数据负荷；LightShowServer 通过协议设备地址指定分组与主播放器，与主播播放器不可见；组内保持「唯一主播放器 + 多同步分播」的同步语义不变。
- **架构决策**：
  - SharePanel 原生支持 `sc::PayloadEncoding::Json = 2`（`SharePanel/Core/BusinessPayload.h`），`BusinessPayloadCodec::makeSimple(body, Json)` 直接承载 JSON 模型；播放器通过 `SharePanelClientSdk` 收发该负荷，组服务器使用 `IntermediateServerHandle::setDataHandler()` / `broadcast()`，`ForwardingRuleSet` 无需改动。
  - **JSON 只解决命令表达与传输，同步性由房间状态机仲裁**。不把原始卡片请求直接广播给播放器，而是由组服务器按 `epoch / playbackId / controlRev / expectedMask / readyMask / startAtHostMonoUs` 编译为同步命令后下发，避免丢失屏障、统一起播时刻、心跳剔除与重同步。
  - **设备地址解析**：`DeviceAddressResolver` 是唯一解释 LightShowServer 设备地址的位置；一期采用 `<groupId>/<primaryGuid>` 形式，校验分组归属与 `primary` 主播放器，未来可替换为 LightShowServer 正式地址编码。
- **动作**：
  1. `src/control/PlayerCommandModel.h`：定义 `DeviceAddress`、`PlayerCommand`（含 `deviceAddress`）、`PlayerCommandEvent`（含 `primaryGuid` 与同步元数据）、`PlayerCommandAck` / `GroupCommandAck`，以及 16 个 `av.cmd.*` 卡片与 action 常量和参数校验。
  2. `src/control/PlayerCommandCodec.{h,cpp}`：模型 ↔ JSON ↔ `BusinessPayload(Json)`；带 `schemaVersion` 与非法动作拒绝。
  3. `src/control/CommandArbiter.{h,cpp}`：解析设备地址并映射到 `RoomPlaybackService` 权威动作（`prepare` / `prepareLoadOnly` / `startLoaded`），生成 `PlayerCommandEvent` 经 `groupServer.broadcast()` 下发，并汇总回执生成 `group.command.ack`。
  4. 16 张卡片一一映射：`loadfile / seek / play / pause / prevnext / mute / secondary / fadein / fadeout / midi / timecode / fullscreen / snapshot / volume / speed / listmode`；`scope` 一期 `all`。
  5. 控制面监听独立端口（默认 `--control-port 19201`），接入 `IntermediateServerHandle::setDataHandler()` 与 `broadcast()`。
  6. 补充模型/编解码单测、16 卡片映射单测、设备地址校验与 ack 汇总集成测试。
- **验证/测试**：模拟 LightShowServer 发设备地址 + JSON 负荷，异常分组地址与非法参数被明确拒绝；`spgs_player_command_tests` 与 `--control-port` e2e 通过。
- **产出**：控制中心可直接对接的分组服务器 JSON 控制面。

### 步骤 6：播放器端全链路闭环、高可用回归与文档收口

- **目标**：先完成播放器这一端（分组服务器/房间管理 + 主播放器 + 分播放器），LightShowServer 卡片调整延后。
- **动作**：
  1. SDK 非覆盖式数据观察钩子 `setDataObserver`（`TcpControlChannel` / `IntermediateServerHandle`）：保留 `group.join.req` / `group.send.req` / `group.data.req` 内置协议，同时以 `BusinessPayload(Json)` 收发 `player.command` / `player.command.event` / `player.command.ack`。
  2. `CommandAckCollector`：按 `seq` 汇总各播放器回执，生成 `group.command.ack`；预期数量默认取当前成员数，可用 `--expected-players` 覆盖。
  3. `src/player/PlayerEndpoint` + `apps/sharepanel-player/main.cpp`：基于 `SharePanelClientSdk::makeGroupRecoverySession` 实现主/分播放器统一可执行；`primary` 身份由 `group.join.resp` 权威下发；按 `epoch / controlRev / startAtHostMonoUs` 顺序执行并回 `player.command.ack`；主播放器支持通过 `--command-on-ready` 主动下发 `player.command` 数据负荷。
  4. 全链路脚本 `tests/e2e/management_promotion_e2e.py`：上层服务器 + 分组服务器 + 1 主 + 2 分播放器，验证管理端提升注册、3 播放器入组、同步事件一致性与 3 份回执汇总、主播放器负荷命令、非法参数与跨组地址拒绝。
  5. JSON 配置文件：`--config <file>`（或 `SHAREPANEL_PLAYER_GS_CONFIG` / `SHAREPANEL_PLAYER_CONFIG`，默认读取程序目录 `player-group-server.json` / `player.json`）；房间管理端与每个播放器都从配置文件读取 `account / password / guid`，优先级为 CLI > 环境变量 > 配置文件 > 默认值；`config/*.example.json` 提供隔离测试分组 `1002` 的完整示例。
  6. W4 高可用回归脚本 `tests/e2e/w4_regression_e2e.py`：A1 看门狗自检（退出码 70 + 诊断）、优雅退出（退出码 75 + 中心摘除分发）、L2 exec 心跳探针、D1 短抖动、A4/A6 心跳间隔短于超时仍判定 unresponsive 并上报中心停派、D3/A5 回访成员自愈与中心恢复派发、B1 崩溃分类 unreachable 并重连恢复收发。回归中发现并修复了 `ProcessWatchdog` 声明在 `if (embedded)` 作用域内导致 `app.exec()` 前即析构、看门狗实际未生效的问题（改为 `unique_ptr` 提升到外层作用域）。
  7. 生产库 `1002` 落地：备份 `sharepanel_groups.sqlite3.bak-20261222-230739` 后写入分组 `1002`、角色、5 个账号与 `group_servers` 绑定；以生产库实启 `sharepanel-node` + 分组服务器 + 1 主 2 分播放器，验证管理端提升、账号密码鉴权与分发、错误密码拒绝、3 播放器入组、同步命令 `epoch/controlRev/startAt` 一致与 3 份回执汇总、非法参数与跨组设备地址拒绝。
  8. 延后项：LightShowServer 16 张 AV 卡片适配（用户明确要求延后）；README.md 未单独创建（本方案文档已覆盖构建、配置、绑定与测试命令）。
- **验证/测试**：12/12 ctest + 全链路 e2e + W4 高可用回归 + 生产库实启全部通过。
- **产出**：播放器端可独立运行、生产库已绑定的完整闭环。

---

## 4. 测试矩阵

| 步骤 | 测试类型 | 命令/方式 | 通过标准 |
|---|---|---|---|
| 1 | 完整性 | SHA256 逐文件比对 | 全部一致 |
| 2 | 基线单测 | `cmake --build build && ctest --test-dir build --output-on-failure` | 10/10 Passed |
| 3 | 同步闭环 | 模拟 2 播放器集成测试 | Join→Prepare→Ready→Scheduled→Timecode 全通 |
| 4 | 注册联调 | `sharepanel-node` 真实进程 + 模拟客户端 | 命中 `group_servers` 注册成功；终端拿到分发地址 |
| 5 | 控制面 | `spgs_player_command_tests` + e2e `--control-port` | 16 张 AV 卡片映射、JSON 负荷编解码、同步元数据、ack 汇总正确 |
| 6 | 端到端 | `management_promotion_e2e.py`（账号密码鉴权 + 分发 + 1 主 2 分播放器）+ `ctest` | 3 播放器账号密码鉴权通过且被分配到 `127.0.0.1:19122`、错误密码拒绝且无分发、入组、同步元数据一致、3 份 ack 汇总、主播放器负荷命令全通过 |
| 6 | W4/高可用 | `w4_regression_e2e.py`（freeze / health_probe / 看门狗自检 / 崩溃注入） | 看门狗 70 + 诊断、优雅退出 75 + 摘除分发、L2 探针、短抖动不误报、unresponsive 上报停派、自愈恢复派发、崩溃 unreachable 后重连恢复收发 |

---

## 5. 风险与待确认项

1. **分组决策（已定）**：播放业务独立分组 `1002`，与 `1001 / web-gateway` 并存；`group_servers` 的 `UNIQUE(group_id)` 保证每组仅一个提升的分组服务器，符合分布式控制隔离要求。
2. **播放器接入（已定）**：播放器统一接 `SharePanelClientSdk`，收发 `BusinessPayload`；原 SyncPlayer 二进制 `PlayerTcpServer` 仅作为可选兼容入口（`--player-port`，默认关闭）。
3. **角色口径（已定）**：管理端 = 分组服务器（拆分后的 SyncPlayer Server）；主播放器/同步分播由 `primary` 标志区分；LightShowServer 是控制中心，与主播播放器不可见。
4. **命令覆盖面（已定）**：统一 `PlayerCommand` 数据模型 + JSON 数据负荷，16 张 AV 卡片一一对应，不扩展 SyncPlayer 二进制 `CommandType`；同步性由房间状态机仲裁。
5. **单线程串行约束**：`RoomPlaybackService` / `SessionService` 要求同一事件线程串行调用，内嵌 SharePanel SDK（Qt6 事件循环）时需隔离线程归属。
6. **数据负荷边界**：单条数据负荷上限 `maxPayloadBytes = 262144`；JSON 模型带 `schemaVersion` 与校验字段，非法动作在编解码层拒绝。
7. **LightShowServer 侧适配（用户要求延后）**：播放器端已闭环；本模块提供 `--control-port` 的 `player.command` JSON 接口（含 `deviceAddress`），同时支持主播放器直接经 `BusinessPayload(Json)` 下发命令。后续调整 `SHarePanelLightShowServer` 16 张 AV 卡片输出该模型即可对接。

---

## 6. 构建与测试命令

```bash
cmake -S "D:/CodeBudd/SHarePanelPlayerGroupServer" \
      -B "D:/CodeBudd/SHarePanelPlayerGroupServer/build" \
      -G "MinGW Makefiles" -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_PREFIX_PATH="C:/Qt/6.12.0/mingw_64;D:/CodeBudd/SHarePanelServer/dist/g2"
cmake --build "D:/CodeBudd/SHarePanelPlayerGroupServer/build" -j 6
ctest --test-dir "D:/CodeBudd/SHarePanelPlayerGroupServer/build" --output-on-failure
python "D:/CodeBudd/SHarePanelPlayerGroupServer/tests/e2e/management_promotion_e2e.py" \
  --db-source "C:/Users/50853/AppData/Roaming/SharePanel/sharepanel-node/sharepanel_groups.sqlite3" \
  --node-exe "D:/CodeBudd/SHarePanelServer/dist/g2/bin/sharepanel-node.exe" \
  --player-gs-exe "D:/CodeBudd/SHarePanelPlayerGroupServer/build/sharepanel-player-group-server.exe" \
  --player-exe "D:/CodeBudd/SHarePanelPlayerGroupServer/build/sharepanel-player.exe"
```

使用 `config/*.example.json` 直接启动（先按测试库脚本准备 `build/e2e/test_groups.sqlite3`）：

```bash
sharepanel-node.exe --db build/e2e/test_groups.sqlite3 --tcp-port 19562 --udp-port 0 --ws-port 0
sharepanel-player-group-server.exe --config config/player-group-server.example.json
sharepanel-player.exe --config config/player-primary.example.json
sharepanel-player.exe --config config/player-replica-1.example.json
sharepanel-player.exe --config config/player-replica-2.example.json
```

以已绑定的生产库实启（生产库路径 `C:/Users/50853/AppData/Roaming/SharePanel/sharepanel-node/sharepanel_groups.sqlite3`）：

```bash
sharepanel-node.exe --db "C:/Users/50853/AppData/Roaming/SharePanel/sharepanel-node/sharepanel_groups.sqlite3" \
  --tcp-port 19562 --udp-port 0 --ws-port 0
sharepanel-player-group-server.exe --config config/player-group-server.example.json \
  --db "C:/Users/50853/AppData/Roaming/SharePanel/sharepanel-node/sharepanel_groups.sqlite3"
sharepanel-player.exe --config config/player-primary.example.json
sharepanel-player.exe --config config/player-replica-1.example.json
sharepanel-player.exe --config config/player-replica-2.example.json
```

W4 高可用回归：

```bash
python "D:/CodeBudd/SHarePanelPlayerGroupServer/tests/e2e/w4_regression_e2e.py" \
  --db-source "C:/Users/50853/AppData/Roaming/SharePanel/sharepanel-node/sharepanel_groups.sqlite3" \
  --node-exe "D:/CodeBudd/SHarePanelServer/dist/g2/bin/sharepanel-node.exe" \
  --player-gs-exe "D:/CodeBudd/SHarePanelPlayerGroupServer/build/sharepanel-player-group-server.exe" \
  --player-exe "D:/CodeBudd/SHarePanelPlayerGroupServer/build/sharepanel-player.exe"
```

播放分组服务器必须先重建安装 `SharePanelServer` SDK 至 `dist/g2`（提供 `IntermediateServerHandle::setDataObserver`）：

```bash
cmake --build "D:/CodeBudd/SHarePanelServer/build-verify3" -j 6 --target SharePanelServerSdk sharepanel-node
cmake --install "D:/CodeBudd/SHarePanelServer/build-verify3" --prefix "D:/CodeBudd/SHarePanelServer/dist/g2"
```

---

## 7. 执行进度

| 步骤 | 状态 | 验证结果 |
|---|---|---|
| 步骤 1 | 已完成 | 复制 55 个原文件，SHA256 全部一致 |
| 步骤 2 | 已完成 | `spgs_*` 核心库独立编译，10/10 基线单测通过 |
| 步骤 3 | 已完成 | Qt6 `PlayerTcpServer` 移植（后转为可选兼容入口）；`spgs_player_sync_e2e_tests` 通过 |
| 步骤 4 | 已完成 | 内嵌 SDK + 管理端提升注册；隔离库 e2e 通过：播放器账号 `1002` 收到 `groupServerPort=19122 / dispatchToken=player-gs-token`；二进制播放器面默认关闭 |
| 步骤 5 | 已完成 | `DeviceAddress` + `PlayerCommandModel` + `PlayerCommandCodec`（`BusinessPayload(Json)`）+ `CommandArbiter` + `--control-port 19201`；12/12 ctest，e2e 通过（合法卡片接受、非法参数与跨组设备地址拒绝） |
| 步骤 6 | 已完成 | 播放器端全链路闭环并改为配置文件驱动；12/12 ctest + 账号密码/分发 e2e + 示例配置实启 + W4 高可用回归全部通过（看门狗 70、优雅退出 75、L2 探针、抖动、unresponsive 停派与自愈、崩溃重连恢复）；生产库已备份并落地独立分组 `1002` 绑定，以生产库实启验证全链路通过 |
| 步骤 7 | 已完成 | LightShowServer 16 张 AV 卡片编解码与五进程联调全链路通过，详见 §8、§9 |

> 步骤 4/5/6 的自动化脚本均使用隔离数据库副本；生产库仅在备份后按 §1.2 一次性写入分组 `1002` 账号与 `group_servers` 绑定，未改动 `1001 / web-gateway`。

---

## 8. AV 事件编解码器（与灯光对称）

按用户要求「跟灯光一样，LightShowServer 编码、播放器解码」，在 `SHarePanelClient` 新增与 `ArtNetEventCodec` 对称的 `SharePanel/Codec/AvEventCodec.h` + `src/codec/AvEventCodec.cpp`，编入 `SharePanelClientSdk` 并安装到 `dist/`：

- **卡片与地址**：16 张 AV 卡片与 `av_playback_plugin.cpp` 一一对应，起始地址低位按**十六进制顺序** `01 02 … 09 0A 0B 0C 0D 0E 0F 10`（数值 1..16，高位恒 `00`）；点表名仍为 `av.cmd.a01..a16`。
- **从机地址（unitId）与分组 ID 转换**：卡片设备地址字段只有 1 字节（1..255），而管理端分组 ID 是四位（1001/1002）。共享编解码器提供 `avCodecUnitIdFromGroupId(groupId, groupIdBase=1000)` 与 `avCodecGroupIdFromUnitId(unitId, groupIdBase=1000)`：默认按基址 `1000` 映射 `1001→1、1002→2、…、1255→255`，超出该区间回退到模 255（可能冲突，应改用显式 `--unit-id` 配置）。LightShowServer 侧 `avPlaybackUnitIdFromGroupId()` 与 `av_playback_plugin.cpp` 的 `slaveParam`（1..255，默认 01=分组 1001）使用同一规则；分组服务器与播放器默认按自身 `groupId` 自动换算期望设备地址（`--group-id-base` / `groupIdBase` 可改基址，`--unit-id` / `unitId` 可显式覆盖，0 表示不校验）。
- **编码**：`encode(ModbusTcp / ModbusRtu / GenericHex, event, value)` 严格区分帧头与校验——**Modbus TCP** 为 6 字节 MBAP 帧头（默认截图固定头 `00 00 00 00 00 00`，可选标准 MBAP 长度 `0009`）+ 单元 + PDU，共 15 字节、**无 CRC**；**Modbus RTU** 无 MBAP 帧头，单元 + PDU + 2 字节 **CRC16（低字节在前）**，共 11 字节；两者不可混用。`encodeCommand(deviceAddress, event, value, seq, unitId)` 生成 `player.command` JSON 数据负荷。
- **解码**：`decode(Auto, wire)` 自动识别 Modbus TCP（Legacy/标准 MBAP）、Modbus RTU（CRC16）、GenericHex 与 `player.command` / `player.command.event` JSON；按卡片类型校验 `value`（开关 0/1、音量 0..99、倍速 5..30、列表模式 0..3）。
- **LightShowServer 编码侧**：`core/include/lightshow/AvPlaybackCodec.h` + `core/src/AvPlaybackCodec.cpp` 封装 `encodeAvPlaybackFrame` / `encodeAvPlaybackCommand`；`Gateway::submit` 在「自定义」数据模式下对 `av.cmd.aNN` 卡片调用 `encodeAvPlaybackCommand()` 生成 JSON 负荷，从机地址取 `request.slaveId` 或网关点表 `slaveId`；原 Modbus 组帧链路不变。
- **播放器解码侧**：分组服务器控制口同时接受十六进制文本帧（避免 `0x0A` 被按行分帧截断）与 `player.command` JSON，经 `AvEventCodec` 解码后由 `CommandArbiter` 仲裁并广播；`PlayerEndpoint::onData` 与 `applyEvent` 用 `AvEventCodec` 解码出 `avUnitId / avEvent / avValue / avAction / avApiName` 并输出 `[player] EVENT ... unit=... avEvent=... avValue=...`；`sharepanel-player` 支持 `--unit-id` 校验。
- **修复**：`app.exec()` 原先位于 `if (embedded)` 作用域外，导致控制口 lambda 捕获的 `deviceAddress / arbiter / ackCollector` 在进入事件循环前析构；已将 `app.exec()` 移入作用域内。
- **验证**：`SharePanelClientTests` 全覆盖 16 张卡与非 `01` 从机地址；`tst_core` 71/71 通过；`ctest` 12/12、管理端提升 e2e、W4 回归、以及 unitId=7 + 地址 `0A/10` 的编解码端到端验证全部通过。

---

## 9. 五进程联调（LightShowServer 卡片事件 → 分组服务器 → 主/分播放器）

按用户要求实际启动上层服务器、`LightShowServer`、播放器分组服务器、主播放器、分播放器五个进程，打通「LightShowServer 卡片编码 → 上层服务器路由 → 分组服务器仲裁广播 → 主/分播放器解码同步」。

### 9.1 联调中定位并修复的 4 个问题

1. **项目事件丢失（「事件 0 个」）**：联调项目 `av-live-project.json` 被 LightShowServer 自动保存为加密 `.lsproj` 格式（魔数 `LSPROJ01`），且 `plugins.eventPlugins` 未声明 `ls-events-av-playback`，导致事件卡片类型未注册、`QueueBase::fromJson()` 过滤掉全部事件。修复：项目配置 `plugins.eventPlugins: ["ls-events-av-playback"]` 并用 `eventSearchPaths` 指向 `D:/CodeBudd/SHarePanelLightShowServer/build/plugins`；`--event-plugin` 仅接受插件 ID 或完整路径，最终由项目配置统一加载。
2. **插件卡片方法槽位误命中队列类型**：`ShowApplication::dispatchGatewayData()` 原先用 `queue->typeId()`（`av`）执行方法槽位，把 `av.cmd.play` 的槽位 1 误解析为内置 `av.play`（要求 `fileName`），报 `Modbus 帧错误`。修复：`GatewayEventData` 增加 `eventTypeId`，由 `QueueBase::rebuildSendQueue()` 填充，`dispatchGatewayData()` 按事件卡片自身类型执行方法；同时失败日志补充「类型 / 方法」便于定位。
3. **上层服务器版本与目的地址**：联调须使用 `D:/CodeBudd/SHarePanelServer/dist/g2/bin/sharepanel-node.exe`（旧 `SHarePanel/bin/sharepanel-node.exe` 不支持管理端提升分发）。上层服务器只按 `sharedState` 中已注册会话路由 `group.data.req`；播放器成员不注册在上层，因此传输目的地必须是分组服务器 guid `guid-player-gs-mgmt`，而设备地址（`<groupId>/<primaryGuid>`）单独放在网关 `deviceAddress` 字段。修复：`GatewaySpec` 增加 `deviceAddress`，`ModbusGateway::submit()` 对 AV 卡片优先使用它，`destination` 仅用于 SharePanel 路由。
4. **上联通道接收 `group.data.deliver` 与裸 JSON 兼容**：分组服务器的上联 `CenterClient` 原本忽略非 JSON 控制帧，`group.data.deliver` 被丢弃。修复 `SharePanelServer` SDK：
   - `CenterClient::setGroupDataHandler()` 解析指向本分组服务器 guid 的 `group.data.deliver` 并回调业务载荷体；
   - `IntermediateServerRuntime::setUplinkDataObserver()` / `IntermediateServerHandle::setUplinkDataObserver()` 非覆盖式透传上联业务载荷；
   - `sharepanel-player-group-server` 将 `setDataObserver` 与 `setUplinkDataObserver` 接到同一入口，并对 LightShowServer 直发的 `player.command` 裸 JSON 做兼容（无需 `BusinessPayload` 封装）。
   - 重建 `SharePanelServerSdk` + `sharepanel-node` 并安装至 `dist/g2` 后重编播放器分组服务器。

### 9.2 联调配置与启动

联调目录 `build/live-test/`：`test_groups.sqlite3`、`show-settings.json`、`av-live-project.json`。项目关键配置：

```json
"gateways": [{
  "id": "gw-av", "protocol": "Modbus TCP", "dataMode": "自定义",
  "destination": "guid-player-gs-mgmt",
  "deviceAddress": "1002/guid-primary-player",
  "io": { "slaveId": 2, "points": ["av.cmd.a01" ... "av.cmd.a16"] }
}]
```

队列 `q-av`（类型 `av`）包含 3 张卡片：`e-play`（`av.cmd.play`, 地址 3, 值 1, timeMs 0）、`e-midi`（`av.cmd.midi`, 地址 10 = `0x0A`, 值 1, timeMs 1000）、`e-listmode`（`av.cmd.listmode`, 地址 16 = `0x10`, 值 3, timeMs 2000）。

启动顺序（`PATH` 含 `C:/Qt/6.12.0/mingw_64/bin`）：

```bash
sharepanel-node.exe --db build/live-test/test_groups.sqlite3 --tcp-port 19562 --udp-port 0 --ws-port 0
sharepanel-player-group-server.exe --config config/player-group-server.example.json --db build/live-test/test_groups.sqlite3 --expected-players 3
sharepanel-player.exe --config config/player-primary.example.json
sharepanel-player.exe --config config/player-replica-1.example.json
LIGHTSHOW_SETTINGS_FILE=build/live-test/show-settings.json lightshow-server.exe --project build/live-test/av-live-project.json --web-port 18080
curl -s -X POST http://127.0.0.1:18080/api/control -H "Content-Type: application/json" -d '{"action":"start"}'
```

### 9.3 联调结果

`LightShowServer` 日志：`项目已加载: 队列 1 条，事件 3 个，网关 1 个`、`SharePanel 客户端已连接`、`演出已开始`、`事件 e-play / e-midi / e-listmode 已下发至 gw-av（1 条指令）`。

分组服务器逐条仲裁并广播，主/分播放器收到**完全一致**的同步事件并各自回执：

| seq | 卡片 | 动作 | unit / avEvent / avValue / avAction | epoch / playback / rev | 回执 |
|---|---|---|---|---|---|
| 1 | `av.cmd.play` | `play` | `2 / 3 / 1 / 1` | `2 / 1 / 1` | 主 + 分播 2 份 |
| 2 | `av.cmd.midi` | `midi` | `2 / 10 / 1 / 1` | `2 / 1 / 2` | 主 + 分播 2 份 |
| 3 | `av.cmd.listmode` | `list_mode` | `2 / 16 / 3 / 3` | `2 / 1 / 3` | 主 + 分播 2 份 |

扩展验证（增加 `player-replica-2`，1 主 + 2 分播）：分组服务器 `members=3`，三条命令各自汇总 `group-ack seq=1..3 ok=1 replies=3`，主/两分播收到完全一致的 `epoch=3 / playback=1 / rev=1..3 / startAt=55465373632` 与 `unit=2 / avEvent=3,10,16 / avValue=1,1,3`。

回归：`SharePanelServerTests` 1/1、`tst_core` 71/71、`spgs_*` ctest 12/12、`management_promotion_e2e.py` 全部通过。

## 10. 全量 16 张 AV 卡片 × 10 轮 + 修改设备地址 × 10 轮

按用户要求实启五进程完成全量验证：全部 16 张音视频事件卡片测试 10 次，修改设备地址后再测试 10 次。自动化脚本 `tests/e2e/av_all_cards_live_e2e.py` 在隔离数据库 `build/live-test/av-all-cards-test.sqlite3` 上运行，不修改生产库。

### 10.1 全量卡片暴露并修复的 3 个问题

1. **`encodeCommand` 缺少动作语义参数**：`AvEventCodec::encodeCommand()` 原有 `params` 只有 `event / value / unitId / slave`，导致 `load_media` 缺 `materialId`、`seek` 缺 `positionUs`、`rate` 的 `value` 为 5..30 而不在 0.5..3.0。修复：保留原始寄存器 `value` 供 `decodeCommand` 解码，同时按卡片补齐 `materialId="av-material-<value>"`、`positionUs=<value>`、`rate=<value>/10.0`；`PlayerCommandModel::validateParams()` 的 `rate` 优先读 `rate` 字段，兼容原生 `value` 命令。
2. **`load_media / prevnext` 的 Prepare/Ready 屏障阻塞重复执行**：16 张 AV 卡片通过 `SharePanelClientSdk` 的轻量播放器下发，不实现 `Ready` 握手，`SyncMode::Prepare / LoadOnly` 会让房间停在 `Preparing`，下一轮 `Prepare` 被 `InvalidPhase` 拒绝。修复：`cardActionSpecs()` 中这两张卡改为 `SyncMode::Control`，16 张卡统一经房间仲裁的 `epoch / controlRev / startAt` 同步广播与 3 份 ack 汇总。
3. **LightShowServer 需重编**：`lightshow-server.exe` 原先链接旧版 `libSharePanelClientSdk.a`，未带上第 1 项修复；重编 `SharePanelClientSdk` 与 `lightshow-server.exe` 后全链路生效。

### 10.2 16 张卡片的测试取值（按十六进制地址低位 `01..10`）

| 地址 | typeId | action | value |
|---|---|---|---|
| `01` | `av.cmd.loadfile` | `load_media` | 1 |
| `02` | `av.cmd.seek` | `seek` | 30 |
| `03` | `av.cmd.play` | `play` | 1 |
| `04` | `av.cmd.pause` | `pause` | 0 |
| `05` | `av.cmd.prevnext` | `prevnext` | 1 |
| `06` | `av.cmd.mute` | `mute` | 0 |
| `07` | `av.cmd.secondary` | `secondary_output` | 1 |
| `08` | `av.cmd.fadein` | `fade_in` | 1 |
| `09` | `av.cmd.fadeout` | `fade_out` | 0 |
| `0A` | `av.cmd.midi` | `midi` | 1 |
| `0B` | `av.cmd.timecode` | `timecode` | 1 |
| `0C` | `av.cmd.fullscreen` | `fullscreen` | 1 |
| `0D` | `av.cmd.snapshot` | `snapshot` | 1 |
| `0E` | `av.cmd.volume` | `volume` | 66 |
| `0F` | `av.cmd.speed` | `rate` | 20（2.0 倍） |
| `10` | `av.cmd.listmode` | `list_mode` | 3 |

### 10.3 两阶段设备地址与结果

| 阶段 | `destination` | `deviceAddress` | 分组 / 卡片 slave(unitId) | 轮次 | 结果 |
|---|---|---|---|---|---|
| A | `guid-player-gs-mgmt` | `1002/guid-primary-player` | `1002` / `2` | 10 | 160/160 卡片执行通过 |
| B | `guid-player-gs-mgmt-1003` | `1003/guid-primary-player-1003` | `1003` / `3` | 10 | 160/160 卡片执行通过 |

- 每轮通过 `/api/control stop` → `start` 触发全部 16 张卡片，逐条校验：LightShowServer 16 条 `已下发至 gw-av`、分组服务器 16 条 `command ok=1 members=3` 与 `group-ack ok=1 replies=3`、1 主 + 2 分播 16 条 `[player] EVENT` 的 `card / action / unit / avEvent / avValue` 完全匹配，以及三条日志的 `epoch / playback / rev / startAt` 一致。
- 阶段 B 同步把控制中心终端切换为 1003 的 `player-gs-term-1003 / guid-player-gs-term-1003`（设备地址对应分组变化时，控制面接入分组也随之对应）；并额外验证旧 `unitId=2` 被 3 个播放器拒绝（`group-ack ok=0`，错误 `unitId does not match this group device address`），新 `unitId=3` 全部通过（`group-ack ok=1 replies=3`）。
- 总计 **20 轮、320 次卡片执行、0 项失败**。

运行命令：

```bash
python tests/e2e/av_all_cards_live_e2e.py --rounds 10
```

回归：`SharePanelClientTests` 全通过、`SharePanelServerTests` 1/1、`tst_core` ctest 1/1、`spgs_*` ctest 12/12、`management_promotion_e2e.py` 全项通过。
