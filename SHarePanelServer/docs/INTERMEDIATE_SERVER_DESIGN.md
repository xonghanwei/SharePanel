# SharePanel 中间服务器开发文档

| 项目 | 内容 |
|---|---|
| 文档名称 | SharePanel 中间服务器（Intermediate Server）开发方案 |
| 版本 | v2.2 |
| 日期 | 2026-12-20 |
| 状态 | 阶段 G0/G1/G2 已实施并通过测试；G3 部分已实施；**W4 演练已完成**（记录与检查表见 12.9），遗留 3 项待处理（第 1~3 项已修复）；第 11 章的高可用主备与客户端双通道为设计稿待实施 |
| 适用范围 | 分组内成员数据转发、跨分组数据统一上行、中间服务器与中心服务器的链路协议、分组服务器主备高可用 |
| 关联文档 | `UPGRADE_PLAN.md`（第 6 节跨组交换为**进程内**方案，本文档是其**独立进程**形态）；`DEVELOPMENT.md`（协议框架）；`AUTH_AND_ACCESS.md`（鉴权） |

> **命名说明**：本组件是**中间服务器**（或分组服务器），**不是网关**。
> 「网关」在本项目里指的是不做成员间转发的接入层（Web 网关等），
> 与其他网关概念混淆；中间服务器的核心能力恰恰是**组内成员互相转发**。
>
> 说明：本文档是后续分步实施的依据。文档本身不代表代码已实现。

---

## 1. 定位与目标

### 1.1 一句话定位

> **分组服务器（= 中间服务器）是一个按分组 ID 建立的独立进程：由上层服务器创建并下发分组信息，客户端连接它完成组内转发，它把本组需要发往其他分组的数据统一上行汇聚到中心服务器。**

它在拓扑中处于「客户端」与「中心服务器」之间，承上启下：

```text
┌───────────────────────────┐
│  上层服务器（鉴权 / 分发）   │  中心服务器 / 管理端：账号密码鉴权，
│  中心服务器 / 管理端         │  决定客户端连到哪个分组服务器并下发分发令牌
└─────────────┬─────────────┘
              │ 创建（带分组信息）/ 分发指令
              ▼
┌────────────────┐ ┌────────────────┐ ┌────────────────┐
│  分组服务器 A   │ │  分组服务器 B   │ │  分组服务器 C   │
│  = 中间服务器 A │ │  = 中间服务器 B │ │  = 中间服务器 C │
│  (groupId=1001)│ │  (groupId=1002)│ │  (groupId=1003)│
│  不鉴权        │ │  不鉴权        │ │  不鉴权        │
│  组内转发      │ │  组内转发      │ │  组内转发      │
│  跨组上行      │ │  跨组上行      │ │  跨组上行      │
└──────┬─────────┘ └──────┬─────────┘ └──────┬─────────┘
       │                    │                    │
       │  客户端直连中间服务器（不经过中间服务器转发鉴权）    │
       │                    │                    │
       └────────────────────┼────────────────────┘
                            ▼
                  ┌─────────────────────┐
                  │   中心服务器         │
                  │ (Exchange Hub)       │
                  │ 跨组汇聚 / 分发      │
                  └─────────────────────┘
```

**命名与职责边界**：

> **分组服务器与中间服务器是同一个东西**，不是两个服务器：
> 它既是「一个分组的服务器」，也是「客户端与中心服务器之间的中间服务器」。
> 代码里统一用 `IntermediateServer*`（中间服务器）命名，避免与既有 `GroupServerOptions`
> （分组库配置）撞名。

| 组件 | 是否鉴权 | 职责 |
|---|---|---|
| **上层服务器**（中心服务器 / 管理端） | ✅ 账号密码鉴权 | 校验客户端身份、决定并下发「客户端连到哪个分组服务器」、下发分发令牌 |
| **分组服务器 = 中间服务器**（`sharepanel-intermediate`） | ❌ 不鉴权 | 由上层服务器创建（创建时带分组信息）；接纳被分发的客户端；组内转发；跨组上行汇聚 |
| **中心服务器 Exchange Hub** | ✅ | 跨组汇聚与跨组分发 |

> 中间服务器**不持有账号密码校验逻辑**：它只依据「上层服务器已鉴权并分发」这一事实接纳成员，
> 因此它连分组库的凭据校验路径都不走（见 5.1 节的 `group.join.req`）。

### 1.2 两个核心职责

| 职责 | 说明 | 数据面性质 |
|---|---|---|
| **职责一：分组内成员数据转发** | 中间服务器维护连接到它的本组成员，负责成员之间的单播投递 | 同步、低延迟、有界队列 |
| **职责二：跨分组数据统一上行** | 中间服务器不直接连接其他分组的客户端，而是把本组需要外发的数据汇聚，统一交给中心服务器，由中心服务器完成跨组分发 | 异步、尽力而为、可限流 |

### 1.3 关键设计取舍

**取舍一：中间服务器不做跨组投递的终点，只做上行汇聚。**

跨组投递由中心服务器完成（与 `UPGRADE_PLAN.md` 第 6 节的 Exchange Hub 一致）。理由：

- 客户端之间不允许直接连接，中间服务器也不应持有其他分组的成员连接；
- 跨组路由策略、限流、审计集中在中心一处，便于统一管控；
- 中间服务器故障只影响本组，中心故障影响面清晰可界定；
- 与既有 `UPGRADE_PLAN.md` 第 6 节的协议模型（`group.exchange.publish.req` / `deliver` / `resp`）完全对齐，不需要发明第二套跨组协议。

**取舍二：中间服务器（= 分组服务器）不鉴权，鉴权由上层服务器完成。**

- 上层服务器完成账号密码校验、别名分配，并把「连哪个分组服务器 + 分发令牌」下发给客户端；
- 中间服务器只依据「上层服务器已鉴权并分发」接纳成员：客户端用 `group.join.req` 自报 GUID，中间服务器核对分组库中的成员记录（成员必须属于本组）并可选校验分发令牌；
- 因此中间服务器**不复用** `GroupServerController`（它是 `final` 且强绑数据库的鉴权路径），而是自带一套组内协议实现 `IntermediateGroupProtocol`，只复用编解码与数据结构；
- 好处：凭据校验只有一处，中间服务器不需要持有账号密码；跨组投递天然不可能（它只认识本组成员）。

**取舍三：中间服务器是独立进程，不是服务端 SDK 的一种启动模式。**

理由：中间服务器有独立的生命周期、独立的监听端口、独立的故障域，需要能单独部署在边缘节点；
同时它由上层服务器**创建并下发分组信息**，因此可以按分组横向扩容（一组一进程天然隔离）。

### 1.4 非目标

- 不做客户端 P2P 直连、NAT 穿透、跨组端口直连；
- 不做离线消息队列、跨组消息持久化、失败重试（与方案 A 一致：在线实时、尽力而为）；
- 不做协议编解码的重新设计；
- 不实现 `UPGRADE_PLAN.md` 第 5 节的「分组专属端口 + 独占分片线程」——中间服务器本身即是一个独占的分组进程，天然满足「一组一进程」的隔离要求，但不引入中心端的多分片改造；
- 不做多级中间服务器嵌套（中间服务器向中间服务器转发），首期只允许「中间服务器 → 中心」一跳；
- 不在中间服务器上实现账号密码鉴权（鉴权只属于上层服务器）。

---

## 2. 当前基线与约束

### 2.1 可直接复用的能力

| 能力 | 位置 | 复用方式 |
|---|---|---|
| 分组协议编解码 | `SharePanel/Group/GroupProtocol.h` | 直接复用 |
| 组内路由控制器 | `sc::GroupServerController` | **仅旧形态的分组服务器使用**（鉴权 + 成员列表 + 组内单播）；新形态的分组服务器（= 中间服务器）不复用 |
| 投递回调注入点 | `using GroupSender = std::function<bool(const GroupPeerInfo&, const Bytes&)>` | 旧形态分组服务器的切入点 |
| 分组目录（鉴权/成员/在线状态） | `sc::GroupDirectory`（抽象） | 直接复用，SQLite / PostgreSQL 后端均可 |
| 传输层服务（TCP/UDP 接入） | `sc::LocalServer` / `sc::TcpServerChannel` | 直接复用 |
| 消息去重与异常抑制 | `sc::forward::MessageForwarder` | 复用其 `IBodyComparator` / 限流思路 |
| 服务端 SDK 门面 | `sc::sdk::SharePanelServerSdk` | 中间服务器复用其 `openGroupDatabase` / `startIntermediateServer` |

### 2.2 必须正视的约束

1. **跨组投递在目录层被硬性拒绝。**
   `QSqlGroupDirectory::resolveTarget` 校验 `peer.groupId == requesterGroupId`，否则返回 `"cross-group delivery denied"`。
   → 中间服务器的职责二**不能**通过调大这个校验来实现，必须走独立的 exchange 通道。

2. **在线状态存在数据库里，且是路由权威来源。**
   当前 `peers` 表既是审计投影也是路由依据，消息转发逐条查库。
   → 中间服务器首期沿用现状（与 `UPGRADE_PLAN.md` 第 6.5 节「当前基线已知限制」一致），后续随 SharedState 改造切换。

3. **`GroupSender` 只认目标 peer 的传输类型。**
   现有实现按 `target.transport` 分派（UDP 走 `sendControlPayload`，TCP 走 `sendToClient`）。
   → 中间服务器需要在 `GroupSender` 之上加一层「先判组内、跨组则上行」的路由决策。

4. **客户端账号必须归属某个分组。**
   上层服务器 `authenticate()` 成功后 `peer.groupId` 来自账号所属分组。
   → 中间服务器按分组 ID 建立，被分发的成员其 `peer.groupId` 必须等于该中间服务器的分组 ID，否则拒绝。
   这条校验是中间服务器的安全边界，不能省；它取代了原来的「鉴权时校验分组」。

5. **中间服务器不需要（也不应该）持有凭据校验能力。**
   凭据校验只属于上层服务器。中间服务器的接纳判据是
   「上层服务器已鉴权（成员记录存在）+ 成员属于本组 + 可选分发令牌正确」。

6. **服务端 SDK 的 `GroupClientProfile` 不暴露在服务端头文件中。**
   `GroupClientProfile` 是 `sc::GroupClientConfig` 的别名，仅客户端 SDK 可见。
   → 中间服务器若需要「以上游身份连接中心服务器」，必须新增一个**服务端侧**的上行客户端配置类型，不能复用客户端 SDK 头（那会引入双链接冲突，见 `docs/` 中双链接实验结论）。

---

## 3. 总体架构

### 3.1 组件划分

```text
sharepanel-intermediate（独立进程）
│
├─ IntermediateServerConfig（启动配置：分组 ID、分发令牌、上行地址、端口、策略）
│
├─ IntermediateServerRuntime（每个中间服务器一个分组）
│   ├─ IntermediateGroupProtocol  ← 新增：join / list / send / data（不鉴权）
│   ├─ IntermediateMemberRegistry ← 新增：本中间服务器上的成员视图
│   ├─ TcpServerChannel            ← 复用：客户端接入
│   └─ GroupDirectory              ← 复用：只读成员分组信息，不走凭据校验
│
├─ ExchangeUplink（上行汇聚器）  ← 新增
│   ├─ 通道/路由策略查询（本地缓存 + 中心下发）
│   ├─ 限流令牌桶（sourceGroup × channel）
│   ├─ 上行队列（有界）
│   └─ 审计写入（仅元数据）
│
├─ CenterClient（中心服务器客户端）  ← 新增
│   └─ 服务端侧上行协议：建链、鉴权、publish、deliver 接收
│
└─ IntermediateAdminHttp（可选，健康与状态查询）  ← 新增
```

G2 落地后的实际类名对应关系：

| 设计稿 | 实际类型 | 位置 |
|---|---|---|
| 运行时 | `sc::intermediate::IntermediateServerRuntime` | `include/SharePanel/Intermediate/IntermediateServerRuntime.h` |
| （新增）组内协议 | `sc::intermediate::IntermediateGroupProtocol` | `include/SharePanel/Intermediate/IntermediateGroupProtocol.h` |
| （新增）成员视图 | `sc::intermediate::IntermediateMemberRegistry` | 同上 |
| `ExchangeUplink` | `sc::intermediate::ExchangeUplink` | `include/SharePanel/Intermediate/ExchangeUplink.h` |
| 通道/路由策略查询 | `sc::intermediate::ExchangePolicyCache` | `include/SharePanel/Intermediate/ExchangePolicy.h` |
| 限流令牌桶 | `sc::intermediate::TokenBucket` | `include/SharePanel/Intermediate/TokenBucket.h` |
| `CenterClient` | `sc::intermediate::CenterClient` | `include/SharePanel/Intermediate/CenterClient.h` |
| （新增）成员侧上行请求处理 | `sc::intermediate::ExchangeHandler` | `include/SharePanel/Intermediate/ExchangeHandler.h` |

