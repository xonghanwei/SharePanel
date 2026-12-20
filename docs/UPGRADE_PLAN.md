# SharePanel 服务端升级方案：PostgreSQL、多端口分片与跨分组实时交换

| 项目 | 内容 |
|---|---|
| 文档名称 | SharePanel 服务端数据库与架构升级方案 |
| 文档状态 | 第 4 节（PostgreSQL）与阶段 0~2 已实施并验证；阶段 3 的共享状态部分已在**上游仓库**实现，尚未传播到独立工程 |
| 日期 | 2026-12-19（2026-12-20 更新实施状态） |
| 适用范围 | PostgreSQL 支持、服务端多端口监听/连接分片/共享状态、分组专属端口、跨分组实时数据交换（方案 A） |
| 当前阶段 | 上层服务器与分组服务器（中间服务器）的独立进程形态**已由另一份文档实现**，见下 |

> 说明：本文是**上游仓库** `d:\CodeBudd\SHarePanel` 的历史方案稿。分级服务器两级架构（上层服务器鉴权分发 + 分组服务器组内转发与跨组上行）的**权威设计文档**是 `d:\CodeBudd\SHarePanelServer\docs\INTERMEDIATE_SERVER_DESIGN.md`（v2.0，阶段 G0~G3 已实施），其 §8 已定义本文与该方案的关系：第 6 节跨组交换被复用为独立进程形态，第 5 节（分组专属端口/分片/SharedState）与中间服务器并行推进，第 7 节管理端为延伸。本仓库是 `SHarePanelClient` / `SHarePanelServer` 的拆分来源（`tools/split_sdk_sources.py`）。

---

## 1. 目标与范围

### 1.1 升级目标

1. 为分组数据库增加 **PostgreSQL** 后端，同时保留 SQLite 默认能力。
2. 改造服务端架构，真正支持：
   - 多端口监听；
   - 连接分片；
   - 跨分片/跨组件共享状态；
   - 在线路由与持久化数据库解耦，数据库不参与逐条消息热路径。
3. 采用“**一个分组对应一个端口和一个连接分片线程**”作为分组接入模型：
   - 客户端只连接自己所属分组的端口；
   - 该分组连接、会话和组内路由由专属连接分片负责；
   - 为后续分组间数据交换和扩展提供清晰边界。
4. 实现跨分组数据交换，采用 **方案 A：在线实时中转**：
   - 不允许客户端之间直接连接或直接交换数据；
   - 跨组数据只能经服务端分组交换中心（Exchange Hub）中转；
   - 客户端只需要本组连接和逻辑交换通道名，不需要对方 GUID、分组 ID、IP 或端口。

### 1.2 非目标（本期方案 A 不包含）

- 客户端 P2P 直连、跨组端口直连、NAT 穿透；
- 离线消息队列、跨组消息持久化、发送失败后的服务端重试；
- 客户端直接指定目标分组、目标 GUID、目标 IP 或端口；
- MySQL、Redis、MongoDB 等其他数据库后端；
- 首期在 Android 上支持 PostgreSQL 客户端驱动（另行评估）。

---

## 2. 当前基线（设计起点）

现有代码的主要约束：

1. **数据库硬编码 SQLite3**
   - `GroupDirectory::open` 固定使用 `QSQLITE`；
   - `GroupServerOptions` 只有数据库文件路径 `databasePath`；
   - SQLite 专属 `PRAGMA`、建表和迁移语句直接写在 `GroupDirectory` 中；
   - 所有数据库访问在 `GroupDirectory` 内通过单一互斥锁串行化。

2. **单监听、单事件循环**
   - TCP 服务端只有一个 `QTcpServer` 和单线程事件循环；
   - 客户端硬上限默认 35；
   - 在线路由、目标解析依赖数据库 `peers` 表，消息转发逐条查库；
   - 密码哈希校验（迭代 SHA-256）同步执行在网络事件循环中；
   - TCP 断开后未自动清理在线状态，`unregister()` 目前只在测试路径使用。

3. **分组只是逻辑记录**
   - 所有分组共享同一监听端口；
   - 没有分组专属端口、分组归属分片或跨分片共享状态。

---

## 3. 目标总体架构