### 3.2 数据流

**组内转发（职责一）：**

```text
成员 M1 ──group.data.req(targetGuid=M2)──▶ 中间服务器
                                            │
                          GroupServerController.handle()
                                            │
                          resolveTarget(groupId, M2)  ← 同组校验通过
                                            │
                          GroupSender(M2, deliverWire)
                                            │
                                            ▼
                                     成员 M2 ◀──group.data.deliver──
```

**跨组上行（职责二）：**

```text
成员 M1 ──group.exchange.publish.req──▶ 中间服务器 A
                                            │
                          ExchangeUplink 校验：通道启用 / 类型 / 大小 / 限流
                                            │
                          CenterClient.publish(exchange, payloadType, payload)
                                            │
                                            ▼
                                     中心服务器 Exchange Hub
                                            │
                          按路由解析目标组在线成员
                                            │
                                            ▼
                                     中间服务器 B ──▶ 成员 N1
```

### 3.3 为什么上行链路复用 `group.exchange.*` 协议

`UPGRADE_PLAN.md` 第 6.4 节已定义：

- `group.exchange.publish.req`：客户端 → 本组服务端
- `group.exchange.publish.resp`：本组服务端 → 客户端
- `group.exchange.deliver`：目标组服务端 → 目标客户端

中间服务器作为「本组服务端」承接前两者；作为「源组代理」向中心发布。中心回发的 `group.exchange.deliver` 由中间服务器解包，转投给本组在线成员。

**这意味着协议无需新造**，只需新增两段内部链路：

| 链路 | 消息 | 说明 |
|---|---|---|
| 成员 → 中间服务器 | `group.exchange.publish.req` | 复用既有协议 |
| 中间服务器 → 中心 | `group.exchange.publish.req`（上行封装） | 新增服务端侧上行客户端 |
| 中心 → 中间服务器 | `group.exchange.deliver` | 中间服务器拆包后本地投递 |
| 中间服务器 → 成员 | `group.exchange.deliver` | 原样透传（可选按策略隐藏源信息） |

---

## 4. 数据模型

### 4.1 新增表（中间服务器本地）

中间服务器需要保存「本组的上行通道配置」与「上行审计」。这部分数据归属中间服务器，可以与中心共用数据库，也可以独立。

```sql
-- 中间服务器本地的上行通道缓存（由中心下发或本地配置）
CREATE TABLE intermediate_channels (
  id INTEGER PRIMARY KEY,
  exchange_id TEXT NOT NULL UNIQUE,          -- 逻辑通道名
  enabled INTEGER NOT NULL DEFAULT 1,
  allowed_types TEXT NOT NULL,               -- JSON 数组，非空
  max_payload_bytes INTEGER NOT NULL DEFAULT 262144,
  default_selector TEXT NOT NULL DEFAULT 'primary',
  rate_limit_per_min INTEGER NOT NULL DEFAULT 60,
  updated_us INTEGER NOT NULL
);

-- 上行审计（只存元数据，不存 payload）
CREATE TABLE intermediate_uplink_audit (
  id INTEGER PRIMARY KEY,
  message_id TEXT NOT NULL,
  exchange_id TEXT NOT NULL,
  source_group_id INTEGER NOT NULL,
  payload_type TEXT NOT NULL,
  payload_bytes INTEGER NOT NULL,
  accepted INTEGER NOT NULL,
  delivered INTEGER NOT NULL DEFAULT 0,
  error TEXT NOT NULL DEFAULT '',
  created_us INTEGER NOT NULL
);
```

> **归属决策**：通道与路由的**权威配置在中心**（超级管理员在管理端配置），中间服务器只保存**本地缓存副本**，用于在中心不可达时仍能对上行请求做前置校验（快速拒绝明显不合法的请求）。缓存由中心在连接建立时下发，或通过管理接口刷新。

> **G2 现状**：这两张表尚未落地，通道配置先以**内存缓存** `ExchangePolicyCache` 承载，
> 由中间服务器配置（`IntermediateServerOptions::exchangeChannels` / 命令行 `--exchange*`）注入；
> 上行审计属于 G4。详见 10.3 节「与设计稿的偏差」。

### 4.2 配置项

```cpp
struct IntermediateServerConfig {
    // 分组身份
    std::uint32_t groupId = 0;               // 必填，中间服务器服务的分组 ID

    // 客户端接入
    std::uint16_t clientPort = 0;             // 本组成员接入端口
    std::uint16_t clientUdpPort = 0;          // 0 表示禁用
    std::size_t maxClients = 35;

    // 分组数据库
    std::string databasePath = "sharepanel_groups.sqlite3";
    std::string databaseDriver = "sqlite";

    // 上行到中心
    std::string centerHost = "127.0.0.1";
    std::uint16_t centerPort = 19562;
    std::string centerAccount;                // 中间服务器在中心的身份账号
    std::string centerPassword;               // 建议走环境变量
    std::string centerGroupId;                // 中间服务器在中心侧的分组标识

    // 策略
    bool uplinkEnabled = true;
    std::size_t uplinkQueueLimit = 4096;
    std::uint32_t defaultRateLimitPerMin = 60;
    std::size_t maxPayloadBytes = 262144;     // 256 KiB
};
```

命令行对应（与既有 node 的风格一致）：

```
sharepanel-intermediate --group-id 1001 --client-port 19100 \
                    --center-host 10.0.0.10 --center-port 19562 \
                    --center-account gw1001 --db ./sharepanel_groups.sqlite3
```

密码不通过命令行明文传入，优先 `SHAREPANEL_INTERMEDIATE_CENTER_PASSWORD` 环境变量。

---

## 5. 协议设计

### 5.1 客户端 → 中间服务器

中间服务器**不鉴权**：账号密码校验由上层服务器完成，客户端被分发后连接中间服务器，
用 `group.join.req` 自报 GUID 与可选的分发令牌。

| 请求 | 中间服务器行为 |
|---|---|
| `group.join.req` | **新增**：接纳成员。校验分发令牌（若配置）+ 成员必须属于本组；成功后登记到本中间服务器的成员视图，回复 `group.join.resp` |
| `group.list.req` | 复用语义：只返回**连接在本中间服务器上**的成员 |
| `group.send.req` | 组内单播（仅本中间服务器上的成员可达） |
| `group.data.req` | 组内单播（业务载荷） |
| `group.exchange.publish.req` | 走 `ExchangeUplink` 上行 |

加入握手：

```json
// 客户端 → 中间服务器
{ "kind": "group.join.req", "requestId": 1001, "guid": "guid-member-a",
  "name": "Member A", "token": "<分发令牌，可选>" }

// 中间服务器 → 客户端
{ "kind": "group.join.resp", "requestId": 1001, "ok": true, "error": "",
  "groupId": 1001, "guid": "guid-member-a", "name": "Member A", "alias": "Member A" }
```

拒绝原因（`ok=false` + `error`）：

| 原因 | 触发条件 |
|---|---|
| `invalid dispatch token` | 配置了分发令牌且客户端未携带或不匹配 |
| `member was not dispatched by the server` | 上层服务器尚未鉴权该 GUID（成员记录不存在） |
| `client account does not belong to intermediate server group <id>` | 成员属于其他分组 |

> 账号密码鉴权仍使用既有的 `group.auth.req` / `group.auth.resp`，但由上层服务器处理；
> 客户端在拿到分发指令后改连分组服务器（中间服务器）并使用 `group.join.req`。

### 5.2 中间服务器 → 中心（上行协议）

复用 `group.exchange.publish.req` 的字段结构，但由中间服务器发起，身份字段由中间服务器填充（不信任客户端自报）。

```json
{
  "kind": "group.exchange.publish.req",
  "requestId": 5001,
  "guid": "intermediate-guid-1001",
  "exchange": "g1.to.g2.alerts",
  "payloadType": "alarm.v1",
  "selector": "all_online",
  "payload": "<base64>",
  "sourceGroupId": 1001
}
```

中心返回：

```json
{
  "kind": "group.exchange.publish.resp",
  "requestId": 5001,
  "ok": true,
  "messageId": "ex-7f2c...",
  "onlineTargets": 2,
  "delivered": 2,
  "error": ""
}
```

中间服务器收到后，**同步回复成员**（成员看到的是 `ok` / `onlineTargets` / `delivered`），实现成员对结果的同步可见。

### 5.3 中心 → 中间服务器（下行分发）

```json
{
  "kind": "group.exchange.deliver",
  "messageId": "ex-7f2c...",
  "exchange": "g1.to.g2.alerts",
  "sourceGroupId": 1001,
  "payloadType": "alarm.v1",
  "payload": "<base64>"
}
```

中间服务器按 `selector` 解析本组目标成员并投递（`primary` / `all_online` / `secondary`）。

### 5.4 目标成员选择器

与 `UPGRADE_PLAN.md` 第 6.5 节一致，**由服务端内部解析**，客户端不提交 GUID 列表：

| selector | 含义 |
|---|---|
| `primary` | 目标组主账号（`group_role=1`）对应的在线成员 |
| `secondary` | 目标组非主账号在线成员 |
| `all_online` | 目标组全部在线成员 |

### 5.5 安全约束

| 约束 | 落实位置 |
|---|---|
| 成员只能进入本组 | 加入时校验 `peer.groupId == config.groupId`（中间服务器不校验凭据） |
| 成员不得指定目标组/GUID/IP/端口 | 协议字段不提供这些入口；`selector` 仅接受白名单值 |
| 不信任客户端自报身份 | 组内与上行都以上线会话中的成员为准，忽略报文里的 `guid` |
| 凭据只在上层服务器校验 | 中间服务器无鉴权路径；分发令牌可选 |
| 默认拒绝 | 无启用通道 / 未知通道 → 拒绝，且不泄露其他组存在性 |
| 限流 | 每个 `(sourceGroupId, exchange)` 令牌桶，默认 60 次/分钟 |
| 大小限制 | 单条 payload ≤ 256 KiB（解码前先按 Base64 长度估算拒绝） |
| 背压 | 上行队列有界，超限直接拒绝而非阻塞事件循环 |
| 审计不含载荷 | 审计表只存元数据 |

---

## 6. 阶段划分与验收标准

| 阶段 | 内容 | 验收标准 |
|---|---|---|
| **阶段 G0：基线与骨架** | 新增 `apps/sharepanel-intermediate` 目标；`IntermediateServerConfig` 配置解析；按 `--group-id` 打开分组库；接入 `GroupServerController`；CLI `--help` 与启动日志 | 中间服务器可启动并打印所属分组；现有 `ctest` 全绿；原工程零改动 |
| **阶段 G1：组内转发** | 成员接入中间服务器；鉴权 + 分组归属校验；`group.list.req`；组内单播（`group.send.req` / `group.data.req`） | 成员 A 能收到成员 B 的消息；非本组账号被拒；跨组目标仍被拒（`cross-group delivery denied`） |
| **阶段 G2：上行汇聚** | `ExchangeUplink`：通道缓存、类型/大小/选择器校验、限流令牌桶、有界上行队列；`CenterClient`：与中心建链与 `publish.req` 响应处理；成员侧同步回复 `publish.resp` | 上行成功且成员收到 `ok=true`；无通道默认拒绝；超限/超大/非法类型被拒且有明确错误；限流生效 |
| **阶段 G3：下行分发** | 中心 → 中间服务器的 `deliver` 接收；按 selector 解析本组目标并投递 | 目标组在线成员收到 `group.exchange.deliver`；目标全离线时 `delivered=0` 且不排队 |
| **阶段 G4：审计与可观测** | 上行审计表写入与查询；中间服务器状态/指标端点；日志分级 | 审计无 payload；可按 exchange/时间筛选；指标反映上行成功失败与限流次数 |
| **阶段 G5：管理端接入** | Admin Web / UI 增加中间服务器登记与状态查看（中间服务器地址、分组 ID、在线状态、上行统计） | 管理端可登记并查看中间服务器；非超管无权操作 |
| **阶段 G6：联调与加固** | 端到端联调（中间服务器 A ↔ 中心 ↔ 中间服务器 B）；慢客户端隔离；断链重连；部署文档 | 两中间服务器跨组投递成功；中心不可达时中间服务器降级不崩；重连后恢复；全量 `ctest` 通过 |

**实施顺序建议**：G0 → G1 → G2 → G3 → G4 为必须链路；G5 为管理便利；G6 为上线前加固。第 11 章的高可用主备阶段（H0~H5）与 G 系列正交，可并行推进，见 11.17。

---

## 7. 关键实现要点

### 7.1 组内 / 跨组的路由决策点

`GroupServerController::handle` 内部对 `group.send.req` 与 `group.data.req` 统一调用 `directory_->resolveTarget(requester.groupId, targetGuid, ...)`，跨组在此被拒。