```text
客户端（只连接自己分组的端口 / 或兼容模式统一端口）
        │
        ▼
分组专属 ListenerShard #1 / #2 ...（每个分组一个监听端口 + 一个独占连接分片线程）
  ├─ QTcpServer / QTcpSocket / 读写队列 / 心跳 / 背压
  ├─ 本组连接与会话
  └─ 组内路由（本地完成）
        │
        ├── 鉴权请求 ──> AuthExecutor（有界线程池 + 数据库连接池）
        │                   │
        │                   ▼
        │             GroupDirectory 接口
        │             ├─ SqliteGroupDirectory（默认兼容）
        │             └─ PostgresGroupDirectory（新增）
        │
        ▼
SharedState（跨分片共享状态，线程安全）
  ├─ groupId → 分组运行信息（端口、分片、节点、容量、状态）
  ├─ guid → SessionRecord（分片、连接、组、角色、会话代次）
  ├─ groupId → 在线成员集合
  ├─ 全局/分组/分片统计与限流计数
  └─ 权限版本号 / 会话撤销标记
        │
        ├── 在线状态投影（异步写数据库，仅供管理端查询与审计）
        │
        ▼
Exchange Hub（方案 A：在线实时中转）
  ├─ 通道/路由策略校验
  ├─ 源身份路由绑定校验
  ├─ 目标组在线成员解析（服务端内部完成）
  └─ 跨分片投递到目标连接 Mailbox；不向客户端暴露目标端点
        │
        ▼
目标分组 ListenerShard → 目标客户端既有连接
```

关键原则：

- **分组是接入分片键**：一组一端口，一组连接只由一个分片线程持有。
- **数据库存业务与配置**：分组、管理员、客户端账号、程序类型、交换通道/路由、审计元数据。
- **SharedState 存在线运行状态**：在线成员、连接位置、会话、路由索引。
- **Exchange Hub 处理跨组交换**：客户端只参与本组数据面，跨组由服务端中转。

---

## 4. PostgreSQL 支持设计

### 4.1 存储抽象

将 `GroupDirectory` 从具体类改造成抽象接口，保留旧静态入口以兼容现有调用：

```cpp
class GroupDirectory {
public:
    static std::shared_ptr<GroupDirectory> open(
        const std::string& sqlitePath, std::string* error = nullptr);

    static std::shared_ptr<GroupDirectory> open(
        const GroupStoreOptions& options, std::string* error = nullptr);
    ...
};
```

实现拆分：

- `SqliteGroupDirectory`：保持现有 SQLite 文件格式、WAL、建表与迁移；
- `PostgresGroupDirectory`：PostgreSQL 方言 SQL、迁移和连接池；
- 公共逻辑复用：密码派生、常量时间比较、别名分配、参数校验、错误映射。

### 4.2 配置模型

```cpp
enum class GroupDatabaseDriver { Sqlite, Postgres };

struct PostgresStoreOptions {
    std::string host = "127.0.0.1";
    std::uint16_t port = 5432;
    std::string databaseName = "sharepanel";
    std::string user;
    std::string password;          // 通过环境变量或受保护配置文件提供
    std::string sslMode = "prefer";
    std::uint32_t connectTimeoutMs = 5000;
    std::uint32_t poolSize = 8;
};

struct GroupStoreOptions {
    GroupDatabaseDriver driver = GroupDatabaseDriver::Sqlite;
    std::string sqlitePath = "sharepanel_groups.sqlite3";
    PostgresStoreOptions postgres;
    bool autoMigrate = true;
};
```

兼容原则：

- 默认仍是 SQLite；已有数据库文件和管理方式无需修改；
- 旧 `databasePath` 继续表示 SQLite 路径；
- PostgreSQL 通过显式 `--db-driver postgres` / 配置启用；
- 数据库密码不通过命令行明文传入，优先使用环境变量（如 `SHAREPANEL_DB_PASSWORD`）或受限配置文件。
- 本机开发配置已记录在 `config/sharepanel-db.env`：`127.0.0.1:5432`、数据库 `sharepanel`、用户 `postgres`、密码 `123`、`sslmode=prefer`、连接池 `8`。

### 4.3 PostgreSQL 访问与并发

- 使用 Qt `QPSQL` 驱动；部署包补齐 `libpq.dll` 及 SSL 运行依赖（Windows/Linux 服务端与管理端首批支持）。
- 每个工作线程持有独立 `QSqlDatabase` 连接，禁止跨线程共享；通过 RAII 连接池借出/归还。
- SQL 独立实现，不直接将 SQLite SQL 套用到 PostgreSQL：
  - 占位符、`BYTEA`、`BIGINT`、布尔/整数、`ON CONFLICT` 分别处理；
  - 错误按数据库错误码映射为现有 `Status`。
- 建立 `schema_migrations` 版本表，迁移脚本事务化执行。
- 分组 ID（最小可用值从 1001 起）和程序类型 ID（2001–9999）分配：
  - 使用事务级 advisory lock 串行化分配；
  - 唯一约束作为最后保护；
  - 唯一冲突、死锁映射为明确错误。
- 每分组唯一主账号保持部分唯一索引：
  - `CREATE UNIQUE INDEX ... ON client_accounts(group_id) WHERE group_role = 1`。

### 4.4 表结构（逻辑等价）

- `groups`：分组账号、分组 ID、显示名、密码盐/哈希/迭代次数、创建时间、启用状态、程序类型 ID、专属监听端口（见第 5 节）。
- `administrators`：账号、显示名、角色、密码摘要、启用状态、归属分组。
- `client_accounts`：`(group_id, account)` 主键、全局唯一 `guid`、显示名、密码摘要、程序类型 ID、主从角色 `group_role`、启用状态。
- `program_types`：ID、名称、属性、创建时间。
- `peers` / 在线投影表：在线会话快照，供管理端显示与审计；不再作为消息路由权威来源。
- `exchange_channels` / `exchange_routes` / `exchange_audit`：跨组交换配置与审计（见第 6 节）。
- `schema_migrations`：迁移版本。

### 4.5 SQLite 数据迁移工具

新增独立迁移入口（建议名 `sharepanel-db-migrate`，或 `sharepanel-node --mode db-migrate`）：

- 源：SQLite 文件；目标：PostgreSQL 配置/连接串；
- 顺序：`program_types` → `groups` → `administrators` → `client_accounts`；
- 原样保留分组 ID、程序类型 ID、GUID、密码盐/哈希/迭代次数、属性、创建时间；
- 在线状态 `peers` 不迁移，迁移后视为全部离线；
- 单事务提交，支持 `--dry-run`、行数校验和抽样鉴权校验；
- 默认不覆盖目标已有数据，覆盖需显式确认；
- 切换步骤：停止服务和写入端 → 备份 SQLite → 执行迁移 → 校验 → 切换配置到 PostgreSQL → 启动服务和管理端 → 冒烟测试。

### 4.6 管理端与节点接入

- `sharepanel-node`：新增 `--db-driver sqlite|postgres`、`--pg-host`、`--pg-port`、`--pg-db`、`--pg-user`、`--pg-sslmode`、`--pg-pool-size`，密码由环境变量/配置文件提供。
- `sharepanel-admin-web`：新增 `SHAREPANEL_ADMIN_DB_DRIVER=sqlite|postgres` 及 PostgreSQL 参数；仍然只是管理 HTTP 服务，不承载分组数据端口。
- `sharepanel-admin-ui`：连接区增加数据库类型切换；SQLite 显示路径，PostgreSQL 显示主机/端口/库名/用户/SSL 模式；仅记住非敏感信息，密码不写入 `QSettings`。
- SDK：`openGroupDatabase()`、`startTcpServer()` 等通过存储工厂自动选择后端。

---

## 5. 多端口监听、分组专属连接分片与共享状态

### 5.1 分组专属端口模型（已确认采用）

核心映射：

> **一个分组 ↔ 一个专属监听端口 ↔ 一个独占连接分片线程**

- 连接该端口的客户端只允许属于该分组；
- 该分组的连接、会话、读写队列、心跳、组内路由全部由该分片线程负责；
- 不同分组的连接不会共享分片线程或 socket 事件循环，慢客户端/高流量分组不会影响其他分组。

### 5.2 端口分配与生命周期

新增分组端点持久化，例如 `group_endpoints(group_id, listen_port UNIQUE, node_id, status, created_us)`，或在分组表保存监听端口并由端点表管理状态。

- 配置范围：例如 `--group-port-range 21000-21999`，在事务中分配最小空闲端口；
- 端口不能与管理端口、保留端口或系统服务冲突；
- 创建分组时分配端口并生成端点记录；
- `ListenerManager` 监听端点变化：启动时恢复全部监听；运行时动态绑定/解绑端口；
- 端口绑定失败要记录错误状态并在管理端可见；
- 删除分组时先关闭监听、清理该分片会话，再删除数据库记录；
- 节点与管理端协同方式：
  - PostgreSQL：端点变更通过 `LISTEN/NOTIFY` 通知节点；
  - SQLite：通过端点版本号轮询或节点控制接口触发同步。

### 5.3 线程模型与容量边界

- 默认模式：每个活跃分组一个专属分片线程；
- 大分组数量模式（可选）：使用分片工作线程池，但同一分组在同一时刻只独占绑定一个工作线程，不跨线程；
- 单组容量上限 = 该端口/分片允许的客户端上限（默认可保持 35，可配置并需压测确认）；
- 若单组超过单分片上限，后续扩展为“一个分组可绑定多个端口/分片”；首期先按单分片上限约束并给出明确错误；
- 保留旧共享端口兼容模式：`--tcp-port 19020` 单端口按分组鉴权，现有客户端和旧部署可继续使用。

### 5.4 SharedState（共享状态）