中间服务器的需求是「跨组不能直投，但要知道这是一个跨组意图，以便引导成员走 exchange 通道」。两种实现路径：

| 方案 | 做法 | 评价 |
|---|---|---|
| **A. 目录层放开** | 修改 `resolveTarget` 允许返回跨组 peer | **不采用**。破坏「客户端不得跨组直投」的核心约束，且 `UPGRADE_PLAN.md` 第 6.7 节明确禁止 |
| **B. 中间服务器侧前置判定** | 中间服务器在 `GroupSender` 之外加一层策略：先按 `targetGuid` 查该 GUID 是否属于本组；不属于则**不投递**，返回引导性错误 | **采用**。不改目录语义，跨组仍被拒（符合 `UPGRADE_PLAN.md` 第 6.1 节「现有跨组目标拒绝保持不变」） |

### 7.2 组内投递的两套实现

| 角色 | 实现 | 说明 |
|---|---|---|
| 分组服务器（旧形态） | `GroupServerController` + `GroupSender` | 鉴权、成员列表、组内单播；目标由 `resolveTarget` 校验，跨组硬拒。新形态的分组服务器（= 中间服务器）改用下方的 `IntermediateGroupProtocol` |
| 中间服务器 | `IntermediateGroupProtocol` + 自己的 `Sender` | 不鉴权；目标只在**本中间服务器的成员视图**中查找，查不到即拒绝 |

中间服务器的投递回调只做两件事：把帧发给目标连接、记账；
发送失败时把该成员从成员视图中摘除（连接已断）。

> 因为中间服务器只认识连在它自己上面的成员，跨组直投在结构上就不可能发生，
> 不依赖目录层的 `cross-group delivery denied` 兜底。

### 7.3 上行客户端的类型归属

中间服务器需要「以上行身份连接中心服务器」。既有 `sc::GroupClientConfig` 仅在客户端 SDK 可见，服务端 SDK 无对应别名。

**决策**：在服务端 SDK 内新增一个**服务端专用**的上行客户端配置类型：

```cpp
// include/SharePanel/Intermediate/CenterClient.h
struct IntermediateUplinkConfig {
    std::string host;
    std::uint16_t port = 0;
    std::string account;
    std::string password;
    std::string guid;
    std::string name;
    std::uint32_t sourceGroupId = 0;
    // ...
};
```

该类型放在中间服务器专属头文件中，而不是 SDK 门面头，避免把内部链路配置暴露成公共 API；
`SharePanelServerSdk.h` 只保留 `IntermediateServerOptions` 里的 `centerHost` / `centerPort` /
`centerAccount` / `centerPassword` / `centerGuid` / `centerName`。

**不使用**客户端 SDK 的 `GroupClientConfig`：
- 会引入头文件重定义（`sc::sdk::MqttOptions` 等两端同名类型冲突，已实测）；
- 会破坏「客户端与服务端是独立 SDK 组件」的既有架构约定；
- 会重新引入 119 个链接期重复符号的链接风险。

### 7.4 线程模型

首期中间服务器单事件循环即可（一个中间服务器一个分组，连接数 ≤ 35 量级）。理由：

- 与现有服务端 SDK 的线程模型一致，改造面小；
- `UPGRADE_PLAN.md` 第 5 节的 `SharedState` / `AuthExecutor` 是**中心端**的改造，不应成为中间服务器的前置依赖；
- 中间服务器进程天然是「一组一进程」，已经获得组间故障隔离。

后续若单中间服务器承载数百成员，再引入 `AuthExecutor` 把鉴权移出事件循环。

### 7.5 中心不可达时的降级

- 上行请求在队列满或中心断链时**直接拒绝**（返回明确错误），不做无限排队；
- 已缓存的通道策略继续用于前置校验，避免把明显非法的请求推给中心；
- 中心恢复后自动重连，队列不跨重启保留（在线实时语义）。

---

## 8. 与既有计划的关系

| 既有计划项 | 关系 |
|---|---|
| `UPGRADE_PLAN.md` 第 6 节（跨组交换，进程内 Exchange Hub） | **协议复用**。中间服务器是它的独立进程形态：客户端协议不变，跨组投递仍由中心的 Exchange Hub 完成 |
| `UPGRADE_PLAN.md` 第 5 节（分组专属端口 / 分片 / SharedState） | **并行推进，互不阻塞**。中间服务器以「一组一进程」天然满足隔离；但中心的 SharedState 改造完成后，中间服务器的上行目标解析可从数据库切换到 SharedState |
| `UPGRADE_PLAN.md` 第 7 节（管理端交换配置） | **延伸**。阶段 G5 在管理端增加中间服务器登记与状态查看，通道/路由配置仍以中心为权威 |

**结论**：本方案不重启 `UPGRADE_PLAN.md` 的阶段划分，而是在其协议基础上，以独立进程的方式落地跨组链路。

---

## 9. 风险与应对

| 风险 | 应对 |
|---|---|
| 中间服务器被误用为跨组直投跳板 | 组内/跨组判定在中间服务器侧强制，跨组一律拒绝；审计留痕 |
| 中心不可达导致上行堆积 | 有界队列 + 直接拒绝 + 令牌桶限流；不做无限缓冲 |
| 中间服务器进程数过多 | 一个中间服务器一个分组是显式部署决策；接入中心登记后可观测 |
| 上行载荷泄露 | 审计不存 payload；链路复用既有 TLS/鉴权机制（若启用） |
| 与既有 `sharepanel-node` 职责重叠 | 明确分工：node = 旧形态分组服务（带鉴权）；中间服务器 = 不鉴权的分组服务。二者协议兼容但部署位置不同 |
| 双 SDK 链接冲突 | 上行客户端类型在服务端 SDK 内新增，不引入客户端 SDK 头 |
| 协议演进 | 中间服务器与中心均按 `group.exchange.*` 语义实现，新增字段一律可选，未知字段忽略 |

---

## 10. 实施进展

### 10.1 阶段 G0/G1（已实施，已按新模型重构）

| 项目 | 落地位置 |
|---|---|
| 中间服务器配置与入口 | `include/SharePanel/SDK/SharePanelServerSdk.h`：`IntermediateServerOptions`、`IntermediateServerStats`、`IntermediateServerHandle`、`SharePanelServerSdk::startIntermediateServer` |
| 中间服务器运行时 | `include/SharePanel/Intermediate/IntermediateServerRuntime.h`、`src/intermediate/IntermediateServerRuntime.cpp` |
| 组内协议（join / list / send / data） | `include/SharePanel/Intermediate/IntermediateGroupProtocol.h`、`src/intermediate/IntermediateGroupProtocol.cpp` |
| 成员视图 | `sc::intermediate::IntermediateMemberRegistry`（同上） |
| 中间服务器应用 | `apps/sharepanel-intermediate/main.cpp`、`apps/sharepanel-intermediate/CMakeLists.txt` |
| 测试 | `tests/server_tests/intermediate_tests.cpp`（11 个用例） |

已验证的行为：

- 中间服务器（= 分组服务器）按 `--group-id` 建立，缺少该参数、`--client-port` 为 0 或未启用分组库时均返回 `Status::InvalidArgument`；
- **只有被上层服务器鉴权并分发的成员才能加入**：`group.join.req` 返回 `ok=true`、`groupId`、`guid`、`name`、`alias`；
- 未被分发的成员（上层服务器从未鉴权）被拒绝，错误为 `member was not dispatched by the server`；
- 其他分组的成员即使在其所属分组鉴权过，也被拒绝，错误为 `client account does not belong to intermediate server group <id>`；
- 配置了分发令牌时，令牌不匹配的客户端被拒绝（`invalid dispatch token`），携带正确令牌的客户端被接纳；
- `group.list.req` 只返回**连在本中间服务器上**的成员；
- `group.send.req` 的组内单播成功送达目标成员，中间服务器计数 `groupDeliveries` 增加；
- 跨组目标被拒绝（`target is not connected to this intermediate server`）：中间服务器只认识本组成员，跨组直投在结构上不可能；
- 中间服务器**没有任何凭据校验路径**：`group.auth.req` 不再被它处理，鉴权只属于上层服务器。

### 10.2 阶段 G2（已实施）

| 项目 | 落地位置 |
|---|---|
| 通道策略缓存 | `include/SharePanel/Intermediate/ExchangePolicy.h`、`src/intermediate/ExchangePolicy.cpp`（`ExchangeChannel`、`ExchangePolicyCache`、选择器白名单） |
| 限流令牌桶 | `include/SharePanel/Intermediate/TokenBucket.h`、`src/intermediate/TokenBucket.cpp` |
| 上行客户端 | `include/SharePanel/Intermediate/CenterClient.h`、`src/intermediate/CenterClient.cpp`（`IntermediateUplinkConfig`、`CenterClient`） |
| 上行汇聚器 | `include/SharePanel/Intermediate/ExchangeUplink.h`、`src/intermediate/ExchangeUplink.cpp`（校验 + 令牌桶 + 有界在途队列 + 转发） |
| 成员侧上行请求处理 | `include/SharePanel/Intermediate/ExchangeHandler.h`、`src/intermediate/ExchangeHandler.cpp` |
| SDK 接口 | `IntermediateExchangeChannelOptions`、`IntermediateServerOptions::exchangeChannels`、`IntermediateServerStats` 的上行细项计数 |
| 中间服务器命令行 | `--exchange`、`--exchange-type`、`--exchange-max-payload`、`--exchange-selector`、`--exchange-rate-limit`、`--exchange-disabled`、`--uplink-timeout-ms`、`--center-guid`、`--center-name`、`--dispatch-token` |

已验证的行为：

- 中间服务器以自己的身份（`--center-account` / `--center-guid`）向中心建链并完成 `group.auth.req` 鉴权，`IntermediateServerStats::uplinkConnected` 变为 `true`；
- 成员的 `group.exchange.publish.req` 被上行到中心，成员**同步**收到 `group.exchange.publish.resp`（`ok=true`、`messageId`、`onlineTargets`、`delivered`），且 `requestId` 与请求一致；
- 上行报文的身份字段由中间服务器填充：中心的 `guid` 是中间服务器身份，`sourceGroupId` 是本组 ID，成员的 `guid` 不被信任；
- **无通道默认拒绝**：未知通道返回 `reason=unknown_channel`，不泄露其他分组或通道是否存在；
- 类型不在白名单返回 `type_not_allowed`；选择器不在白名单返回 `selector_not_allowed`；超过通道大小上限返回 `payload_too_large`；类型为空返回 `invalid_request`；
- 令牌桶限流生效：超出 `(分组, 通道)` 速率上限的请求返回 `rate_limited`，且不会到达中心；
- 中心不可达或未启用上行时，成员立即收到明确错误（`uplink center is not connected` / `cross group uplink is disabled`），不会挂起；
- 未加入的连接使用上行通道时被拒绝（`member session is not authenticated`）。

### 10.3 与设计稿的偏差

| 设计稿 | 实际实现 | 原因 |
|---|---|---|
| 组件名为「网关 / gateway」 | 统一改为**分组服务器 / 中间服务器**（同一个组件，代码用 `IntermediateServer*`：`apps/sharepanel-intermediate`、`sc::intermediate::*`、`startIntermediateServer`） | 用户口径：网关不做成员间转发，与其他网关概念混淆；中间服务器必须能组内转发 |
| 把「分组服务器」与「中间服务器」当成两个服务器 | 明确为**同一个组件**：分组服务器 = 中间服务器，一组一进程；鉴权与分发由**上层服务器**（中心 / 管理端）完成 | 用户口径：分组服务器就是中间服务器，不是两个服务器 |
| 中间服务器复用 `GroupServerController` 完成鉴权 | 中间服务器**不鉴权**，自带 `IntermediateGroupProtocol`（`group.join.req`），鉴权留在上层服务器 | 用户口径：先由服务器鉴权并分发，中间服务器不需要鉴权；`GroupServerController` 是 `final` 且强绑数据库的鉴权路径 |
| `group.exchange.publish.req` 接入 `GroupServerController` | 由 `ExchangeHandler` 在网关数据通路上**前置拦截** | `src/group/GroupProtocol.cpp` 是双 SDK 派生文件（`tools/split_sdk_sources.py` 会重写客户端副本），改动服务端副本会让脚本重跑后不一致 |
| 通道策略存 `intermediate_channels` / `intermediate_uplink_audit` 两张表 | G2 先用**内存通道缓存**（`ExchangePolicyCache`），由配置或命令行注入 | 表结构与中心下发协议属于 G4/G5 的范围；G2 先把校验链路打通，落地表时只需替换缓存实现 |
| 限流按 `(sourceGroupId, exchange)` 令牌桶 | 同上，但当前中间服务器只服务一个分组，键仍然保留分组维度 | 与设计一致，为「一个中间服务器服务多个分组」预留 |
| 中心不可达时拒绝而非排队 | 同上：在途请求数有界（`uplinkQueueLimit`），中心断链时立即失败在途请求 | 符合 7.5 节的降级要求 |

### 10.4 阶段 G3（已实施：按目标组转发）

上层服务器按消息携带的目标组 ID 把跨组消息转发给对应的分组服务器：

- 分组服务器对应表：`sc::intermediate::CenterExchangeRouter`（`include/SharePanel/Intermediate/CenterExchangeRouter.h`、
  `src/intermediate/CenterExchangeRouter.cpp`）维护 `groupId -> 唯一分组服务器连接`，一组一服务器；
- 登记：中心用 `--group-server-account`（可重复）声明分组服务器的上行账号，鉴权成功后按
  `GroupDirectory` 解析出的组登记连接；重复组被拒绝（`duplicateGroup` 统计）；
- 路由：成员的 `group.exchange.publish.req` 必须携带 `targetGroupId`（非 0、且与源组不同）。
  源组取连接的实际登记组，不信任报文自报的 `sourceGroupId`；未登记的分组服务器不能发布；
- 转发：中心把消息封装为 `group.exchange.deliver`（含 `messageId` / `exchange` / `payloadType` /
  `selector` / `sourceGroupId` / `targetGroupId` / `payload`）发给目标分组服务器连接，
  成员同步收到 `group.exchange.publish.resp`。目标组无分组服务器时返回
  `target group server is not available`，不泄露分组是否存在；
- 下行投递：目标分组服务器的 `CenterClient` 通过 `setDeliverHandler` 接收，按 `targetGroupId`
  校验后走 `group.data.deliver` 投递给本组在线成员；`application` 携带 exchange / messageId /
  payloadType / sourceGroupId 元数据。

**客户端零改动的跨组转发（本阶段新增）**：普通客户端发来的 `group.send.req` /
`group.data.req` 不带任何分组信息，链路完全由服务端补齐：

1. 源分组服务器 `IntermediateGroupProtocol` 发现目标 GUID 不在本组 registry 时，不再拒绝，
   而是把原始帧连同会话中可信的成员 GUID 封装成 `group.cross.forward.req`
   （`sourceGroupId` = 本组，`targetGroupId` = 0 留空），经 `CenterClient::forwardCrossGroup`
   上行；客户端**立即收到 ok=true**（跨组投递异步，结果不回传）；
2. 上层服务器 `CenterExchangeRouter::handleCrossForward` 拆包，先用 `targetGuid → groupId`
   模板（缓存）比对，未命中则 `GroupDirectory::findPeerByGuid` 查库得到目标组 ID，填入后
   按对应表转发 `group.cross.deliver`；源组取连接登记组，不信任报文自报值；
3. 目标分组服务器 `CenterClient` 的 `setCrossDeliverHandler` 拆包，校验 `targetGroupId`，
   去掉分组信息，按 `messageKind` 还原成 `group.deliver` / `group.data.deliver` 发给本组成员；
   成员 GUID 取会话可信值（`envelope.senderGuid`），不信任客户端自报；
4. 上层服务器把查库结果写入 `targetGuid → groupId` 模板，下次同一目标直接命中缓存，跳过查库。

协议定义见 `include/SharePanel/Intermediate/CrossGroupProtocol.h`（header-only）。该链路与
`group.exchange.publish.req` 显式跨组发布链路并存，互不影响。

### 10.5 尚未完成（G3 剩余 / G4+）

- 下发客户端到分组服务器：`group.auth.resp` 回传「应连接哪个分组服务器」与分发令牌；
- 按 `selector` 的 `primary` / `secondary` 角色过滤（当前 `all_online` 全部投递；角色的读取
  仍需超管凭据，见已知边界）；
- 目标组全部离线时 `delivered=0` 且不排队；上下行双向统计与断链重连演练；
- 审计表 `intermediate_channels` / `intermediate_uplink_audit` 与管理端（G4/G5）。

## 11. 高可用主备与客户端双通道方案

> 本章是**设计稿**，2026-12-20 决定**暂缓实施**：当前部署形态不要求主备切换。
> 需要时按 11.17 的阶段推进，实施前先确定 11.16 的待决策项。
> 本章中**与主备无关**的部分仍可单独实施，见 11.18。
> 组件命名沿用本章：上层服务器 = 中心，分组服务器 = 中间服务器。

### 11.1 目标与非目标

**目标**

1. 分组服务器的主实例故障后自动切换到备实例，客户端无需人工干预；
2. 计划切换（升级维护）时感知是即时的，不依赖 TCP 超时；
3. 主实例恢复后形成「切换 → 回切」的闭环；
4. 切换对已连接的客户端**无感**：地址不变、令牌不变；
5. 客户端双端口（TCP + UDP）同时工作，按消息类型分工。

**非目标（首期明确不做）**

- 跨网段 / 跨机房切换；
- 一个分组多于 1 个备实例；
- 数据面复制（分组服务器本身无持久状态，不需要）；
- 用 UDP 承载文件传输等需要可靠有序的业务；
- 同一份消息在两条通道上冗余投递。

### 11.2 术语

| 术语 | 含义 |
|---|---|
| 主实例 | 当前对外服务该分组的分组服务器 |
| 备实例 | 与主同组、随时可接管的分组服务器 |
| VIP | 每组一个的虚拟地址，跨机部署时由主备共同「代表」 |
| 纪元 epoch | 每次切换 +1 的世代号，用于围栏与消息归属 |
| 租约 lease | 中心授予主实例的、有期限的接管权；到期主必须自退位 |
| 自退位 | 主失去接管权后：摘掉 VIP、关闭监听、断开全部成员、释放端口 |
| 对等链路 | 主备之间的专用连接，承载心跳与状态同步 |

### 11.3 当前基线与缺口

| 事实 | 位置 | 对主备的影响 |
|---|---|---|
| 一组只能有一个分组服务器：第二个连接被拒（`duplicateGroup`） | `CenterExchangeRouter::registerFromAuth` | **主要障碍**：备实例注册不上 |
| 分发令牌是实例静态配置（`--dispatch-token`），注册时上报，中心随 `group.auth.resp` 转交 | `IntermediateServerOptions::dispatchToken` | 备主令牌不一致；需要改为分组级或中心签发 |
| 上行只有在途请求超时定时器（250ms tick），**没有应用层心跳** | `CenterClient` | 需要新增心跳/租约 |
| 中心在下行连接断开时即知分组服务器掉线 | `SharePanelServerTcpServer.cpp` 的 disconnect handler | 崩溃场景可即时感知 |
| 客户端断连后自动重新鉴权并跟随新分发 | 客户端 `GroupRecoverySession` | **已具备**，是「无缝」的基础 |
| 分组服务器无持久状态（成员表在内存、成员记录在库） | `IntermediateMemberRegistry` | 热备不需要数据复制 |
| 跨组通道配置是本地副本（`--exchange`），中心不下发 | `ExchangePolicyCache` | 备实例若配置不一致，切换后跨组功能失效 |
| `clientHost` 在服务端 SDK 中硬编码为 `127.0.0.1` | 服务端 SDK 的上行配置 | **必须先修**：它是「上报接入地址」的唯一来源 |

### 11.4 两种部署形态

#### 11.4.1 跨机：浮动 IP（主线）

主备位于**同一二层网段**，每组一个 VIP（建议专用段，例如 `2.10.0.0/24`）：

```text
主实例 (host-a)                        备实例 (host-b)
  持有 VIP 2.10.0.1/32                  持有租约，心跳在线，不接管
  监听 2.10.0.1:19101
```

- 地址恒定：VIP 由主备共同「代表」，中心下发的地址永不变化；
- 主故障 → 备接管 VIP → 客户端按原地址重连即落到备；
- 前提：同网段、具备特权网络操作、**共享同一个分组库**。

#### 11.4.2 同机：端口接管（降级方案）

主备在同一台机器上，**共用同一个端口**，由主持有监听套接字，备不监听：

- 同一时刻只有一个进程能 bind 同一端口 → **端口互斥本身就是围栏**；
- 实测（本机 Qt 6.12 / MinGW）：第二个监听者被拒（`The bound address is already in use`）；主 `close()` 后可立即重新绑定（TIME_WAIT 不阻塞监听套接字）；同一个 `QTcpServer` 对象 `close()` 后可再次 `listen()`；
- 本仓库 `TcpServerChannel::close()` 已经同时做了「关监听 + 断开全部成员连接 + 清空发送队列」，正好是自退位需要的动作。

该形态**不需要 VIP、不需要特权、不会脑裂**，但只适用于同机。

### 11.5 仲裁模型

#### 11.5.1 为什么对等心跳不能单独决定

主备之间的心跳链路是**对称**的：它断了两边都看见。对等仲裁会撞上两难：

- 主看见备失联 → 若主降级：备可能只是网络抖动 → 白白丢可用性；
- 主不降级 → 备据此接管 → 跨机场景下备的 bind 必然成功 → **脑裂**。

同机场景里「备 bind 失败」化解了这个两难（主不降级也无妨，备接管不了）。**跨机没有这层保护**，必须引入第三方仲裁者 —— 上层服务器正好承担这个角色。

#### 11.5.2 中心租约与排序规则

中心维护每组的仲裁状态：

```text
GroupEndpointState {
    groupId
    activeInstanceId      // 当前主
    activeEpoch           // 纪元，每次切换 +1
    activeDispatchToken   // 当前有效令牌
    leaseUntilUs          // 主租约到期时间
    instances[] {         // 所有已注册实例
        instanceId, role, host, port, vip,
        capabilityVersion, lastHeartbeatUs, leaseUntilUs, state
    }
}
```

主实例周期续租；**租约到期即自退位**（摘 VIP、告别 ARP、关监听、断成员、释放端口）。

**排序规则（保证脑裂窗口 ≈ 0 的关键）**：

| 参数 | 含义 | 建议 |
|---|---|---|
| `T_primary` | 主失去中心联系后到自退位的宽限 | 12s |
| `T_center` | 中心判定主已死、可提升备的等待 | 15s（**必须 > T_primary**） |

事件顺序因此恒定：

```text
T0              主失去与中心的联系
T0+T_primary    主自退位（已经不服务）        ← 旧主先退场
T0+T_center     中心提升备 → 备接管 VIP       ← 此时旧主已退场
```

⇒ 备开始服务时旧主一定已经停止服务，**脑裂窗口 ≈ 0**；代价是 `T_center - T_primary` 的可用性空窗。

#### 11.5.3 对等链路的定位

对等链路**不参与决定**，但值得建立：

1. **第二证据源**：备发现主失联 → 立即上报中心 → 中心交叉验证自己也看到主的上行异常 → 两个独立证据一致 → 提前进入提升流程，不必干等 `T_center`（但仍须保证 `T_primary` 已过，否则会拉长脑裂窗口）；
2. **状态同步的载体**：见 11.10；
3. **降低空窗**：中心可把提升条件从「租约到期」改为「上行硬断 + 对等确认 + `T_primary` 已过」。

### 11.6 接管步骤（跨机）

```text
中心：提升备 → 经控制通道下发 promote {epoch, leaseMs, dispatchToken}
  │
  ├─ 备：ip addr add 2.10.0.1/32 dev eth0          ← 需 CAP_NET_ADMIN
  ├─ 备：arping -U -I eth0 2.10.0.1                 ← 免费 ARP，需 CAP_NET_RAW
  │        （交换机/网关的 ARP 表把 2.10.0.1 改指到备机 MAC）
  ├─ 备：监听 2.10.0.1:19101，开始接纳成员
  └─ 中心：分发信息仍指向同一 VIP（地址不变），只有令牌/纪元更新
```

- **权限是硬前提**：分组服务器需要 `CAP_NET_ADMIN` + `CAP_NET_RAW`，或由一个特权 helper 代为执行 `ip` / `arping`；
- **跨机上两台机器 bind 同一个 VIP:PORT 不冲突**（各自的协议栈认为 VIP 是本地地址），因此 **bind 不能作为仲裁**，必须靠中心租约；
- **ARP 陈旧窗口**：主崩溃后 ARP 表仍指向已死的 MAC，客户端重连会失败，直到备发出免费 ARP。⇒ 免费 ARP 的及时性直接决定切换窗口，中心推送 UDP 通知必须与之同时发生。

### 11.7 完整时序

#### 11.7.1 主崩溃

```text
T0        主崩溃 → 端口与 VIP 由 OS 释放，ARP 表仍指向旧 MAC
T0        中心：上行 TCP 断开 → 立即标记主 lost，开始计时 T_center
T0        备：对等心跳超时 → 上报中心「对端不可达」；备先 bind VIP:PORT 备用
T0+T_center  中心提升备 → 备发免费 ARP（ARP 表更新）→ 备开始服务
T0+Δ     客户端 TCP 断开 → 按原地址重连 → 落到备（VIP 地址未变）
```