```text
SharedState
├─ groupId → GroupRuntime {nodeId, shardId, port, status, capacity}
├─ guid → SessionRecord {sessionHandle, groupId, shardId, connId,
│                        account, programTypeId, role, transport,
│                        state, generation, onlineSince, lastSeenUs}
├─ groupId → set<guid>（在线成员索引）
├─ 全局/分片/分组连接计数与配额
├─ 每个 (sourceGroup, channel) 限流计数
└─ 权限/会话版本号（撤销、重鉴权）
```

特性：

- 线程安全，但不在持锁期间做 socket 写、数据库访问或阻塞等待；
- 单 GUID 默认“最新会话胜出”，新连接替换旧会话并通知旧连接被替换；
- 连接断开、鉴权失败、会话替换时立即从共享状态移除，并异步更新在线投影；
- 在线投影表仅供管理端查询；消息路由始终读取 `SharedState`。

### 5.5 异步鉴权与消息热路径

- 新增 `AuthExecutor`：有界 `QThreadPool` + 数据库连接池；
- 密码哈希与数据库查询在工作线程执行，完成后投回原分片事件循环；
- 限制待鉴权连接数、鉴权超时与每分片鉴权队列，防止暴力尝试；
- 组内消息查 `SharedState` 完成，不再逐条查数据库；
- 权限撤销/账号删除/分组程序类型变更提升版本号，撤销受影响会话或要求重新鉴权；
- 管理端在线状态可能存在短暂投影延迟，以 SharedState 为准。

### 5.6 多进程/多节点扩展

- SQLite 模式只支持单个分组服务节点（进程内可多端口/多分片）；
- PostgreSQL 模式后续可扩展多节点：
  - `server_nodes` 节点租约/心跳；
  - `peer_sessions` 带 `node_id`、`shard_id`、`lease_until_us`；
  - `LISTEN/NOTIFY` 传播会话与权限变更；
  - 节点间通过受认证的内部通道转发消息，**不通过 PostgreSQL 传输 payload**；
  - 节点宕机后租约过期清理在线记录。

---

## 6. 跨分组数据交换（方案 A：在线实时中转）

### 6.1 设计原则

- 跨组交换必须经服务端 **Exchange Hub**；
- 客户端之间不建立连接、不互相暴露地址/端口；
- 默认拒绝；只有超级管理员配置启用通道和路由后才放行；
- 现有组内 `group.send.req` / `group.data.send` 及同组规则保持不变；
- 现有“客户端跨组目标拒绝”保持不变，跨组只能走新增交换协议；
- 方案 A 为在线实时best-effort中转：
  - 不持久化 payload；
  - 目标离线不排队，不自动重试；
  - 只写交换元数据审计日志。

### 6.2 客户端所需信息（明确结论）

**源组客户端需要：**

| 信息 | 是否必需 | 说明 |
|---|---|---|
| 自己的连接信息 | 是 | 服务端地址 + 自己所属分组端口（兼容模式为统一端口），以及自己的账号/GUID/密码 |
| 逻辑通道名 `exchange` | 是 | 管理员配置后下发的逻辑标识，例如 `g1.to.g2.alerts` |
| `payloadType` | 是 | 必须在通道允许类型内 |
| `payload` | 是 | 消息内容（Base64） |
| `selector` | 否 | 可选，受通道策略限制，例如 `primary` / `all_online` / `secondary` |
| 对方 GUID | 否 | 报文中的 `guid` 是发送方自己的 GUID，只用于核对连接会话 |
| 对方分组 ID | 否 | 服务端根据源组 + 通道名查路由得到 |
| 对方 IP / 端口 / 连接 ID | 否 | 不允许客户端提交，也不下发给客户端 |

**目标组客户端需要：**

- 保持自己所属分组端口的正常连接；
- 注册/启用对 `group.exchange.deliver` 的处理回调；
- 可选的本地过滤（按 `exchange` / `payloadType`）。

**目标组客户端不需要：**

- 对方 GUID、对方分组 ID、对方 IP、对方端口；
- 源客户端回调地址，不监听额外端口，不参与 NAT 穿透；
- 回复时也只需使用 `messageId` 经自己的分组连接交服务端关联。

**服务端/管理端需要：**

- 通道 `exchange_id` 与源/目标分组路由配置；
- 源会话身份（由连接会话解析，不信任客户端自报）；
- 目标组在线成员与角色（服务端内部解析）；
- 目标组端口、分片、连接句柄、IP/连接映射（仅服务端内部使用，绝不暴露给客户端）。

### 6.3 数据表