#### 11.7.2 主假死（端口与 VIP 都还在）

```text
T0             主无响应
T0+T_primary   主自退位：摘 VIP、告别 ARP、关监听、断成员
T0+T_center    中心提升备 → 备绑定 VIP + 免费 ARP → 服务
```

空窗 = `T_center - T_primary`。

#### 11.7.3 计划切换（升级维护）

```text
1  运维触发
2  中心 demote 主 → 主立即自退位（摘 VIP、告别 ARP、断成员）→ 客户端立刻感知断开
3  中心 promote 备 → 备绑定 VIP + 免费 ARP
4  中心经 UDP 向客户端推送切换通知（让客户端立即重试，而不是等退避）
5  客户端按原地址重连 → 落到备
```

主动断连让感知是**即时**的，这是计划切换远快于故障切换的原因。

#### 11.7.4 回切（failback，闭环）

```text
主恢复 → 以 standby 身份注册并取得租约 → 保持待命
      → 满足健康窗口（连续健康 ≥ H）→ 按策略决定是否回切
回切 = 又一次 demote/promote + 免费 ARP + 客户端重连，代价与故障切换对称
```

建议：**默认不自动回切**（避免刚恢复又断一次），由运维在维护窗口触发。

### 11.8 客户端行为

地址恒定 + 令牌分组级固定 ⇒ **客户端不需要知道切换发生过**：

| 事项 | 要求 |
|---|---|
| 重连 | 按**原地址**重连（VIP:PORT），不换地址、不重新鉴权 |
| 退避 | 建议 200~500ms + 随机抖动；1s 退避会把毫秒级切换感知拖成秒级 |
| 容忍 | 切换瞬间 ARP 未更新 → 前几次重连失败，客户端要能继续重试而不是报错退出 |
| 令牌 | 分组级固定（主备同值），这样客户端手上的令牌在新主上依然有效 |
| UDP 通知通道 | **可选的加速器**：中心在提升备的同一刻推 UDP，客户端立即重试；不承担地址分发职责 |

### 11.9 客户端双端口（TCP + UDP 同时工作）

采用**分工**而非冗余：

| 通道 | 承载 | 理由 |
|---|---|---|
| TCP | 文件传输、可靠消息、需要回执的操作（push/pull、目录同步） | 分块、校验、续传、`.part` 临时文件、慢客户端背压都建立在可靠有序之上 |
| UDP | 状态上报、成员列表刷新、心跳、实时轻量消息 | 轻量、低延迟、不要求可靠 |

**不做同一份消息双通道冗余投递**：那需要补去重标识与跨通道顺序保证，收益（单链路卡死时仍可通信）在局域网里很少兑现 —— 卡死通常是主机/网络层面，两条链路一起坏。

**双通道对切换没有帮助**：主故障时两条通道一起死、一起重建；且 TCP 有明确的断连事件、UDP 没有，所以在故障切换里 TCP 天然是主力，UDP 反而会拖慢「是否还活着」的判定。**切换只作用在 TCP 上**。

实现要点：

- 成员注册表当前以 guid 为键（`IntermediateMemberRegistry::join`），一个成员的第二条连接会顶掉第一条 → 需改为 (guid, transport) 复合键；
- 投递按目标成员的可用传输选择；`GroupSender` 目前按单一 `target.transport` 分派，需要扩展；
- 客户端要管理两条会话的生命周期与独立重连。

### 11.10 缓存同步

| 缓存 | 必要性 | 建议 |
|---|---|---|
| **交换通道配置**（exchangeId、允许类型、大小上限、选择器、限流） | **必须**：备上没有它，切换后跨组发布全被判 `unknown_channel` | **中心在连接建立时下发**（本就欠缺的机制）→ 备上线即有；主备互传只作中心不可达时的兜底 |
| **分发令牌 / 纪元** | 必须一致 | 分组级固定 + 中心下发当前纪元 |
| 期望成员表（guid/name/alias） | 仅提示：备机的 `connectionId` 与主完全不同，无法用于投递 | 同步，用于切换后立刻显示成员列表、判断谁还没回来 |
| 成员连接 ID | 无意义 | 不同步 |

同步方式：复用对等链路，主在配置变更时推送，并周期性全量同步；冲突以**纪元大者为准**。

### 11.11 协议与配置扩展

| 消息 / 配置 | 方向 | 作用 |
|---|---|---|
| `group.auth.req` 扩展 | 实例 → 中心 | 增加 `instanceId`、`role`（primary/standby）、`capabilityVersion`；`clientHost` 改为上报 VIP 或真实地址 |
| `group.instance.register.resp` | 中心 → 实例 | 下发 `epoch`、`leaseMs`、`dispatchToken`、当前角色与主备状态 |
| `group.instance.heartbeat` | 实例 → 中心 | 续租；响应带当前纪元与租约剩余时间 |
| `group.instance.demote` | 中心 → 实例 | 退位：摘 VIP、告别 ARP、关监听、断成员、释放端口 |
| `group.instance.promote` | 中心 → 实例 | 接管：绑定 VIP、发免费 ARP、开始接纳 |
| `group.instance.switch.notice` | 中心 → 客户端（UDP） | 切换通知：让客户端立即重试 |
| `peer.heartbeat` / `peer.state` | 备 ↔ 主 | 对等心跳与状态同步（11.10） |

中心侧注册表改造：**一组允许多实例**（主 + 备并存），并允许**新实例替换已死的实例**（现在一律按 `duplicateGroup` 拒绝）。

### 11.12 延时与脑裂窗口

| 场景 | 脑裂窗口 | 可用性空窗 | 备注 |
|---|---|---|---|
| 主崩溃 | ≈0 | ≈`T_center` + ARP 更新延迟 | 客户端重连受 ARP 陈旧影响 |
| 主假死 | ≈0（`T_primary < T_center` 保证主先退） | `T_center - T_primary` | 取 12s/15s 则空窗 ≈3s |
| 计划切换 | 0 | ≈0（主动断连，客户端立即重连） | 感知即时 |
| 回切 | 0 | 同计划切换 | 代价与故障切换对称 |

### 11.13 部署要求

| 项 | 要求 |
|---|---|
| 网段 | 主备**同网段**（VIP 需要免费 ARP） |
| 地址规划 | 每组一个 VIP，建议专用段（`2.10.0.0/24`） |
| 端口 | 每组一个固定端口，主备共用 |
| 共享存储 | **跨机必须 PostgreSQL**（SQLite 文件不能跨机共用）；三工程均已支持 |
| 权限 | 分组服务器需 `CAP_NET_ADMIN` + `CAP_NET_RAW`，或由特权 helper 执行 `ip` / `arping` |
| 编排 | systemd 模板单元两份实例（`sharepanel-group@<groupId>-<role>`） |

### 11.14 改造清单

| 角色 | 改造 |
|---|---|
| **上层服务器** | ① 一组多实例注册与「替换已死实例」；② 租约签发/续期/回收；③ 提升/退位指令；④ **交换通道配置下发给分组服务器**；⑤ 切换事件的 UDP 推送；⑥ 仲裁排序规则 `T_center > T_primary`；⑦ 分发令牌改为分组级 |
| **分组服务器（主）** | ① 租约续期与**自退位**；② 上报 VIP 与实际接入地址；③ primary/standby 状态机 |
| **分组服务器（备）** | ① standby 模式（不接管 VIP，只维持租约与对等心跳）；② 提升后绑 VIP + 免费 ARP；③ 通道配置缓存（中心下发） |
| **客户端 SDK** | ① 快速重连 + 抖动 + 容忍连不上；② 可选：到中心的 UDP 控制通道（加速）；③ 令牌分组级固定 |
| **中间服务器（分组服务器进程）** | ① 启动参数 `--role`、`--instance-id`、`--vip`；② 严格端口/参数解析（已在上游修复）；③ 成员注册表支持双传输 |

### 11.15 风险

| 风险 | 后果 | 应对 |
|---|---|---|
| 脑裂 | 同组两个实例同时服务 | 排序规则 `T_center > T_primary`；主自退位；同机形态另有端口互斥兜底 |
| 误切换 | 网络抖动导致不必要的切换 | 租约取足够长；同机形态的误判代价为零（bind 失败即无害） |
| 切换窗口消息丢失 | 文件传输中断 | 客户端可见失败 + 重试；跨组上行仍是 best-effort |
| 重连风暴 | 切换瞬间全体成员同时重连 | 指数退避 + 抖动 + 鉴权限流 |
| ARP 陈旧 | 客户端重连连不上旧 MAC | 提升后立即发免费 ARP；与 UDP 通知同时 |
| 通道缓存漂移 | 备实例跨组行为与主不一致 | 通道配置改为中心下发 |
| 跨机共享库不可用 | 切不过去 | 跨机必须 PostgreSQL；部署检查项 |
| 特权缺失 | 无法绑定/抢占 VIP | systemd `AmbientCapabilities` 或特权 helper |

### 11.16 待决策项

1. **首期形态**：跨机（VIP）还是同机（端口接管）？跨机是主线，但同机实现代价低得多。
2. **VIP 段**：是否采用专用段（如 `2.10.0.0/24`）？
3. **特权方案**：分组服务器直接带 `CAP_NET_ADMIN`+`CAP_NET_RAW`，还是特权 helper 代理？
4. **`T_primary` / `T_center`**：12s/15s（空窗 3s，脑裂≈0）还是更激进？
5. **回切策略**：永不自动 / 健康窗口后自动 / 人工触发（建议人工或长健康窗口自动）。
6. **对等链路**：是否建立？建议建立，但明确它只作第二证据源与加速器，不参与仲裁决定。
7. **令牌**：分组级固定（切换不依赖中心刷新）还是纪元级（客户端必须回中心）。
8. **通道配置**：中心下发（推荐，顺带补上欠缺的机制）还是主备互传为主？
9. **客户端 UDP 控制通道**：做（毫秒级感知）还是不做（退化为秒级）？
10. **客户端双端口**：是否纳入首期？它与切换正交，可独立排期。

### 11.17 阶段划分

| 阶段 | 内容 | 验收 |
|---|---|---|
| **H0 前置** | `clientHost` 改为可配置；上行增加应用层心跳与续租；中心注册表扩为一组多实例 + 允许替换已死实例；令牌改分组级 | 主备能同时注册；standby 不接管 |
| **H1 租约与自退位** | 中心租约签发/续期/回收；主自退位（摘 VIP、关监听、断成员）；排序规则落地 | 主假死 → `T_primary` 后主自动退场；`T_center` 后备接管 |
| **H2 跨机接管** | VIP 绑定与免费 ARP；通道配置中心下发；分发信息指向 VIP | `kill -9` 主 → 客户端按原地址自动重连并恢复收发；跨组发布在切换后仍可用 |
| **H3 计划切换与回切** | 管理端触发切换；主动退位；回切策略与健康窗口 | 维护窗口内切换，感知即时；回切闭环可演练 |
| **H4 客户端侧** | 快速重连 + 抖动；可选 UDP 控制通道；双端口分工 | 切换感知 ≤ 100ms；重连风暴可控 |
| **H5 演练与加固** | 分区演练、反复切换演练、权限与部署检查 | 演练通过；部署文档与检查表就绪 |

### 11.18 与主备无关、仍可单独实施的部分

主备切换暂缓，但本章有四项内容是**独立缺陷或独立功能**，与是否做主备无关，可以单独排期：

| 项 | 性质 | 收益 | 改造面 |
|---|---|---|---|
| **`clientHost` 可配置** | 缺陷 | 服务端 SDK 目前把上报给中心的接入地址硬编码为 `127.0.0.1`；任何**跨机**部署（哪怕不做主备，只是把分组服务器放到另一台机器）拿到的都是错地址 | 服务端 SDK 一处赋值 + 分组服务器一个启动参数 |
| **交换通道配置由中心下发** | 既有欠缺的机制 | 通道配置（exchangeId、允许类型、大小上限、选择器、限流）目前只来自本地命令行参数；改配置要改启动参数并重启，且多个实例之间容易漂移 | 中心在分组服务器连接建立时下发；分组服务器用缓存替换本地配置 |
| **客户端快速重连** | 体验改进 | 客户端 `GroupRecoveryOptions::reconnectDelayMs` 默认 1000ms，分组服务器因任何原因重启后，客户端恢复要等秒级；改为 200~500ms + 抖动可显著加快恢复 | 客户端 SDK 一个参数 + 抖动 |
| **客户端双端口分工** | 独立功能 | TCP 走文件与可靠消息、UDP 走状态与实时轻量消息；不涉及切换 | 中间服务器的 UDP 监听与协议、成员视图按（成员 + 传输）索引、客户端双会话 |

另有一项**弱相关**：中心注册表现在对「同组第二个分组服务器」一律按 `duplicateGroup` 拒绝。即使不做主备，这个限制也偏严——一个分组服务器的连接断掉后，同组的新实例在旧实例被清理前注册不上。放宽它（允许替换已断开的实例）是主备的前置，但也可单独做。

## 12. 分组服务器卡死检测与自愈方案

> 本章是**设计稿**，2026-12-20 编写。主备切换（第 11 章）暂缓，但**卡死**问题独立存在且影响所有部署形态，因此本章不依赖第 11 章即可实施。
> 通用守护进程（`d:\CodeBudd\SHarePanelSupervisor`）承担其中的「进程外看门狗」角色。

### 12.1 问题：卡死与退出的区别决定了它的隐蔽性

- 进程**退出** → 内核发 RST/FIN → 客户端与中心**立刻**感知；
- 进程**卡死**（事件循环阻塞、死锁、长时间不返回）→ 内核照常收发，TCP 连接「看起来是好的」→ 双方都以为正常；
- 更糟的是：端口**仍在 listen**，客户端重连会被内核接受（进 accept 队列）但服务不响应 → 客户端可能**误判为已连接**，比「连不上」更难排查。

### 12.2 当前缺口（已核实）

| 机制 | 现状 | 能发现卡死吗 |
|---|---|---|
| 上行链路探活 | `CenterClient::handleTimeout` **只检查在途请求**；没有在途请求时中心什么都不知道 | ❌ |
| 客户端应用层心跳 | `TcpHeartbeatOptions::enabled` **默认 false**；独立客户端进程**未接心跳参数** | ❌ |
| 服务端心跳应答 | 已在**事件循环内**处理，默认开启 | ✅（一旦客户端启用心跳） |
| TCP keepalive | 代码中**从未设置**；内核默认约 165s 才探活，且只对「进程死」有效 | ❌ |
| 进程外看门狗 | 原守护进程只管退出，**无法发现卡死** | ❌ |
| 进程内看门狗 | 无 | ❌ |
| 中心侧租约 | 无 | ❌ |
| TCP 断开事件 | 有 | ✅ 仅覆盖进程退出 |

⇒ **进程卡死当前完全无法被发现**，整条链路会静默地「假活」。

### 12.3 四层机制（互补，缺一不可）

| 层 | 位置 | 作用 | 依赖 |
|---|---|---|---|
| **L1 进程内看门狗** | 分组服务器进程内，独立线程 | 事件循环活性检测；超时则抓各线程栈并自杀 | **已实施**（`sc::ProcessWatchdog`，服务端 SDK 内的 `SharePanel/Runtime/ProcessWatchdog.h`） |
| **L2 进程外看门狗** | 通用守护进程 | 按健康探针判定子进程卡死 → 杀掉并重启 | **已实施**（`d:\CodeBudd\SHarePanelSupervisor`，tcp/http/exec/file 四种探针）；**分组服务器必须用 exec 心跳探针**：tcp 探针只做一次连接，卡死时端口仍在 listen，探针永远「成功」（见 12.9.7 遗留问题 4） |
| **L3 应用层心跳** | 客户端 ↔ 分组服务器 | 客户端在秒级判定分组服务器失联并上报 | **已实施**（客户端 SDK 的 `GroupRecoverySession`：心跳默认 3s/2s、指数退避加抖动、区分不可达与卡死、上报 `group.server.report`） |
| **L4 中心侧标记** | 上层服务器 | 收到客户端/守护进程的上报后，停止向不可用实例派发 | **已实施**（W3：`CenterExchangeRouter` 标记降级组并停止下发分发信息；分组服务器的优雅退出（draining）也已接线） |

**L1 的要点**：看门狗线程**不获取任何共享锁**（否则全局死锁时它自身也被卡住），只读一个原子时间戳；事件循环内的定时器负责更新该时间戳。判定超时后：抓现场（Linux 读 `/proc/<pid>/task/*/stack` 与各线程 `wchan`，有 gdb 则 `thread apply all bt`）→ 落日志 → `_exit(非0)` 主动退出，交给守护进程或 systemd 重启。

已实施的形态：`sc::ProcessWatchdog`（服务端 SDK 的 `SharePanel/Runtime/ProcessWatchdog.h`）。

| 项 | 说明 |
|---|---|
| 线程 | 独立线程，命名 `sharepanel-watchdog`；不取应用的任何锁，只读原子计数 |
| 心跳 | 事件循环内的 `QTimer` 更新原子时间戳；事件循环一卡，心跳即停 |
| 诊断 | 写明「事件循环静默多久」、PID；Linux 附各线程的内核等待点与调度状态，有 gdb 时附线程栈 |
| 退出 | `_exit(70)`，不经由应用的退出路径（事件循环可能正持有锁） |
| 参数 | `--watchdog-timeout-ms`（默认 30000，0 关闭）、`--watchdog-dump`（诊断文件）、`--watchdog-self-test-ms`（自检：故意阻塞事件循环） |
| 环境变量 | `SHAREPANEL_WATCHDOG_TIMEOUT_MS`、`SHAREPANEL_WATCHDOG_DUMP` |

实测（独立分组服务器二进制，事件循环阻塞 20s、看门狗超时 2s）：**2001 ms 判定卡死 → 写出诊断 → 退出码 70**；正常运行 20 s 未误触发。

**L2 的要点**：守护进程是**进程外**的，因此不受被看门对象卡死影响。它通过**健康探针**判定卡死（TCP 连接 / HTTP / 执行命令 / 文件新鲜度），连续失败达阈值后按策略 `kill`（终止并重启）或 `report`（只记录）。这是跨平台的「进程外看门狗」，Windows 上同样可用。

**L3 的要点**：服务端的心跳应答**已在事件循环内**，事件循环一卡必然不应答 → 客户端可判定失联。客户端还应把「连不上 / 心跳超时」**上报上层服务器**，供 L4 使用。

### 12.4 客户端断线重连

现状：`GroupRecoverySession` 有重连循环（断连 → 重新向上层服务器鉴权 → 跟随新分发 → 重连），但**重试间隔默认 1000ms、无抖动、无心跳**。

| 事项 | 现状 | 应改为 |
|---|---|---|
| 心跳 | 未启用 | 启用，建议 `interval=3~5s`、`timeoutMultiplier=2`（判定 6~10s，远快于默认的 15s×3=45s） |
| 退避 | 固定 1s | 指数退避 + **随机抖动**（全体成员同时断开时无抖动会打崩服务端） |
| 失败分类 | 不区分 | 区分「连接被拒」（未在监听）与「连上但无响应」（**卡死**），后者要上报中心 |
| 状态暴露 | 仅 `authenticated` | 增加连接状态与最后一次错误，供上层应用提示「分组服务器不可用」而不是静默重试 |
| 连续失败 | 无上限 | 设上限并向上层暴露，避免无限静默重试 |

**已实施（W0）**：心跳默认 3s 间隔 / 2s 超时，退避为指数 + 抖动，失败分类为 `Unreachable`（连不上）与 `Unresponsive`（连上了不响应），状态通过 `GroupConnectionStatus` 与 `setStatusHandler()` 暴露，未能分类的失败仍按退避重试。实测：分组服务器事件循环被卡住时，客户端在秒级判定「卡死」并上报上层服务器。

**2026-12-20 补充**：演练发现心跳超时计时器被每次心跳发送重新启动（见 12.9.7 第 1 项），心跳间隔短于超时时限时卡死永远不会被发现。客户端 SDK 已改为「同一时刻只有一个心跳在途，超时从发出那一刻起算」，并补了回归用例与真实链路复验（间隔 1 s / 超时 2 s：修复前 30 s 无察觉，修复后 2.0 s 判定卡死）。

### 12.5 分组服务器退出

现状：`TcpServerChannel::close()` 已能「关监听 + 断全部成员 + 清空发送队列」；`SIGINT/SIGTERM` 会退出。但**退出顺序**与**中心侧感知**不对：

```
现状：进程没了 → 内核 RST → 客户端与中心感知

应为（优雅退出）：
1 通知中心「本实例下线」→ 中心把它从分发表摘除（draining），停止派发
2 断开全部成员连接 → 客户端立刻感知（不用等超时）
3 关闭监听 → 释放端口
4 以非 0 退出码退出，让守护进程知道这是计划内退出（不计入异常重启）
```

这样「计划重启」与「崩溃」在中心侧可区分，客户端也能拿到明确错误而不是「连不上」。

**已实施（W3）**：优雅退出的四步顺序已落地，协议为新增的两类报文：

| 报文 | 方向 | 字段 | 作用 |
|---|---|---|---|
| `group.server.report` | 客户端 → 上层服务器 | `kind` / `requestId` / `guid` / `reason` / `error` / `host` / `port` | 客户端报告分组服务器不可用；`reason` ∈ `unreachable`（连不上） \| `unresponsive`（连上了但不响应 = 卡死） \| `available`（又好了） |
| `group.server.report.resp` | 上层服务器 → 客户端 | `kind` / `requestId` / `ok` / `error` | 回答；`ok=false` 的典型原因是「连接未鉴权」 |
| `group.server.offline` | 分组服务器 → 上层服务器 | `kind` / `requestId` / `guid` | 实例主动下线（计划重启 / 计划停机） |
| `group.server.offline.resp` | 上层服务器 → 分组服务器 | `kind` / `requestId` / `ok` / `error` | 回答；`error=drained` 表示已从分发表摘除 |

上层的判定规则（`CenterExchangeRouter`）：

| 情形 | 处理 |
|---|---|
| 未鉴权的连接上报 | 拒绝（`ok=false`），**不计入**统计；否则任何人都能把某个组的成员挡在分组服务器之外 |
| 已鉴权客户端上报 `unresponsive` / `unreachable` | 该组标记为**降级**：**新成员**不再拿到分发信息（`group.auth.resp` 不带 `groupServerHost`/`groupServerPort`），跨组路由也跳过该实例；**回访成员**（同一条中心连接已为该组鉴权过，或请求带上该实例的分发令牌）仍拿到分发信息 —— 否则它回不来，也就无法上报恢复 |
| 已鉴权客户端上报 `available` | 清除降级标记，恢复下发 |
| 分组服务器上报 `group.server.offline` | 该实例立即从分发表摘除（**不是**降级，是「此刻没有分组服务器」）；新实例重新注册后自动恢复下发 |
| 实例重新注册（`group.auth.req`） | 清除降级标记（重启后的实例是活的，旧报告已过时） |

> **降级的解除有两条路径**：分组服务器重新注册（实例重启），或客户端上报 `available`
> （成员重新加入成功）。第二条路径要求降级组仍把分发信息发给**回访成员**，
> 否则成员拿不到地址、回不来，「上报恢复」也就无从谈起。
> 演练（12.9.5 的 D3）曾发现这条死锁，2026-12-20 已修复并复验。
> 另：成员上报带分组 ID，中心以该连接已鉴权的分组为准归属，
> 实例死亡后上报不再落空；回退到 `host:port` 反查时也必须命中所鉴权的分组。
> 两项均见 12.9.7。

分组服务器侧的停机顺序（`apps/sharepanel-group-server/main.cpp` 的 `drainAndStop`）：
先通知中心（最多等 2 s）→ 断开全部成员并释放监听端口 → 以**退出码 75** 结束（0 会被误当成「任务跑完」，70 是看门狗的自杀码，75 表示计划内停机）。

> Windows 下无法把控制台控制事件投递给后台启动的进程，因此优雅退出另有自检开关 `--drain-self-test-ms`（环境变量 `SHAREPANEL_DRAIN_SELF_TEST_MS`）：到点后按计划内停机走一遍完整流程，便于在任意平台验证。

运维可见性：上层服务器把分组服务器的事件（标记不可用、恢复、主动下线）打印到日志，并计入 `reportsReceived` / `instancesDegraded` / `offlineReceived` / `instancesDrained` 统计。

### 12.6 改造清单

| 角色 | 改造 | 阶段 |
|---|---|---|
| 分组服务器进程 | L1 进程内看门狗（活性 + 抓栈 + 自杀）；`sd_notify(WATCHDOG=1)` 周期上报（Linux 备选）；优雅退出的四步顺序；启动参数 `--watchdog-timeout` 等 | W1 |
| 通用守护进程 | L2 健康探针（TCP/HTTP/exec/file）+ 连续失败阈值 + `kill`/`report` 策略；多进程与配置文件 | **已实施**（`d:\CodeBudd\SHarePanelSupervisor`，见其 README） |
| 客户端 SDK | 启用并参数化心跳；指数退避 + 抖动；失败分类与上报；连接状态暴露 | W0 |
| 独立客户端进程 | 接线心跳参数 | W0 |
| 上层服务器 | 接收「分组服务器不可用」上报 → 标记实例并停止派发；可选租约 | **已实施**（W3；租约未做，当前靠上报 + 优雅退出的 draining） |

### 12.7 阶段划分与验收