```sql
CREATE TABLE exchange_channels (
  id INTEGER PRIMARY KEY,
  exchange_id TEXT NOT NULL UNIQUE,          -- 客户端使用的逻辑通道名
  display_name TEXT NOT NULL DEFAULT '',
  enabled INTEGER NOT NULL DEFAULT 1,
  allowed_types TEXT NOT NULL,               -- JSON 数组，必填且非空
  max_payload_bytes INTEGER NOT NULL DEFAULT 262144,
  allowed_selectors TEXT NOT NULL,           -- JSON 数组
  default_selector TEXT NOT NULL DEFAULT 'primary',
  rate_limit_per_min INTEGER NOT NULL DEFAULT 60,
  reply_enabled INTEGER NOT NULL DEFAULT 0,  -- 预留
  reveal_sender INTEGER NOT NULL DEFAULT 0,  -- 是否向目标暴露源 GUID
  created_us INTEGER NOT NULL,
  updated_us INTEGER NOT NULL
);

CREATE TABLE exchange_routes (
  id INTEGER PRIMARY KEY,
  channel_id INTEGER NOT NULL REFERENCES exchange_channels(id) ON DELETE CASCADE,
  source_group_id INTEGER NOT NULL,
  target_group_id INTEGER NOT NULL,
  enabled INTEGER NOT NULL DEFAULT 1,
  UNIQUE(channel_id, source_group_id, target_group_id),
  CHECK(source_group_id <> target_group_id)
);

CREATE TABLE exchange_audit (
  id INTEGER PRIMARY KEY,
  message_id TEXT NOT NULL,
  channel_id INTEGER,
  route_id INTEGER,
  source_group_id INTEGER NOT NULL,
  target_group_id INTEGER,
  sender_guid TEXT,
  payload_type TEXT NOT NULL,
  payload_bytes INTEGER NOT NULL,
  selector TEXT,
  accepted INTEGER NOT NULL,
  online_targets INTEGER NOT NULL DEFAULT 0,
  delivered INTEGER NOT NULL DEFAULT 0,
  error TEXT NOT NULL DEFAULT '',
  created_us INTEGER NOT NULL
);
```

说明：

- `exchange_id` 限制为安全标识符，如 `[A-Za-z0-9._-]{1,64}`；
- 同一通道可配置多条不同源组/目标组路由，支持一个源组向多个目标组扇出；
- 源组必须等于目标组的路由被禁止；同组通信继续使用组内消息；
- 审计表只保存元数据，不保存 payload；
- SQLite 通过增量建表迁移；PostgreSQL 使用相同逻辑结构并适配方言。

### 6.4 协议消息

沿用现有分组控制消息的 JSON 编码方式；首期仅支持 **TCP 分组通道** 的跨组交换（UDP/WebSocket/MQTT 共享主题下无法可靠绑定单一连接身份，后续再扩展）。

#### 发布请求：源客户端 → 自己所属分组服务端

```json
{
  "kind": "group.exchange.publish.req",
  "requestId": 1001,
  "guid": "sender-own-guid",
  "exchange": "g1.to.g2.alerts",
  "payloadType": "alarm.v1",
  "selector": "all_online",
  "payload": "<base64>"
}
```

- `guid` 是发送方自己的 GUID，仅沿用现有消息格式，**不能作为身份唯一依据**；
- 服务端必须通过当前 TCP 连接路由解析真实源 peer，并校验：
  - 连接传输为 TCP；
  - 解析出的 peer 在线；
  - `peer.guid == 请求 guid`；
  - 后续分组端口阶段，还必须校验账号所属分组等于当前监听端口对应的分组。

#### 发布响应：服务端 → 源客户端

```json
{
  "kind": "group.exchange.publish.resp",
  "requestId": 1001,
  "ok": true,
  "messageId": "ex-7f2c...",
  "onlineTargets": 2,
  "delivered": 2,
  "error": ""
}
```

语义：

- `ok=true`：策略校验通过且服务端已受理；
- `onlineTargets`：符合路由与选择器的目标在线连接数；
- `delivered`：服务端成功将投递帧写入目标连接发送队列的数量；
- 目标全部离线时仍可 `ok=true`、`delivered=0`，由源端决定是否自行重发；
- `delivered` 表示入队成功，不代表目标应用层已处理（方案 A 为实时尽力投递）。

#### 投递帧：目标分组服务端 → 目标客户端既有连接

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

- 目标客户端只从自己的分组服务端接收，不建立新连接；
- 不包含源客户端 IP、端口、连接句柄，也不包含目标组端口信息；
- `senderGuid` 默认不出现，仅当通道 `reveal_sender=1` 时附带；
- `sourceGroupId` 是可选逻辑元数据，若策略收紧可隐藏，不影响路由；
- 预留后续扩展：`reply_enabled` 可配合 `messageId` 增加 `group.exchange.reply.req` / `group.exchange.ack`，由服务端关联回源组，不需要客户端知道对方地址。