| 阶段 | 内容 | 验收 |
|---|---|---|
| **W0** | 客户端心跳接线 + 退避抖动 + 失败分类与上报 | ✅ 已实施：客户端 SDK 的 `GroupRecoverySession` 启用心跳（默认 3s/2s）、指数退避加抖动、区分「不可达」与「卡死」并上报上层服务器（`group.server.report`）、暴露连接状态与最后错误；上游 `sharepanel-node` 客户端模式接入内置心跳 |
| **W1** | 分组服务器进程内看门狗 | ✅ 已实施：`sc::ProcessWatchdog` 在独立线程里监视事件循环活性，超时则写出诊断并以退出码 70 结束进程；分组服务器与中间服务器均已接线（`--watchdog-timeout-ms` / `--watchdog-dump`），并提供 `--watchdog-self-test-ms` 自检开关 |
| **W2** | 通用守护进程的健康探针与卡死处置 | ✅ 已实施：`d:\CodeBudd\SHarePanelSupervisor` 支持 tcp/http/exec/file 四种探针、连续失败阈值与 `kill` 处置；守护进程在阈值内判定卡死并杀掉重启，子进程被拉起后客户端自动恢复 |
| **W3** | 中心侧：不可用标记 + 停止派发；优雅退出协议 | ✅ 已实施：客户端上报 `group.server.report` 后，中心把该组标记为降级并停止下发分发信息（实测：上报后再来的客户端拿不到 `groupServerHost`/`groupServerPort`），跨组路由同时跳过该实例；实例重新注册或客户端上报 `available` 后恢复。优雅退出协议 `group.server.offline` 已接线：实例先通知中心（中心回 `drained` 并摘除分发），再断开成员、释放端口，以退出码 75 结束（实测退出码 75，中心随后不再下发该组）。未鉴权连接的上报被拒绝 |
| **W4** | 演练：卡死、崩溃、重启风暴、网络抖动 | 演练记录与检查表 | ✅ 已演练（2026-12-20，四个场景全部实测，记录与检查表见 **12.9**）：卡死四层检测全部生效（看门狗 1502 ms 判定并以 70 退出、exec 探针 7.5 s 拉起新实例、客户端 2011 ms 判定 unresponsive、中心停止派发），崩溃 1.2 s 自愈，重启风暴 4 次后退避并进入隔离态，短抖动不误报；演练暴露 6 项问题（见 12.9.7）：第 1~3 项已于同日修复并复验（心跳超时计时器不再被每次心跳重置；降级组把地址重新发给回访成员，客户端可自愈；上报带分组 ID，实例死亡后也能归属），其余 3 项待处理，其中「守护进程 tcp 探针看不见卡死」需在部署模板里写明用 exec 心跳探针） |

### 12.8 部署侧的备选：systemd

Linux 上也可以用 systemd 代替通用守护进程承担 L2：

```ini
[Service]
Type=notify
NotifyAccess=main
WatchdogSec=30
Restart=always
```

通知须由**事件循环内**的定时器发出：事件循环卡住 → 通知停发 → systemd 判定卡死 → 杀进程重启。

两条路径的取舍：

| | 通用守护进程 | systemd |
|---|---|---|
| 跨平台 | ✅ Windows / Linux | ❌ 仅 Linux |
| 进程内看门狗 | 不需要（探针在外部） | 不需要（外部 watchdog） |
| 抓卡死现场 | 需应用侧配合（L1） | 需应用侧配合（L1） |
| 多进程统一管理 | ✅ 一个配置管多个 | 多个单元 |
| 依赖 | 无 | systemd |

两者可并存：守护进程管多进程与跨平台，systemd 只作为开机自启的容器。

### 12.9 W4 演练记录与检查表（2026-12-20）

#### 12.9.1 演练环境

| 角色 | 进程 | 参数要点 |
|---|---|---|
| 上层服务器（中心） | `sharepanel-node.exe --mode server` | `--tcp-port 19562`；`--group-server-account e2e-gs-a/e2e-gs-b` |
| 分组服务器 A（1001 组） | `sharepanel-group-server.exe` | `--client-port 19101` |
| 分组服务器 B（1002 组） | 同上 | `--client-port 19102` |
| 客户端 | 客户端 SDK 的 `GroupRecoverySession` | 心跳 3 s / 超时 2 s；退避 500 ms→8 s + 抖动 |
| 守护进程 | `sharepanel-supervisor.exe` | A 用 exec（心跳）探针、B 用 tcp 探针；默认重启策略 `maxRestarts 5 / 窗口 60 s`，风暴场景单独收紧为 `3 / 30 s` |

演练工具（一次性，放在各工程的 `build/` 下，**不入库**）：

| 工具 | 位置 | 作用 |
|---|---|---|
| 冻结器 | `SHarePanelSupervisor/build/freeze` | 挂起 / 恢复目标进程的全部线程，制造「进程活着、端口还在 listen、事件循环停摆」；`--pid <pid>` 精确指定，`--resume --pid <pid>` 恢复 |
| 客户端探针 | `SHarePanelClient/build/w4_probe` | 逐条打印连接状态变迁（state / failure / 连续失败数 / 重连次数 / 退避时长），并可手工发 `group.server.report` 读中心应答 |
| 心跳探针 | `SHarePanelClient/build/health_probe` | 发一次心跳并等应答；守护进程的 exec 探针用它（普通 TCP 连接无法发现卡死） |

> 上游工程 `d:\CodeBudd\SHarePanel` 在本次演练期间同样保持只读。

#### 12.9.2 场景 A：卡死

| 编号 | 注入方式 | 期望 | 实测 | 结论 |
|---|---|---|---|---|
| A1 | `--watchdog-self-test-ms 4000 --watchdog-timeout-ms 1500`（事件循环停摆） | L1 判定卡死、写诊断、以 70 退出 | 诊断文件写明「the event loop did not make progress for **1502 ms**」，进程退出码 **70** | ✅ |
| A2 | 冻结 A 的全部线程（看门狗关闭） | L2 的 exec 探针发现卡死 → kill → 重启 | 冻结 20:15:09.5 → 20:15:11 第 1 次探针失败 → 20:15:13 第 2 次失败并 `health_kill` → 20:15:15 计划重启 → 20:15:17 新实例健康。**冻结→恢复 7.5 s** | ✅ |
| A3 | 同样冻结，但用 tcp 探针守护 | 探针应能发现卡死 | 冻结后**普通 TCP 连接仍然成功**（端口还在 listen，内核照常接受）；10 s 内无 `health_failed`、无 kill，守护进程始终报 `healthy`；心跳探针 2 s 超时 | ❌ 见遗留问题 4 |
| A4 | 客户端挂在 1001 组，冻结服务端 | L3 判定 unresponsive 并上报，L4 中心停止派发 | 客户端 **2011 ms** 判定 `Unresponsive`（「group server did not answer the heartbeat」）→ 中心日志「group server of group 1001 at 127.0.0.1:19101 was reported as unusable (unresponsive), the upper server stops dispatching to it」→ 之后新客户端鉴权成功但**拿不到分发信息** | ✅ |
| A5 | 分组服务器重新注册 | 中心恢复派发 | 中心日志「group server of group 1001 registered itself again, the upper server dispatches to it once more」→ 客户端 `AUTH_OK` + `DISPATCH` + `JOIN_OK` | ✅ |
| A6 | 同 A4，但心跳间隔（1 s）**短于**心跳超时（2 s） | 同样能判定卡死 | 客户端 **30 s 内毫无察觉**（心跳超时计时器被每次心跳重置）→ 2026-12-20 修复后复测：**冻结后 2.0 s** 判定 `Unresponsive` 并上报，中心写下降级日志 | ✅ 已修复 |

#### 12.9.3 场景 B：崩溃

| 编号 | 注入方式 | 期望 | 实测 | 结论 |
|---|---|---|---|---|
| B1 | `taskkill /F` 杀掉分组服务器 A（非优雅退出） | 守护进程重启、客户端重连、系统恢复收发 | 守护进程重启实例（退出码 62097，`restarts` 计数 +1）；客户端 **7532 ms** 检测到（`Unreachable`：「The remote host closed the connection」→「group server connection lost」），退避 606 ms 后 **8694 ms** 回到 `Ready`。**崩溃→恢复 1.2 s** | ✅ |
| B2 | 崩溃后的跨组投递 | 数据面恢复 | 发送 `w4-after-crash` → 目标组成员收到 | ✅ |
| B3 | 实例死亡后成员上报 `unreachable` | 中心应标记该组降级 | 中心靠**活实例注册表**把 `host:port` 反查成分组；实例死亡时注册已被清除 → 应答「**unknown group server**」，既不降级也不计入 `instancesDegraded`（对照：实例存活时同一上报应答「state updated」并写降级日志） | ❌ 见遗留问题 3 |

#### 12.9.4 场景 C：重启风暴

| 编号 | 注入方式 | 期望 | 实测 | 结论 |
|---|---|---|---|---|
| C1 | 让分组服务器必然崩溃（看门狗 1000 ms + 自检阻塞 5000 ms，每 5 s 自杀一次），重启策略 `maxRestarts 3 / 窗口 30 s` | 退避递增并在超限后进入隔离态，不出现无限重启 | 12:23:38 启动 → 12:23:43 退出(70) → attempt 1（500 ms）→ 12:23:43 启动 → 12:23:48 退出(70) → attempt 2（1000 ms）→ 12:23:49 启动 → 12:23:54 退出(70) → attempt 3（2000 ms）→ 12:23:56 启动 → 12:24:01 退出(70) → **quarantine attempts=4**，状态 `quarantined`，不再自动拉起 | ✅ |
| C2 | 隔离态下人工恢复 | 运维可解除隔离 | 控制命令 `restart gs-a-storm` → 计数清零（`restarts=0`）→ 重新拉起 | ✅ |

#### 12.9.5 场景 D：网络抖动

| 编号 | 注入方式 | 期望 | 实测 | 结论 |
|---|---|---|---|---|
| D1 | 冻结 B **1.5 s**（< 心跳超时 2 s） | 短抖动不误判 | 客户端全程 `Ready`，无任何状态变迁、无误报 | ✅ |
| D2 | 冻结 B **6 s**（> 心跳超时 2 s） | 判定卡死并上报 | 客户端 23008 ms 判定 `Unresponsive` → 中心日志「group server of group 1002 at 127.0.0.1:19102 was reported as unusable (unresponsive), the upper server stops dispatching to it」 | ✅ |
| D3 | 抖动结束后自动恢复 | 客户端自愈、中心恢复派发 | **修复前没有自愈**：此后 37 s 内 8 次重连全部失败（退避已达上限 8173 ms），状态停在 `Degraded`；中心对已降级的组不再下发分发信息，客户端拿不到分组服务器地址，也就无法上报 `available`。必须**重启分组服务器实例**（重新注册）才恢复 → **2026-12-20 修复后**：降级组把地址重新发给**回访成员**（持有分发令牌、或同一条中心连接已鉴权过该组），客户端在抖动结束后 **3.2 s** 回到 `Ready`，中心写下「group server of group 1001 works again, the upper server dispatches to it once more」 | ✅ 已修复 |
| D4 | 连接层中断（进程被杀） | 分类为 unreachable 而非 unresponsive | 见 B1：`Unreachable`（「The remote host closed the connection」），与卡死的 `Unresponsive` 区分正确 | ✅ |
| D5 | 测量「连接被拒」的感知时延 | 越短越好 | 本机 loopback 上实测 **2.0–4.1 s** 才拿到 `Connection refused`（同一台机器上正常的回环拒绝本应即时返回） | ⚠️ 见遗留问题 5 |

#### 12.9.6 检查表

| # | 检查项 | 结果 | 证据 |
|---|---|---|---|
| 1 | L1 进程内看门狗能判定卡死并以 70 退出 | ✅ | A1（诊断文件 + 退出码 70） |
| 2 | L2 守护进程能靠健康探针发现卡死并拉起新实例 | ✅ | A2（exec 心跳探针 → kill → 重启，7.5 s） |
| 3 | L2 的 **tcp** 探针能发现卡死 | ❌ | A3（假活，端口仍在 listen） |
| 4 | L3 客户端能在秒级判定卡死（unresponsive） | ✅ | A4（2011 ms） |
| 5 | L3 客户端能把「卡死」与「连不上」区分开 | ✅ | A4 / B1 / D4 |
| 6 | L3 客户端在心跳间隔 ≤ 超时时仍能判定卡死 | ✅ 已修复 | A6（修复前 30 s 无察觉；修复后 2.0 s 判定，见 12.9.7 第 1 项） |
| 7 | L4 中心在收到上报后停止向坏实例派发 | ✅ | A4（降级日志 + 新客户端拿不到分发信息） |
| 8 | L4 中心在实例恢复后恢复派发 | ✅ | A5（实例重新注册） |
| 9 | 崩溃后客户端能自动重连并恢复收发 | ✅ | B1（1.2 s）/ B2 |
| 10 | 成员对死亡实例的上报能归属到分组 | ✅ 已修复 | B3（上报带分组 ID，见 12.9.7 第 3 项） |
| 11 | 重启风暴下守护进程不会无限重启 | ✅ | C1（4 次后 `quarantined`，退避 500→1000→2000 ms） |
| 12 | 隔离态可由运维解除 | ✅ | C2 |
| 13 | 短抖动不误判 | ✅ | D1 |
| 14 | 长抖动被判定并上报 | ✅ | D2 |
| 15 | 抖动结束后客户端能自愈 | ✅ 已修复 | D3（修复前必须重启分组服务器；修复后 3.2 s 回到 Ready，见 12.9.7 第 2 项） |
| 16 | 守护进程能识别 `autostart:false` 的预留条目并按需拉起 | ❌ | 启动时该条目根本不被创建，`start <name>` 返回 unknown process（遗留问题 6） |
| 17 | 守护进程热重载能改已存在条目的参数 | ❌ | reload 只新增/删除条目，参数与健康探针保持旧值（遗留问题 6） |