### 6.5 服务端处理流程（当前基线可直接落地）

1. TCP 收到 `group.exchange.publish.req`；
2. `GroupServerController` 将 `kind` 转交 `GroupExchangeService`；
3. 通过新增 `GroupDirectory::findPeerByTcpRoute(route, &requester)` 或等价接口解析源 peer 并校验身份（不信任报文自报 GUID）；
4. 查 `exchange_channels` / `exchange_routes`：
   - 通道启用；
   - 存在 `source_group_id == requester.groupId` 且启用的路由；
   - 目标分组存在且启用；
   - `source_group_id != target_group_id`；
5. 校验：
   - `payloadType` 在允许列表；
   - 解码后的实际 payload 字节数不超过通道上限（在 Base64 解码前先检查长度）；
   - `selector` 在允许范围，缺省用 `default_selector`；
   - 源组+通道在内存中的令牌桶限流通过；
6. 解析目标在线成员（新增 `GroupDirectory::listExchangeTargets(targetGroupId, selector, &targets)`）：
   - `all_online`：全部在线成员；
   - `primary`：目标组主账号（`client_accounts.group_role=1`）对应的在线成员；
   - `secondary`：目标组非主账号在线成员；
   - 目标解析在服务端完成，源客户端无法指定目标 GUID；
7. 生成全局唯一 `messageId`；
8. 对每个目标成员构造 `group.exchange.deliver` 帧，通过目标连接发送队列投递：
   - 当前单机基线：复用 `GroupServerController` 内部 `sender_` 投递能力；
   - 后续分组专属端口/分片：通过 `SharedState` 定位目标分片，投递到目标分片 Mailbox；
9. 写入 `exchange_audit` 元数据（每条路由记录；无在线目标也记录 `delivered=0`）；
10. 返回 `group.exchange.publish.resp`。

**当前基线已知限制**：当前路由与目标查询依赖 `peers` 在线表，且单事件循环内同步查库；待服务端重构完成后切换到 `SharedState` 与异步鉴权。上线计划按阶段推进，不把这一临时耦合作为长期形态。

### 6.6 可扩展接口

```cpp
class IExchangePolicyProvider;   // 查询通道与路由策略
class IExchangeTargetResolver;   // 解析目标组在线成员与角色
class IGroupDeliverySink;        // 向目标连接/分片投递
class IExchangeAuditSink;        // 写审计元数据
```

| 接口 | 当前基线实现 | 后续演进 |
|---|---|---|
| `IExchangePolicyProvider` | `GroupDirectory` 查询 SQLite | PostgreSQL 后端；策略缓存 + 变更通知 |
| `IExchangeTargetResolver` | `GroupDirectory` 联表查在线 peer | `SharedState` 的 `groupId → 成员` 索引与角色缓存 |
| `IGroupDeliverySink` | 当前 `sender_` 发往同进程 TCP 连接 | 目标分组专属分片/端口的 Mailbox；多节点内部通道 |
| `IExchangeAuditSink` | 同步写数据库审计表 | 异步批量写入 PostgreSQL / 可配置采样或关闭 |

替换这些实现不需要修改客户端协议和交换策略模型。

### 6.7 安全与限制

- 默认拒绝：无启用路由/通道禁用/未知通道一律拒绝，不泄露其他组存在性；
- 客户端不能提交目标分组 ID、目标 GUID、目标 IP/端口；服务端不接受通过报文伪造源身份；
- 目标选择器仅接受服务端定义的角色，不允许任意 GUID 列表；
- 限流：默认每个 `(source_group_id, channel_id)` 60 次/分钟，令牌桶在内存中维护；
- 大小限制：单条 payload 默认 256 KiB，全局硬上限可配置（默认建议 4 MiB，且不得超过 TCP 帧上限扣除编码开销之后的容量）；
- 背压沿用逐连接有界写队列，慢客户端超限断开，不阻塞源分片；
- 跨组第一阶段仅支持 TCP；其他传输暂不开放交换请求；
- 审计只记元数据，不记录 payload；支持保留期/清理策略。

### 6.8 后续扩展预留

- `reply_enabled`：服务端基于 `messageId` 关联源/目标组的回复与回执；
- 离线/可靠模式：服务端暂存队列 + 大载荷服务端暂存区/对象存储，不改变客户端通道概念；
- 多节点：`SharedState` + 节点间内部转发；
- 分组间策略审计、配额、黑白名单、内容检查等；
- UDP / WebSocket / MQTT 的统一交换适配。

---

## 7. 客户端 SDK 与管理端改造

### 7.1 SDK

- 服务端启动自动注册 `GroupExchangeService`（可通过配置开关整体禁用）；
- 服务端接口新增：
  - `GroupDirectory::findPeerByTcpRoute` / `listExchangeTargets`；
  - 交换通道/路由的 CRUD 与管理查询（超级管理员权限校验）；