#### 12.9.7 遗留问题（演练发现，按影响排序）

| # | 现象 | 影响 | 建议 | 状态 |
|---|---|---|---|---|
| 1 | 客户端 SDK 的心跳超时计时器在**每次发送心跳时**被重新启动（`GroupRecoverySession::sendHeartbeat()` 无条件 `heartbeatTimeoutTimer_->start(...)`） | 心跳间隔 ≤ 心跳超时时，超时计时器被无限推后，**卡死永远不会被发现**：实测间隔 1 s / 超时 2 s 时客户端 30 s 内毫无察觉；默认 3 s / 2 s 时 2.0 s 察觉 | `heartbeatPending_` 为真时不再发新心跳，超时从上一次心跳发出时起算 | ✅ **已修复（2026-12-20）**：客户端 SDK 改为「同一时刻只有一个心跳在途」；新增回归用例 `testDetectsStuckGroupServerWithShortHeartbeatInterval`（间隔 200 ms / 超时 800 ms，撤掉修复即失败）；真实链路复验：冻结分组服务器后 **2.0 s** 判定 `Unresponsive` 并上报（修复前 30 s 无察觉） |
| 2 | 降级状态只由「分组服务器重新注册」解除 | 卡死后又恢复（进程未死）的实例会让该组长期降级：中心不下发分发信息 → 客户端拿不到地址 → 无法上报 `available` → **自愈死锁** | 中心对降级组仍下发当前实例地址，或由中心侧探针/心跳恢复主动解除降级；客户端加入成功后上报 `available` | ✅ **已修复（2026-12-20）**：降级组把地址重新发给**回访成员**——「同一条中心连接已经为该组鉴权过」或「请求带上该实例的分发令牌」二者之一即可；新成员仍然拿不到地址（§12.5 的保护不变）。客户端侧：重连鉴权时带回已知的分发令牌，加入成功后照旧上报 `available`。真实链路复验：抖动结束后客户端 **3.2 s** 回到 `Ready`，中心写「works again, the upper server dispatches to it once more」 |
| 3 | 成员上报只带 `host:port`，中心靠**活实例注册表**反查分组 | 实例死亡（崩溃）时注册已被清除，上报无法归属（应答「unknown group server」），该组不会被标记降级，`instancesDegraded` 也不计数 | 上报报文带上鉴权时拿到的分组 ID，或保留最近一次实例注册用于归属 | ✅ **已修复（2026-12-20）**：上报报文带上客户端鉴权时拿到的分组 ID，中心以**该连接已鉴权的分组**为准归属（实例已注销也能归属）；同时收紧：回退到 `host:port` 反查时也必须命中所鉴权的分组，否则应答「unknown group server」，避免已鉴权成员把别的组降级 |
| 4 | 守护进程的 tcp 探针只做一次连接 | 分组服务器卡死时端口仍在 listen，tcp 探针**永远成功**，L2 形同虚设 | 分组服务器必须使用 exec 心跳探针（或 http 探针）；文档与部署模板需写明这一点 | ⬜ 待处理 |
| 5 | 本机「连接被拒」的感知时延 2.0–4.1 s | `Unreachable` 的判定被拉长到数秒，恢复变慢 | 属环境现象（回环拒绝也慢），记录基线；客户端退避上限 8 s 与之匹配，未造成丢消息 | ⬜ 记录备查 |
| 6 | 守护进程：`autostart:false` 的条目在启动时不被创建；`reload` 不更新已存在条目的参数与健康探针 | 预留的备用实例无法用 `start` 拉起；改了探针参数必须重启守护进程 | 启动时也创建 `autostart:false` 的条目（保持停止态）；`reload` 比对参数变化并重建条目 | ⬜ 待处理 |

## 13. 文档状态

- 阶段 G0/G1/G2 及 G3 的按目标组转发已实施，代码位于 `SHarePanelServer`；
- 组件定位为**分组服务器 = 中间服务器**（`apps/sharepanel-intermediate`），不是网关；
- 鉴权在**上层服务器**完成，中间服务器只接纳被分发的成员；
- 阶段 G3 剩余项（下发客户端到分组服务器、角色过滤、断链演练）及 G4/G5 未启动；
- 第 11 章的**高可用主备与客户端双通道方案为设计稿**：2026-12-20 决定**暂缓实施**（当前部署形态不要求主备切换）；设计记录保留，需要时按 11.17 推进；
- 第 11.18 节列出**与主备无关、可单独实施**的四项（`clientHost` 可配置、通道配置中心下发、客户端快速重连、客户端双端口分工）；
- 第 12 章的**卡死检测与自愈方案**：L1 进程内看门狗、**L2 通用守护进程健康探针**、**L3 客户端心跳**、**L4 中心侧标记与优雅退出（W3）**已实施；W0~W4 阶段见 12.7，其中 **W4 演练已完成**（2026-12-20）：四个场景的实测记录与检查表见 **12.9**，遗留 3 项待处理问题见 12.9.7（第 1~3 项已于同日修复：客户端心跳超时不再被重置、降级组把地址重新发给回访成员使客户端可自愈、上报带分组 ID 使实例死亡后也能归属，均有单测与真实链路复验）；
- 上游工程 `d:\CodeBudd\SHarePanel` 已同步本轮角色表、协议字段和转发规则抽象，三份工程保持协议一致。

## 14. 角色表与转发规则抽象层（2026-12-22）

### 14.1 数据模型

- 角色表按分组隔离：`roles(group_id, role_id, name, created_us)`，主键为 `(group_id, role_id)`，`(group_id, name)` 唯一。
- 管理端角色由角色名“管理端”识别，不依赖固定 `role_id`；每个分组最多允许一个客户端账号绑定该角色，创建第二个时服务端拒绝。
- 分组服务器账号使用独立绑定表 `group_servers(group_id, account, guid, enabled, created_us)`：主键 `(group_id, account)`，`group_id` 与 `guid` 均唯一，外键指向 `client_accounts`；密码仍保存在 `client_accounts`，业务角色“管理端 / 终端”保持不变。
- 上层服务器注册规则：普通客户端鉴权成功后，若其业务角色为“管理端”，且 `(groupId, account, guid)` 命中 `group_servers` 绑定，并且鉴权请求携带可用的 `clientHost` / `clientPort` / `dispatchToken`，上层服务器就把该连接注册为当前分组的分组服务器；该分组的跨组路由随后使用这条连接。显式 `role=group_server` 的上行账号仍按原白名单路径工作。
- `client_accounts.role_id` 由管理员绑定；创建客户端账号时若未指定，使用默认角色 `1 / default`。
- `peers` 同步保存 `is_primary`、`role_id`、`role_name`，成员列表和中间层接纳后都能拿到稳定角色视图。
- 新分组创建时自动插入默认角色；旧库通过迁移补建角色表、补列并为已有分组/账号补齐默认角色。

### 14.2 协议

- `group.auth.resp` 增加 `clientRoleId`、`clientRoleName`（另有 `primary`）；`group.list.resp` 和中间层 `group.join.resp` / `group.list.resp` 增加 `roleId`、`roleName`、`primary`。
- `role` 字段继续表示连接类型（例如 `group_server`），不承载业务角色；业务角色使用 `clientRole*` / `role*` 字段。

### 14.3 转发规则抽象

- `SharePanel/Forward/ForwardingRule.h` 定义 `IForwardingRule`、`ForwardingRuleSet`、`ForwardingDecision`；每条规则只返回统一的 `ForwardingRuleResult`，裁决只取 `Pass` / `Resolve` / `Reject`，并由 `pass()` / `resolve()` / `reject()` 工厂构造，避免不同规则各自拼装返回格式。
- 规则链按注册顺序逐条评估，支持 `select({0,2})` 形式启用任意规则子集：`Pass` 继续下一条，`Resolve` 产生路由且后续 `Resolve` 覆盖先前路由，`Reject` 立即拒绝整链；最终 `ForwardingDecision` 使用 `LocalDeliver` / `UplinkForward` / `Reject` 表达链输出。
- 第一个规则对象 `GuidGroupForwardingRule` 复现既有行为：目标 GUID 在当前分组且在线则本地投递，否则上行给上层服务器；上层服务器无从属关系时按未知目标处理。
- 上层服务器使用 `GroupForwardingRule` 按目标 `groupId` 查找已注册且未降级的组服务器连接；exchange 发布与跨组直发都经过规则层。
- 中间服务器使用规则层决定“本地投递 / 上行 / 拒绝”，成员注册时从上层鉴权结果继承角色。

### 14.4 角色选择器

- exchange selector 保留 `primary` / `secondary` / `all_online`。
- 新增 `role_id:<id>` 与 `role_name:<名称>`；上层服务器校验格式，中间服务器在目标组内按成员角色筛选。

### 14.5 管理平台内嵌分组服务器 SDK

- 网关管理平台可以在自身进程内调用 `SharePanelServerSdk::startIntermediateServer()` 承载分组服务器，不需要再启动独立的 `sharepanel-group-server.exe`。
- `IntermediateServerOptions::centerAuthRole` 默认 `"group_server"`，保持原来的显式白名单路径；设置为空字符串时，上行 `group.auth.req` 不再携带 `role`，由上层服务器按“业务角色为管理端 + `(groupId, account, guid)` 命中 `group_servers` + 携带 `clientHost/clientPort/dispatchToken`”规则把该连接注册为分组服务器。
- `IntermediateServerOptions::centerClientHost` 替代原来的硬编码 `127.0.0.1`；跨机器嵌入时必须设置为管理平台对客户端可达的主机地址。`centerAuthRole` 为空时 `dispatchToken` 必填。
- 独立分组服务器进程的等价参数是 `--management-promotion` 与 `--client-host`；前者要求同时提供 `--center-account`、`--center-guid`、`--center-password` 和 `--dispatch-token`。
- 管理平台内嵌示例：

```cpp
sc::sdk::IntermediateServerOptions options;
options.groupId = 1001;
options.clientPort = 19101;
options.dispatchToken = "test-gs-token";
options.groupServer.enabled = true;
options.groupServer.databasePath = dbPath;
options.uplinkEnabled = true;
options.centerHost = "127.0.0.1";
options.centerPort = 19562;
options.centerAccount = "web-gateway";
options.centerPassword = "secret";
options.centerGuid = "smoke-web-proxy";
options.centerClientHost = "192.168.1.10";
options.centerAuthRole.clear();  // 管理端绑定提升模式，不发送 role=group_server

sc::sdk::IntermediateServerHandle handle;
const auto result = sc::sdk::SharePanelServerSdk::startIntermediateServer(options, &handle);
```

### 14.6 三类分组服务器公共基类与客户端集合

上层服务器下的三类分组服务器（网关管理平台、分组服务器、音视频管理平台）互相独立、不能合并，
但统一继承 `SharePanel::GroupServerBase`（`SharePanelServer/include/SharePanel/GroupServerBase/`）：
`GroupServerIdentity`、`GroupServerUnit`、`GroupServerRegistryBase`、`GroupServerLogBase`、`GroupServerWebBase`。
网关管理平台内嵌中间服务器在 `apps/sharepanel-intermediate/main.cpp` 中以
`GatewayManagementGroupUnit : GroupServerUnit` 声明身份；另外两类分别由
`SHarePanelGroupServer` 与 `SHarePanelPlayerGroupServer` 继承同一套基类实现。

生产分组归属与客户端集合：`1001`「网关域」归网关管理平台（承载网关客户端），
`1002`「播放域」归音视频管理平台（承载主播/分播），
`1003`「其他客户端域」归分组服务器（承载排除网关客户端与音视频播放客户端以外的其他客户端，`program_type_id=2003`）。
网关域不显示在分组服务器工程下。