- 客户端：
  - `GroupClientConfig` 增加 `exchangeHandler`，接收解析后的 `ExchangeDeliver`；
  - `GroupClientController` 增加 `buildExchangePublishRequest` 并解析 `group.exchange.publish.resp` / `group.exchange.deliver`；
  - `ClientHandle` 增加发布接口；
- 客户端 API 只接收逻辑 `exchange` 名称，不暴露目标组/GUID/端口参数。

### 7.2 管理端

- `sharepanel-admin-web` / `sharepanel-admin-ui` 增加“跨组交换”配置：
  - 通道：`exchange_id`、启用、允许类型、最大字节数、允许选择器、默认选择器、限流、是否显示来源；
  - 路由：源分组 → 目标分组（可选多目标）；
  - 审计查询/筛选与清理；
- 管理操作全部要求超级管理员凭据；
- 后续管理端界面改造与数据库驱动切换一并接入统一的 `GroupStoreOptions`。

---

## 8. 默认决策

1. SQLite 保持默认；PostgreSQL 为可选后端，首批覆盖 Windows/Linux 服务端与管理端；
2. 采用“一个分组 ↔ 一个专属监听端口 ↔ 一个独占连接分片线程”；
   - 大量分组时允许“分组独占绑定到分片工作线程池”；
   - 旧统一共享端口模式保留兼容；
3. 单分片默认客户端上限 35，可按配置调整，需经压测确定新上限；
4. 在线路由以 `SharedState` 为准；数据库只保存账号/分组/策略/审计与异步在线投影；
5. 跨组交换采用方案 A：在线实时中转，不持久化 payload、不排队、不自动重试；
6. 跨组交换默认拒绝；通道 `allowed_types` 必须显式配置且非空；默认选择器 `primary`；
7. 默认 payload 上限 256 KiB；默认限流 60 次/分钟/源组/通道；
8. 默认不向目标暴露源 GUID，只可暴露逻辑 `sourceGroupId`（可配置隐藏）；
9. 跨组交换首期仅支持 TCP 分组通道；回复/回执、离线暂存、多节点、其他传输作为后续扩展；
10. 客户端不获取、也不需要对方 GUID、分组 ID、IP 地址、端口；这些只存在于服务端内部路由和管理端配置中。

---

## 9. 分阶段实施计划

| 阶段 | 内容 | 验收标准 | 状态 |
|---|---|---|---|
| **阶段 0：基线确认** | 确认方案默认项；验证 Qt `QPSQL` 与 `libpq` 在目标平台可用；准备 PostgreSQL 测试环境；记录现有 `ctest` 与压测基线 | 现有测试全绿；PostgreSQL 可连接；目标平台范围确认 | ✅ 已完成（2026-12-19/20：`QPSQL` 驱动可用，PostgreSQL 18 本机连通，`ctest` 双库全绿） |
| **阶段 1：存储抽象与 SQLite 兼容** | `GroupDirectory` 抽象化、`SqliteGroupDirectory` 拆分、`GroupStoreOptions`、迁移框架；保留旧接口与旧数据库文件行为 | 现有核心测试通过；旧 SQLite 文件直接可读；默认行为不变 | ✅ 已完成（`GroupStoreOptions`/`GroupDatabaseRegistry`/`QSqlGroupDirectory`/`SqliteGroupDirectory`，旧 `open(path)` 保持兼容） |
| **阶段 2：PostgreSQL 与迁移工具** | `PostgresGroupDirectory`、连接池、迁移、并发 ID 分配、管理端/节点配置、`sharepanel-db-migrate`、部署依赖 | 同一测试集在 SQLite 和 PostgreSQL 通过；并发创建分组不重号；SQLite→PostgreSQL 迁移后鉴权与数据完整；管理端可连接两种数据库 | ✅ 已完成（`PostgresGroupDirectory`/`PostgresSchema`（advisory lock 分配 ID）/线程感知连接池/`SharePanelMigrateSqliteToPostgres`/节点与管理端 Web、桌面管理端接入） |
| **阶段 3：共享状态与核心运行时** | `SharedState`、`AuthExecutor`、会话清理、异步在线投影、权限撤销、路由与数据库解耦、单分片兼容包装 | 单端口 35 客户端行为与旧版一致；慢鉴权/慢库不阻塞心跳；断开自动离线；单 GUID 替换策略验证通过 | 🟡 进行中：`GroupSharedState`（线程安全在线会话注册表，guid → 会话、groupId → 成员、连接索引、权限版本号）、控制器组内路由改走共享状态、TCP 断连释放会话并清理数据库投影、`group.session.replaced` 顶替通知（含客户端侧回调）、`GroupServerOptions.sharedState` 注入点均已落地并有单测覆盖；`AuthExecutor` 异步鉴权、异步在线投影、权限撤销联动尚未实现 |
| **阶段 4：分组专属端口与多分片** | `group_endpoints`、端口范围分配、`ListenerManager` 动态绑定/解绑、分组端口鉴权、分组独占分片线程/工作线程池、旧共享端口兼容 | 新建分组分配端口并监听；删除分组释放端口并断开旧会话；错组端口鉴权拒绝；端口冲突/耗尽有明确错误；重启恢复监听 | ⏳ 未启动 |
| **阶段 5：跨组实时交换服务端** | 三张交换表、管理 SDK/API、`GroupExchangeService`、路由绑定校验、选择器解析、限流、审计、TCP publish/deliver/resp 流程、SDK 客户端发布/接收 API | 无通道默认拒绝；配置通道后跨组在线投递成功；目标离线 `delivered=0`；伪造 GUID/类型/大小/选择器/限流均拒绝；旧跨组发送仍拒绝；审计无 payload | ⏳ 未启动 |
| **阶段 6：管理端界面与联调** | Admin Web/UI 交换通道/路由配置与审计查看；与 PostgreSQL、分组端口、SharedState 联调；组间跨分片投递 | 管理员可完整配置并查看审计；多端口下跨组交换仍由服务端中转；非管理员无权配置 | ⏳ 未启动 |
| **阶段 7：压测、加固与文档上线** | 单/多分片压测、慢客户端隔离、限流/大消息、故障断开、SQLite→PG 切换演练、更新部署包和文档 | 全量 `ctest`、双数据库测试、跨组交换回归通过；记录实测容量/延迟；完成迁移/回滚文档与部署说明 | ⏳ 未启动 |

阶段 0~2 验证记录（2026-12-20，本机 Windows + MinGW + Qt 6.12 + PostgreSQL 18）：

- `ctest` 默认（仅 SQLite）通过；置 `SHAREPANEL_TEST_PG_HOST`/`SHAREPANEL_TEST_PG_DATABASE` 后同一测试集在 PostgreSQL 上通过；
- 迁移工具：dry-run → 正式迁移（自动 SQLite 备份、单事务提交、行数与内容摘要一致、超管鉴权校验通过）→ 无 `--overwrite` 重跑被拒绝（退出码 4）；
- 管理端 `sharepanel-admin-web --db-driver postgres` 登录、分组列表、客户端账号列表均从 PostgreSQL 正常返回。

后续扩展项（不在首期）：回复/回执、离线暂存与大载荷服务端中转、UDP/WebSocket/MQTT 交换适配、多节点共享状态。

---

## 10. 主要风险与应对

| 风险 | 应对 |
|---|---|
| Qt SQL 线程亲和性 | 每工作线程独立连接，连接池借还，禁止共享 `QSqlDatabase` |
| PostgreSQL 并发重号/主账号冲突 | advisory lock + 唯一/部分唯一约束 + 冲突重试 |
| 每组一线程导致线程过多 | 活跃组独占分片线程；大规模时使用分片工作线程池按组独占绑定 |
| 端口资源/防火墙 | 可配置端口范围并校验冲突；部署文档明确放行范围；端口耗尽明确报错 |
| 密码哈希阻塞网络 | `AuthExecutor` 有界线程池 + 鉴权超时/限流 |
| 跨组慢目标或大载荷拖垮分片 | 有界 Mailbox/发送队列、单条字节上限、限流、慢客户端断开 |
| 管理端在线状态不一致 | `SharedState` 权威，数据库在线投影仅作展示，热路径不读投影 |
| 跨进程权限撤销延迟 | 进程内立即撤销；多进程阶段使用 PostgreSQL `LISTEN/NOTIFY` 或版本号传播 |
| 客户端直连绕过风险 | 分组端口按组鉴权；交换只能经逻辑通道；不向客户端下发对方端点/端口；跨组协议不接收目标地址 |
| SQLite 模式多节点 | 明确仅单节点分组服务；多节点必须 PostgreSQL |
| `qsqlpsql` / `libpq` 依赖缺失 | 阶段 0 验证驱动加载；阶段 2/7 完成打包与启动自检 |

---

## 11. 文档状态

- 第 4 节与阶段 0~2 已实现并验证：PostgreSQL 存储抽象与后端、SQLite→PostgreSQL 迁移工具、节点与管理端 Web/桌面管理端接入；
- 第 5~7 节未开始编码；阶段 3 进行中（共享状态与断连清理已落地，异步鉴权与异步在线投影待做）；
- 后续实施需另行确认启动，并按第 9 节阶段逐项推进。
