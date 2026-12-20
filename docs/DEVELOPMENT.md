# SHarePanel 开发文档

| 项目 | 内容 |
|---|---|
| 文档名称 | SHarePanel S/C 通讯框架开发文档 |
| 版本 | v1.51 |
| 日期 | 2026-12-20 |
| 状态 | 基线稿 |
| 适用范围 | 局域网 S/C 通讯、云同步、多平台客户端、高密度必达验收 |
| 技术基线 | Qt6、C++17/20、CMake、TCP、UDP、MQTT、WebSocket、HTTP |
| 主设计文档 | 分级服务器两级架构的权威设计见 `d:\CodeBudd\SHarePanelServer\docs\INTERMEDIATE_SERVER_DESIGN.md`（已实施）；本文第 13.3/13.4 节为上游仓库已落地的存储后端与共享状态 |

---

## 0. 文档说明

本文档是项目开发、测试、验收和发布的统一基线文档，包含：

1. 系统目标与范围。
2. 核心功能点与优先级。
3. 系统架构与模块划分。
4. 关键技术选型依据。
5. 数据模型与协议定义。
6. 分层、多接口设计与主要接口对象规划。
7. 云端同步协议方案。
8. 局域网使用限制与参数。
9. 多平台支持方案。
10. 高密度消息必达验收条件、补充说明、实测数据与多线程 pacing 测算。
11. 多客户端高密消息最小间隔约束方案。
12. 开发计划、流程与要求。
13. 服务端消息转发、回执与异常判定规则。
14. 短消息竞争格局扩展模块。
15. 基于硬件参数的客户端 GUID 生成机制。
16. 测试策略、追踪矩阵与交付标准。
17. 协议栈代码实现状态、接入点与工程边界。
18. MinGW 编译器构建基线、命令与验证结论。
19. MinGW Release 压力测试复测、缺陷定位与必达上限。
20. 15ms 间隔压力梯度与必达上限。
21. 服务端发送 I/O shard 实现、512B 默认负荷与实测结论。
22. 35 客户端硬上限锁定与超限拒绝策略。
23. 超限客户端的显式连接拒绝消息与客户端停发行为。
24. 35 客户端上限下 256B/512B/1KB 多轮压力测试。
25. 25ms 间隔下 35 客户端稳定性测算。
26. 客户端接收队列、处理线程与 pacing 时钟改进。
27. TCP 通道在 35 客户端同条件下的全广播压测与 UDP 对照结论。
28. TCP 通道的 35 客户端准入、显式拒绝、逐 socket 背压隔离与加长窗口复测。
29. TCP 与 UDP 在 35 客户端最坏载荷下的 3 分钟长时稳定性对照与最佳方案结论。
30. SDK 组件化封装、CMake 导出、使用说明书与四类可运行调用示例。
31. SDK 统一日志出口，UDP/TCP 日志、错误、拒绝与同步失败统一路由。
32. 客户端心跳保活接口、服务端两字节后缀回应、空闲触发与连接状态识别。
33. 修复 UDP 发送 shard 停止时跨线程销毁 QObject 导致的 Qt Debug 断言。
34. 压测工具支持心跳、业务发送窗口与空闲窗口，并完成带心跳稳定性测试。
35. 心跳默认间隔与最小间隔统一约束为 15 秒。
36. 数据负荷与编解码器（见 5.12）：数据负荷结构、`ILoadDataCodec` 抽象接口、编解码器注册工厂与扩展指南。

后续任何需求变更，必须同步更新本文档、接口定义、测试用例和验收标准。

---

# 1. 目标与范围

## 1.1 开发目标

开发一套基于 Qt6 C++ 的 Server/Client 通讯框架，并扩展云端同步和多平台支持。

核心目标：

1. 支持 1 个 Server 与 N 个 Client 的局域网通讯。
2. 支持单播、组播、广播三种消息共享模式。
3. 局域网实时小消息端到端 P99 ≤ 50ms。
4. 在额定高密度负载内，已接收的必达消息 100% 到达。
5. 支持 MQTT、WebSocket、HTTP 三种云端同步协议。
6. 支持 Windows、macOS、Linux、Android、HarmonyOS。
7. 统一核心功能、数据模型和接口抽象。
8. 建立可自动化、可回归、可发布的工程体系。

## 1.2 本期范围

- TCP 控制通道。
- UDP 单播数据通道。
- UDP 组播/广播通道。
- 消息头编解码、CRC32C、序号、时间戳、deadline。
- 消息体校验字节、目的方 ID、业务载荷内部结构。
- 分片、重组、ACK/NACK、选择性重传。
- 会话管理、组管理、路由分发。
- outbox/inbox 持久化与幂等同步。
- MQTT、WebSocket、HTTP 云同步适配。
- 桌面端、Android、HarmonyOS UI 与平台适配。
- 分级消息密度测试 D0~D5。
- CI/CD、打包、签名、发布流程。

## 1.3 非目标

- 公网 NAT 穿透。
- 客户端之间 P2P 直连。
- Web 管理后台。
- 完整证书 CA 体系。
- 跨地域 WAN 加速。
- FEC 前向纠错作为后续增强项；业务载荷层已实现 LZ4/Zstd 压缩。

---

# 2. 核心功能点与优先级

| 需求 ID | 功能点 | 优先级 | 说明 |
|---|---|---|---|
| FR-001 | 72B 本地消息头编解码 | P0 | 固定长度、小端序、CRC |
| FR-002 | CRC32C 校验 | P0 | 头和 payload 完整性 |
| FR-003 | 大消息分片与重组 | P0 | UDP 1200B 分片，乱序重组 |
| FR-004 | TCP 控制通道 | P0 | 注册、心跳、组管理 |
| FR-005 | UDP 单播数据通道 | P0 | 低延迟点到点数据 |
| FR-006 | UDP 组播/广播通道 | P0 | Server 到 N Client |
| FR-007 | 单播/组播/广播路由 | P0 | 按 targetId/groupId 分发 |
| FR-008 | 序号、去重、排序窗口 | P0 | 保证顺序和唯一性 |
| FR-009 | ACK/NACK 选择性重传 | P0 | UDP 必达核心机制 |
| FR-010 | outbox/inbox 持久化 | P0 | ACCEPTED 前落盘 |
| FR-011 | 高密度必达保证 | P0 | 已接收必达消息 100% 到达 |
| FR-012 | 流量控制与水位保护 | P0 | 令牌桶、信用窗口、EDF |
| FR-013 | MQTT 云同步 | P0 | 主链路 |
| FR-014 | WebSocket 云同步 | P1 | 实时交互链路 |
| FR-015 | HTTP 批量同步 | P1 | 批量、对象引用、降级 |
| FR-016 | Windows/macOS/Linux 适配 | P0 | 桌面端必须支持 |
| FR-017 | Android 适配 | P1 | 移动端支持 |
| FR-018 | HarmonyOS 适配 | P1 | ArkUI + NAPI |
| FR-019 | 响应式 UI | P1 | 多屏幕尺寸适配 |
| FR-020 | 安全鉴权、签名、ACL | P0 | 云链路安全 |
| FR-021 | 指标采集与日志 | P0 | 延迟、吞吐、丢包 |
| FR-022 | LZ4/Zstd 压缩 | P1 | 已实现：业务载荷 sections 按 `compression` 字段压缩，默认 `None` |
| FR-023 | FEC 前向纠错 | P2 | 后续版本 |
| FR-024 | Web 管理后台 | P2 | 后续版本 |
| FR-025 | 消息体目的方 ID 过滤 | P0 | 独立 4 字节结构，控制接收范围 |
| FR-026 | 业务载荷内部结构 | P0 | 版本化头 + TLV 段，支持压缩/加密/扩展 |
| FR-027 | 消息体校验字节 | P0 | 固定字节模式，检测错误字节序和格式错位 |
| FR-028 | 服务端消息转发与发送回执 | P0 | 广播给全部客户端（含来源客户端），替换服务端时间戳与序号，维护最后消息体副本做重复/异常判定 |
| FR-029 | 短消息优先权竞争扩展 | P1 | 无数据载荷短消息竞争，服务端裁决发送权，令牌、窗口、等级与冲突处理 |
| FR-030 | 多客户端高密最小间隔约束 | P0 | 全局密度、短长窗口、排队限速、公平份额、临界保护和超限策略 |
| FR-031 | 基于硬件参数的客户端 GUID | P1 | 32 字节稳定 GUID，采集 CPU/GPU/内存/硬盘/主板参数，支持扩展与替换 |
| FR-032 | 1ms 发送间隔最大负荷实测 | P1 | 基于本地运行数据测算全客户端必达条件下的最大消息速率与吞吐量 |
| FR-033 | 多线程 pacing 负荷测算 | P1 | 客户端线程化与 pacing 条件下的最大客户端数、正确率与限制 |
| FR-034 | 协议栈代码实现完成 | P0 | ACK/NACK、路由、云信封、outbox/inbox、数据变换、TCP/云传输及服务端/客户端接入 |
| FR-035 | MinGW 编译器支持 | P1 | 使用 MinGW 13.1 + Qt MinGW 构建、编译并运行全部单元测试 |
| FR-036 | MinGW Release 压力测试复测 | P0 | 1KB/1ms 单线程与多线程压力梯度、全客户端必达上限、重复/损坏/乱序指标 |
| FR-037 | 15ms 间隔压力测试 | P0 | 1KB/15ms 单线程与多线程压力梯度、全客户端必达上限 |
| FR-038 | 服务端发送 I/O shard | P0 | 1~8 个发送分片、批量共享载荷扇出、512B 默认负荷 |
| FR-039 | 35 客户端硬上限 | P0 | 服务端准入控制、超限丢弃、压力工具参数约束 |
| FR-040 | 显式连接拒绝 | P0 | 超限客户端收到拒绝消息、客户端停发并暴露拒绝状态 |
| FR-041 | 35 客户端多载荷多轮压测 | P1 | 256B/512B/1KB × 3 轮，单线程与多线程 pacing 对照 |
| FR-042 | 25ms 稳定性测算 | P1 | 35 客户端、25ms、256B/512B/1KB × 3 轮稳定性 |
| FR-043 | 客户端收发解耦 | P1 | 接收队列、处理线程、pacing 时钟补偿、并发状态保护 |
| FR-044 | TCP 同条件对比 | P1 | 35 客户端、15ms/25ms、256B/512B/1KB × 3 轮 TCP 全广播压测 |
| FR-045 | TCP 准入与背压加固 | P0 | TCP 35 客户端上限、显式拒绝、逐 socket 写队列、慢客户端隔离与加长窗口复测 |
| FR-046 | 长时稳定性选型 | P0 | TCP/UDP 在 35 客户端、1KB 载荷下 3 分钟稳定性对照与最佳方案结论 |
| FR-047 | SDK 组件化 | P0 | SDK 门面 API、CMake 导出、使用说明书与可运行示例 |
| FR-048 | SDK 统一日志 | P0 | 单一日志出口、日志级别、模块标识、错误/拒绝/编解码失败统一路由 |
| FR-049 | UDP 心跳保活 | P0 | 客户端空闲心跳、使能开关、间隔配置、服务端两字节后缀回应与连接状态识别 |
| FR-050 | 带心跳稳定性测试 | P0 | 35 客户端在业务/空闲交替窗口下启用心跳的长时间稳定性验证 |
| FR-051 | 载荷数据集编解码器 | P0 | 面向使用者的自定义负荷数据集接口、默认 TLV 实现、SDK 注入与完整数据集发送 |
| FR-052 | SDK 发送队列 | P0 | SDK 内部管理重复、延迟和间隔发送，提供入队、取消、暂停、恢复与统计 |
| FR-053 | TCP 心跳保活 | P0 | TCP 控制帧心跳、服务端后缀回应、客户端空闲触发与连接状态识别 |
| FR-054 | SDK MQTT 客户端/服务端 | P0 | SDK 暴露 MQTT 发布/订阅句柄，复用云传输与信封模型，支持收发密度验证 |
| FR-055 | MQTT QoS1 必达机制 | P0 | PUBACK、in-flight 窗口、持久化重投、退避重试和背压拒绝 |
| FR-056 | SDK WebSocket 客户端/服务端 | P0 | WebSocket 发布订阅句柄、服务端广播、35 终端 25ms 密度验证 |
| FR-057 | TCP 服务端定向单播 | P0 | 服务端按 clientId 向指定 TCP 客户端发送，SDK 暴露 Result 接口并验证只对目标送达 |
| FR-058 | 客户端名称与 GUID 资料 | P0 | 客户端携带名称和 GUID 加入分组，服务端维护并查询成员资料 |
| FR-059 | SQLite3 分组数据库 | P0 | 存储管理账号、唯一/自动分组 ID、密码哈希、客户端 GUID 与名称 |
| FR-060 | 分组管理账号 | P0 | 一个管理账号对应一个分组，账号密码用于客户端鉴权 |
| FR-061 | 分组成员资料查询 | P0 | 客户端向服务器申请当前分组其他客户端的名称、GUID 等资料 |
| FR-062 | 按 GUID 分组定向发送 | P0 | 客户端指定分组内目标 GUID 发送消息，跨分组目标拒绝 |
| FR-063 | 文件分块消息与专用编解码器 | P0 | 定义 128 字节固定帧头、req/ready/data/done/ok/error/cancel 七类消息、CRC32C 与 SHA-256 校验 |
| FR-064 | 文件推送与拉取会话 | P0 | 实现 push/upload 与 pull/download 状态机，支持分块确认、断点偏移、结束确认与取消 |
| FR-065 | 服务端纯转发文件传输 | P0 | 复用分组 GUID 定向通道，服务端只转发原始文件帧，不解析文件内容、不落盘 |
| FR-066 | 超级管理员引导账号 | P0 | 首次打开数据库自动创建 `admin/admin` 超级管理员，仅保存随机盐与迭代哈希 |
| FR-067 | 管理员账号增删与权限校验 | P0 | 仅超级管理员可新增/删除普通管理员，支持密码修改、重复账号拒绝与删除保护 |
| FR-068 | 文件传输测试 Web 控制台 | P0 | 浏览器显示分组客户端，选择目标后推送本地文件或从目标拉取文件，展示进度、速率、耗时与错误 |
| FR-069 | 文件传输单播边界 | P0 | TCP 文件会话只接受单个具体 GUID；拒绝空目标、多目标、通配符与广播/组播伪目标；广播帧不得进入单播状态机 |
| FR-070 | MQTT 分组广播文件分发 | P0 | 需要一对多分发时使用 MQTT 主题发布/订阅，按桥接分组隔离主题并校验成员身份，复用统一文件消息与校验机制 |
| FR-071 | 跨平台 SDK 与独立进程 | P0 | SDK 与 `sharepanel-node` 独立进程同时覆盖 Windows、Android、Linux x86-64 与 Linux arm64；统一使用 Qt6 Core/Network/WebSockets/Sql |
| FR-072 | 常驻进程守护程序 | P0 | 在 Windows、Android、Linux x86-64、Linux arm64 上开机自启并常驻；配置文件/命令行管理多个目标进程；异常退出自动重启、记录日志；提供启动/停止/重启/状态查询并限制资源占用 |
| FR-073 | 数据负荷编解码器与可扩展注册机制 | P0 | 定义 `sc::load` 数据负荷结构与 `ILoadDataCodec` 抽象接口；提供按 `protocolId`/`name` 注册与查找的编解码器注册表和 SDK 工厂，支持二次集成者扩展更多协议类型 |

---

# 3. 系统架构与模块划分

## 3.1 总体架构

```text
LAN Client A ─┐
LAN Client B ─┼─ TCP/UDP ─> Edge Server ─> Cloud Sync Gateway ─┐
LAN Client C ─┘                                  │              │
                                                 ├─ MQTT Adapter ───> Cloud Broker
                                                 ├─ WS Adapter ─────> Cloud WS Gateway
                                                 └─ HTTP Adapter ───> Cloud REST API
```

本地消息优先在 LAN 内完成投递，云端同步异步进行，不阻塞本地 50ms 延迟目标。

## 3.2 分层结构

```text
UI Layer
  QML ViewModel / ArkUI ViewModel
        ↓
Application Layer
  UseCase / Controller / AppFacade
        ↓
Core Layer
  Protocol / Router / Reliability / Sync / Metrics
        ↓
PAL Layer
  File / Network / Security / Permission / Lifecycle / Time
        ↓
Platform Implementations
  Windows / macOS / Linux / Android / HarmonyOS
```

依赖方向：

```text
UI → Application → Core → PAL → Platform
```

禁止反向依赖，禁止 Core 直接引用平台 SDK 或 UI 框架。

## 3.3 模块职责

| 模块 | 职责 |
|---|---|
| `ProtocolCodec` | 本地消息头、消息体校验字节、云信封编解码、CRC32C |
| `BodyGuardValidator` | 校验消息体固定字节和字节序标记 |
| `BusinessPayloadCodec` | 业务载荷 TLV 编解码 |
| `MessageFragmenter` | 大消息分片 |
| `MessageReassembler` | 分片重组、乱序、去重、超时清理 |
| `SessionRegistry` | clientId 到会话映射 |
| `GroupRegistry` | groupId 到成员集合映射 |
| `RouteTable` | 单播/组播/广播路由快照 |
| `MessageRouter` | 按路由结果发送 |
| `MessageForwarder` | 服务端全量广播、来源客户端回执、时间戳与序号规范化、异常隔离 |
| `LastMessageStore` | 保存最后一条已接受消息体副本及稳定指纹 |
| `SequenceAllocator` | 分配服务端全局单调递增接收序号 |
| `BodyComparator` | 比较稳定消息体指纹，判定重复与异常 |
| `AckNackEngine` | ACK/NACK、重传、NACK 抑制 |
| `FlowController` | 令牌桶、信用窗口、队列水位 |
| `SqliteSyncJournal` | outbox/inbox、幂等、补传 |
| `TcpControlChannel` | TCP 控制面 |
| `UdpDataChannel` | UDP 数据面 |
| `CloudSyncGateway` | 云同步总入口 |
| `TransportSelector` | MQTT/WS/HTTP 选择 |
| `MetricsCollector` | 延迟、吞吐、丢包、队列统计 |
| `PlatformAdapter` | 平台能力抽象 |

## 3.3.1 扩展模块类

| 扩展模块类 | 成员 | 用途 |
|---|---|---|
| FlowControl | `IntervalScheduler` | 多客户端高密消息最小间隔约束、排队、限速与公平调度 |
| PriorityCompetition | `PriorityProtocolCodec`、`PriorityArbiter`、`PriorityClient` | 无数据载荷短消息竞争、服务端集中裁决、令牌与发送窗口 |
| ForwardingExtension | `MessageForwarder`、`LastMessageStore`、`BodyComparator` | 服务端全量广播、来源回执、时间戳与序号规范化、重复/异常判定 |
| HardwareIdentity | `IHardwareInfoCollector`、`IClientIdGenerator`、`ClientIdProvider` | 基于硬件参数的稳定 32 字节客户端 GUID 生成、缓存与刷新 |

扩展模块类依附于 Core，不反向修改基础协议语义；通过公共接口被服务端、客户端或第三方组件组合使用。

## 3.4 线程模型

| 对象 | 所属线程 | 说明 |
|---|---|---|
| `TcpControlChannel` | 控制线程 | socket 不跨线程 |
| `UdpDataChannel` | 数据 I/O shard | 每 socket 固定 shard |
| `MessageRouter` | 数据 I/O shard | 与发送端同线程 |
| `SyncJournal` | 同步线程 | SQLite 连接线程绑定 |
| `CloudTransport` | 云线程 | 每个 adapter 独立线程 |
| ViewModel | UI 线程 | 只处理 UI 状态 |
| Metrics | 全局 | 原子写入快照读取 |

跨线程调用必须通过 `IEventDispatcher::post()`。

---

# 4. 关键技术选型依据

| 技术点 | 选型 | 依据 |
|---|---|---|
| 控制面 | TCP | 可靠、有序、连接状态清晰 |
| 实时数据面 | UDP | 无 TCP 队头阻塞，延迟可控 |
| 可靠数据面 | TCP + outbox | 简化可靠传输，保证必达 |
| 广播 | `GROUP_ALL` 组播 | 避免 L2 广播风暴 |
| 组播 | IP Multicast | 一份数据服务 N 个客户端 |
| 消息头 | 固定 72B 小端序 | 解析快，跨语言友好 |
| 消息体校验字节 | 固定 raw byte marker | 不依赖整数解析，天然抗字节序错误 |
| 校验 | CRC32C | 高性能，可硬件加速 |
| 分片大小 | 1200B | 避免 IP 分片 |
| 持久化 | SQLite WAL | 轻量、可靠、跨平台 |
| 云主链路 | MQTT | 发布订阅、QoS、持久会话 |
| 实时交互 | WebSocket | 双向、浏览器友好 |
| 批量同步 | HTTP | 兼容、批量、对象上传 |
| 多平台 Core | 标准 C++ | 避免 HarmonyOS 对 Qt 的依赖 |
| HarmonyOS UI | ArkUI + NAPI | 官方原生路线，降低长期风险 |

---

# 5. 数据模型与协议定义

## 5.1 本地消息头

固定 72 字节，所有多字节字段小端序。

| 字段 | 类型 | 说明 |
|---|---|---|
| `magic` | `quint32` | 协议魔数 |
| `version` | `quint8` | 协议版本 |
| `headerLen` | `quint8` | 固定 72 |
| `flags` | `quint16` | 分片/压缩/加密/ACK/校验字节/目的方ID存在标志 |
| `type` | `quint8` | 消息类型 |
| `delivery` | `quint8` | 单播/广播/组播 |
| `qos` | `quint8` | BestEffort/AckNack/Reliable |
| `priority` | `quint8` | 0~7 |
| `seq` | `quint64` | 单调递增序号 |
| `timestampUs` | `quint64` | 发送时间戳 |
| `senderId` | `quint32` | 发送方 ID |
| `targetId` | `quint32` | 单播目标 |
| `groupId` | `quint32` | 组播/广播组 |
| `payloadLen` | `quint32` | 逻辑载荷长度 |
| `wireLen` | `quint32` | 线上载荷长度 |
| `messageId` | `quint32` | 消息 ID |
| `fragmentIndex` | `quint16` | 分片序号 |
| `fragmentCount` | `quint16` | 总分片数 |
| `fragmentOffset` | `quint32` | 分片偏移 |
| `deadlineDeltaUs` | `quint32` | 最大生命周期，建议 50000us |
| `headerCrc` | `quint32` | 覆盖头字段 0~63 |
| `payloadCrc` | `quint32` | CRC32C，覆盖 MessageBodyGuard + MessageDestination + wirePayload |

## 5.1.0 消息体校验字节（MessageBodyGuard）

为检测错误字节序、格式错位或把其他数据误当作消息体解析，消息体开头增加固定校验字节结构。该结构全部使用原始字节数组，不按整数解析，因此不依赖平台字节序。

```cpp
#pragma pack(push, 1)
struct MessageBodyGuard {
    quint8 magic[4];       // 固定 ASCII: 'S','H','B','G'
    quint8 endianMark[4];  // 固定字节: 0x01,0x02,0x03,0x04
};
#pragma pack(pop)

static_assert(sizeof(MessageBodyGuard) == 8);

inline constexpr quint8 kBodyGuardMagic[4] = {'S', 'H', 'B', 'G'};
inline constexpr quint8 kBodyEndianMark[4] = {0x01, 0x02, 0x03, 0x04};
```

字段说明：

| 字段 | 长度 | 说明 |
|---|---:|---|
| `magic` | 4B | 固定原始字节 `SHBG`，用于识别消息体起点 |
| `endianMark` | 4B | 固定原始字节 `01 02 03 04`，用于检测字节序错读或结构错位 |

标志位：

```cpp
enum MessageBodyFlag : quint16 {
    FlagHasBodyGuard   = 1u << 8,
    FlagHasDestination = 1u << 7
};
```

线格式更新为：

```text
[MessageHeader 72B]
[MessageBodyGuard 8B]
[MessageDestination 4B]
[PayloadHeader 28B]
[PayloadSectionHeader 8B][section value]
...
```

长度与校验规则：

- `wireLen = sizeof(MessageBodyGuard) + sizeof(MessageDestination) + wirePayload.size()`。
- `payloadLen = sizeof(PayloadHeader) + logicalLength`，不包含 `MessageBodyGuard` 和 `MessageDestination`。
- `payloadCrc = CRC32C(MessageBodyGuard + MessageDestination + wirePayload)`。
- 接收端必须先按原始字节比较 `magic` 和 `endianMark`，再做任何多字节字段解析。
- 任一校验字节不匹配，直接丢弃消息，并计入指标 `body_guard_mismatch`。
- 未设置 `FlagHasBodyGuard` 时按旧格式解析；协议 `version >= 2` 时要求必须设置。

校验流程：

```text
1. 校验 MessageHeader.headerCrc
2. 若 FlagHasBodyGuard 置位：
   2.1 比较 magic == "SHBG"
   2.2 比较 endianMark == {01,02,03,04}
   2.3 任一失败 → 丢弃并计数
3. 校验 MessageHeader.payloadCrc
4. 解析 MessageDestination
5. 执行目的方过滤
6. 解析 BusinessPayload
```

## 5.1.1 消息体目的方 ID 结构（MessageDestination）

消息体新增一个独立结构，用于接收端过滤消息的作用范围。该字段不同于 `targetId/groupId`：`targetId/groupId` 决定网络路由路径，`destinationId` 决定哪些逻辑接收方应该消费该消息。

```cpp
#pragma pack(push, 1)
struct MessageDestination {
    quint32 destinationId{0};
};
#pragma pack(pop)

static_assert(sizeof(MessageDestination) == sizeof(quint32));
static_assert(sizeof(MessageDestination) == 4);
```

取值约定：

| 值 | 含义 |
|---:|---|
| `0x00000000` | `AllReceivers`，不过滤，所有接收方均可处理，兼容旧消息 |
| `0x00000001 ~ 0x7FFFFFFF` | 客户端/设备 ID 范围 |
| `0x80000000 ~ 0xFFFFFFFE` | 业务自定义范围 ID，例如角色、租户子域、业务分区 |
| `0xFFFFFFFF` | 保留，Server 内部使用 |

过滤规则：

```text
accept = destinationId == 0 || receiver.scopeIds.contains(destinationId)
```

过滤发生在 CRC 校验和重组之后、业务分发之前。被过滤消息计入指标 `destination_filtered`，不进入业务回调。

配套结构体：

```cpp
struct ReceiverContext {
    quint32 localClientId{0};
    std::vector<quint32> scopeIds;
};

struct Message {
    MessageHeader header;
    MessageBodyGuard guard;
    MessageDestination destination;
    Bytes wirePayload;
    Bytes logicalPayload;
    BusinessPayload businessPayload;
};
```

## 5.1.2 业务载荷内部结构（BusinessPayload）

业务载荷采用“固定头 + TLV 段”的自描述结构，目标是：

1. 版本化，便于长期演进。
2. 可扩展，不改变消息头即可增加业务字段。
3. 支持 LZ4/Zstd 压缩；加密与附件引用按协议字段预留。
4. 可被分片传输，重组后再解析。
5. 对 Core 层透明，业务层只面对 `BusinessPayload` 对象。

说明：负荷内部的字段级编解码见 5.12，与 `BusinessPayload` 的外层 TLV 编解码是不同层次。

当前 `BusinessPayloadCodec` 按 `header.compression` 对 sections 区域执行 `None` / LZ4 block / Zstd frame 编解码：`logicalLength` 记录压缩前 sections 长度，`wireLength` 记录线上长度，`contentCrc` 始终覆盖压缩前的 canonical sections；`PayloadCompressed` 标志由编码器根据算法自动设置。未知算法、压缩标志不一致、解压失败、长度异常与加密载荷均被拒绝。

### 结构定义

```cpp
enum class PayloadEncoding : quint8 {
    Raw = 0,
    Cbor = 1,
    Json = 2,
    Protobuf = 3,
    Custom = 255
};

enum class PayloadCompression : quint8 {
    None = 0,
    Lz4 = 1,
    Zstd = 2
};

enum class PayloadEncryption : quint8 {
    None = 0,
    AesGcm = 1
};

enum PayloadHeaderFlag : quint16 {
    PayloadHasMeta         = 1u << 0,
    PayloadHasAttachments  = 1u << 1,
    PayloadCompressed      = 1u << 2,
    PayloadEncrypted       = 1u << 3,
    PayloadContentCrcValid = 1u << 4
};

enum class PayloadSectionTag : quint16 {
    Meta        = 0x0001,
    Body        = 0x0002,
    Attachments = 0x0003,
    Extension   = 0x0004,
    UserBegin   = 0x8000
};

enum PayloadSectionFlag : quint16 {
    SectionCritical  = 1u << 0,
    SectionReference = 1u << 1,
    SectionEncrypted = 1u << 2,
    SectionInline    = 1u << 3
};

#pragma pack(push, 1)
struct PayloadHeader {
    quint16 magic;          // 'BP'，固定 0x5042
    quint8  version;        // 当前为 1
    quint8  encoding;       // PayloadEncoding
    quint8  compression;    // PayloadCompression
    quint8  encryption;     // PayloadEncryption
    quint16 flags;          // PayloadHeaderFlag
    quint16 sectionCount;   // TLV 段数量，最大 64
    quint16 reserved;       // 固定 0
    quint32 logicalLength;  // 压缩/加密前 sections 长度
    quint32 wireLength;     // 压缩/加密后 sections 长度
    quint32 contentCrc;     // 逻辑 sections CRC32C
    quint32 headerCrc;      // PayloadHeader CRC32C
};
static_assert(sizeof(PayloadHeader) == 28);

struct PayloadSectionHeader {
    quint16 tag;
    quint16 flags;
    quint32 length;
};
static_assert(sizeof(PayloadSectionHeader) == 8);
#pragma pack(pop)

struct PayloadSection {
    PayloadSectionHeader header;
    Bytes value;
};

struct BusinessPayload {
    PayloadHeader header;
    std::vector<PayloadSection> sections;
};
```

### PayloadHeader 字段说明

| 字段 | 说明 |
|---|---|
| `magic` | 固定 `0x5042`，标识 BusinessPayload |
| `version` | 内部结构版本，当前为 1 |
| `encoding` | Body 段编码方式 |
| `compression` | sections 区域压缩算法 |
| `encryption` | sections 区域加密算法 |
| `flags` | 是否存在 Meta/Attachments、是否压缩/加密、contentCrc 是否有效 |
| `sectionCount` | TLV 段数量，最大 64 |
| `logicalLength` | 压缩/加密前所有 section header + value 的总长度 |
| `wireLength` | 压缩/加密后 sections 区域的线长度 |
| `contentCrc` | CRC32C，覆盖压缩/加密前的 canonical sections |
| `headerCrc` | CRC32C，覆盖 PayloadHeader 前 24 字节 |

### Section 约定

| Tag | 名称 | 必选性 | 说明 |
|---:|---|---|---|
| `0x0001` | `Meta` | 可选 | 业务元数据，CBOR 编码，建议 ≤ 4KB |
| `0x0002` | `Body` | 必须且仅一次 | 主业务对象，编码由 `encoding` 指定 |
| `0x0003` | `Attachments` | 可选 | 小附件或大对象引用，建议 ≤ 64 项 |
| `0x0004` | `Extension` | 可选 | 框架扩展字段 |
| `0x8000~0xFFFF` | 用户自定义 | 可选 | 业务私有段 |

Section 处理规则：

1. 未知且非 `SectionCritical` 的段忽略并记录指标。
2. 未知且 `SectionCritical` 的段导致消息解析失败。
3. `Body` 必须存在且只能出现一次。
4. `SectionReference` 表示 value 为对象引用，而不是内联数据。
5. 分片可以跨越任意 Section 边界，重组完成后再解析 TLV。

### 发送与接收流程

发送流程：

```text
1. 构造 Meta/Body/Attachments/Extension Sections
2. 计算压缩前 logicalLength 与 contentCrc
3. 按 compression 对 sections 区域执行 None/LZ4/Zstd 压缩
4. 加密为协议预留，当前实现返回 Unsupported
5. 生成 PayloadHeader，并按算法设置 PayloadCompressed
6. wirePayload = PayloadHeader + sectionsWire
7. 生成 MessageBodyGuard
8. MessageHeader.payloadCrc = CRC32C(MessageBodyGuard + MessageDestination + wirePayload)
9. 将完整消息体交给分片器
```

接收流程：

```text
1. 重组完整 MessageBodyGuard + MessageDestination + wirePayload
2. 校验 MessageHeader.headerCrc
3. 校验 MessageBodyGuard 固定字节
4. 校验 MessageHeader.payloadCrc
5. 解析 MessageDestination 并执行目的方过滤
6. 解析 PayloadHeader
7. 校验 compression/encryption 枚举与 PayloadCompressed 标志一致性；加密当前返回 Unsupported
8. 校验 headerCrc
9. 按 compression 解压 sectionsWire 为 canonical sections
10. 校验 contentCrc
11. 按 sectionCount 解析 TLV
12. 校验 Body 必选性与未知 Critical 段
13. 构造 BusinessPayload 并交给业务层
```

### 约束参数

| 参数 | 默认值 | 说明 |
|---|---:|---|
| `payload.maxSections` | 64 | 最大段数 |
| `payload.metaMaxBytes` | 4096 | Meta 段上限 |
| `payload.bodyMaxBytes` | 由 `payloadLen` 限制 | Body 段上限 |
| `payload.attachmentsMaxItems` | 64 | 附件/引用最大数量 |
| `payload.extensionMaxBytes` | 65536 | Extension 段上限 |
| `payload.defaultEncoding` | Cbor | 默认业务编码 |
| `payload.defaultCompression` | None | 默认不压缩，保证低延迟 |
| `payload.maxLogicalBytes` | 64 MiB | 解压保护上限，防止恶意 `logicalLength` 过度分配 |
| `payload.defaultEncryption` | None | 协议预留，当前实现返回 `Unsupported` |

### 验证

`tests/test_core/main.cpp` 的 `testBusinessPayloadCompressionRoundTrip()` 覆盖 `None` / LZ4 / Zstd 三种算法的编码后解码往返，校验 `logicalLength`、`wireLength`、`contentCrc` 与 `PayloadCompressed` 标志；`testBusinessPayloadCompressionFailures()` 覆盖未知算法、加密载荷、压缩标志不一致、`logicalLength` 异常、截断数据以及 LZ4/Zstd 数据损坏。`testCustomPayloadDatasetCodec()` 在默认实现与自定义前缀实现两条解码器路径上重复三种压缩模式的往返。`examples/sdk/sdk_payload_codec.cpp` 使用 Zstd 演示 SDK 侧调用。

## 5.2 核心枚举

```cpp
enum class DeliveryMode : quint8 {
    Unicast = 0,
    Broadcast = 1,
    Multicast = 2
};

enum class QosLevel : quint8 {
    BestEffort = 0,
    AckNack = 1,
    Reliable = 2
};

enum class MessageType : quint8 {
    Data = 1,
    Register = 2,
    Heartbeat = 3,
    JoinGroup = 4,
    LeaveGroup = 5,
    Ack = 6,
    Nack = 7,
    Credit = 8,
    Error = 9
};
```

## 5.3 云消息信封 CloudEnvelope

| 字段 | 类型 | 说明 |
|---|---|---|
| `schemaVersion` | `quint16` | 云信封版本 |
| `envelopeId` | UUID 字符串 | 全局唯一，幂等键 |
| `tenantId` | string | 租户 ID |
| `edgeId` | `quint32` | Server ID |
| `source` | struct | 来源类型和 ID |
| `target` | struct | 目标类型和 ID |
| `destinationId` | `quint32` | 接收范围过滤 ID |
| `streamKey` | string | 有序流键 |
| `streamSeq` | `quint64` | 流序号 |
| `type` | string | data/command/state/config |
| `delivery` | enum | unicast/multicast/broadcast |
| `syncScope` | enum | 同步范围 |
| `qos` | enum | 服务质量 |
| `priority` | `quint8` | 优先级 |
| `createdUs` | `quint64` | 创建时间 |
| `expiresUs` | `quint64` | 过期时间 |
| `hlc` | struct | 混合逻辑时钟 |
| `payloadMode` | enum | inline/reference |
| `payloadEncoding` | enum | sc-wire-v1/cbor/json/raw/protobuf |
| `payload` | bytes | inline 载荷 |
| `objectRef` | struct | 大对象引用 |
| `signature` | bytes | 签名 |
| `traceId` | string | 链路追踪 |

MQTT/WS 默认使用 CBOR，HTTP 使用 JSON。

当 `payloadEncoding = sc-wire-v1` 时：

```text
CloudEnvelope.payload = [MessageBodyGuard][MessageDestination][PayloadHeader][sectionsWire]
```

当 `payloadEncoding = cbor/json/protobuf` 时，`payload` 表示单个 Body 段的规范化内容，Server 需先转换成本地 `wirePayload`，再进入 LAN 路由。

## 5.4 本地消息到云信封映射

| 本地字段 | 云字段 | 说明 |
|---|---|---|
| `senderId` | `source.id` | 加 edgeId 前缀 |
| `targetId` | `target.kind=device` | 单播 |
| `groupId` | `target.kind=group` | 组播 |
| `MessageDestination.destinationId` | `CloudEnvelope.destinationId` | 接收范围过滤 |
| `GROUP_ALL` | `target.kind=all` | 广播 |
| `seq` | `streamSeq` | 按 streamKey 编号 |
| `messageId` | `envelopeId` 组成项 | 幂等 |
| `deadlineDeltaUs` | `expiresUs` | 过期控制 |
| `qos` | `qos` | 直接映射 |
| `priority` | `priority` | 直接映射 |
| `wirePayload` / `BusinessPayload` | `CloudEnvelope.payload` | `sc-wire-v1` 保留完整内部结构 |

云端下行同样按 `destinationId` 过滤，规则与 LAN 一致：

```text
destinationId == 0 || receiver.scopeIds.contains(destinationId)
```

## 5.5 持久化模型

```text
outbox:
  envelope_id, tenant_id, edge_id, stream_key, stream_seq,
  transport, status, attempts, next_retry_at_ms,
  payload, created_at_ms, expires_at_ms, last_error

inbox:
  envelope_id, stream_key, stream_seq,
  received_at_ms, delivered_at_ms
```

SQLite 使用 WAL 模式，`envelope_id` 唯一约束保证幂等。

## 5.6 服务端消息转发与发送回执

服务端接收任一客户端消息后，执行规范化并转发给**当前已登记的全部客户端**，包括消息来源客户端。来源客户端收到的这份转发消息即作为服务端发送回执，用于证明该消息已被服务端接受、已分配服务端序号并进入广播序列。

### 5.6.1 输入输出结构

```cpp
enum class ForwardStatus {
    Forwarded,           // 已成功提交广播
    ForwardedPartial,    // 部分目标发送失败，但消息已进入广播序列
    SuppressedDuplicate, // 与最后消息体副本重复，已抑制
    RejectedInvalid,     // 格式或字段非法
    RejectedAnomaly,     // 重复来源、序号异常或内容异常
    Deferred,            // 服务端过载，稍后重试
    Failed               // 服务端内部失败
};

enum class ForwardReason {
    None,
    MalformedMessage,
    ChecksumFailed,
    MissingRequiredField,
    OversizedMessage,
    UnknownSource,
    DuplicateLastBody,
    SameBodyDifferentSource,
    SequenceGap,
    TimestampRegression,
    QueueFull,
    BroadcastFailed,
    InternalError
};

struct Endpoint {
    std::string host;
    std::uint16_t port = 0;
};

struct ForwardInput {
    Endpoint sourceEndpoint;
    std::uint32_t sourceClientId = 0;
    std::uint64_t ingressUs = 0;       // 接收线程捕获的原始到达时间
    Bytes clientWireMessage;           // 客户端原始线格式消息
    Message decodedMessage;            // 已解析的逻辑消息
};

struct SendOutcome {
    Endpoint target;
    bool accepted = false;
    ForwardReason reason = ForwardReason::None;
};

struct ForwardOutput {
    ForwardStatus status = ForwardStatus::Failed;
    ForwardReason reason = ForwardReason::None;

    std::uint64_t serverSeq = 0;        // 仅已接受消息大于 0
    std::uint64_t serverReceiveUs = 0;  // 仅已接受消息大于 0

    Bytes forwardedWireMessage;             // 替换时间戳与序号后的广播消息
    std::vector<Endpoint> targets;          // 广播目标快照，包含来源客户端
    std::vector<SendOutcome> sendOutcomes;

    Bytes comparisonFingerprint;            // 稳定内容摘要
};
```

主接口：

```cpp
class IMessageForwarder {
public:
    virtual ~IMessageForwarder() = default;
    virtual ForwardOutput forward(const ForwardInput& input) = 0;
};
```

协作接口：

```cpp
class IForwardClock {
public:
    virtual ~IForwardClock() = default;
    virtual std::uint64_t nowUs() const = 0;
};

class ISequenceAllocator {
public:
    virtual ~ISequenceAllocator() = default;
    virtual std::uint64_t next() = 0;
    virtual std::uint64_t current() const = 0;
};

class ILastMessageStore {
public:
    virtual ~ILastMessageStore() = default;
    virtual LastMessageRecord last() const = 0;
    virtual void replace(const LastMessageRecord& record) = 0;
};

class IBodyComparator {
public:
    virtual ~IBodyComparator() = default;
    virtual Bytes fingerprint(const Message& message) const = 0;
    virtual CompareResult compare(const Bytes& candidateFingerprint,
                                  std::uint32_t candidateSource,
                                  const LastMessageRecord& last) const = 0;
};

class IMessageNormalizer {
public:
    virtual ~IMessageNormalizer() = default;
    virtual Result<Bytes> normalize(const Message& message,
                                    std::uint64_t serverSeq,
                                    std::uint64_t serverReceiveUs) const = 0;
};

class IForwardTargetProvider {
public:
    virtual ~IForwardTargetProvider() = default;
    virtual std::vector<Endpoint> snapshot() const = 0;
};

class IBroadcaster {
public:
    virtual ~IBroadcaster() = default;
    virtual std::vector<SendOutcome> broadcast(const std::vector<Endpoint>& targets,
                                               const Bytes& wireMessage) = 0;
};
```

### 5.6.2 字段含义

| 字段 | 来源 | 含义 |
|---|---|---|
| `sourceClientId` | 客户端消息 | 来源客户端 ID |
| `sourceEndpoint` | 传输层 | 来源网络端点，用于发送回执和拒绝结果 |
| `ingressUs` | 接收线程 | 原始到达时间，仅作审计，不直接广播 |
| `clientWireMessage` | 客户端 | 原始线格式消息，保留用于审计 |
| `decodedMessage` | 解析层 | 已解码的逻辑消息 |
| `serverReceiveUs` | 服务端时钟 | 规范化后的服务端接收时间戳 |
| `serverSeq` | 序号分配器 | 服务端全局单调递增接收序号 |
| `forwardedWireMessage` | 规范化输出 | 广播给全部客户端的消息 |
| `targets` | 客户端登记表 | 广播时刻的客户端快照，包含来源客户端 |
| `sendOutcomes` | 广播器 | 每个目标的发送结果 |
| `comparisonFingerprint` | 比较器 | 稳定消息体摘要 |

### 5.6.3 时间戳与序号转换规则

客户端携带的时间戳和序号不作为广播依据。

时间戳规则：

```text
serverReceiveUs = max(ingressUs, lastPublishedReceiveUs)
```

- `lastPublishedReceiveUs` 为上一条已接受消息的 `serverReceiveUs`；
- 该规则保证广播时间戳非递减；
- 客户端原始时间戳仅保留在审计记录中。

序号规则：

```text
serverSeq = allocator.next()
```

- `serverSeq` 对所有客户端统一分配；
- 只有校验通过且非重复的消息才分配序号；
- 被拒绝、抑制或延迟的消息不消耗序号；
- `serverSeq` 是广播顺序的唯一权威依据；
- 时间戳相同时，仍由 `serverSeq` 决定顺序。

替换字段后，必须重算被覆盖字段影响的 CRC 和完整性校验。

### 5.6.4 最后消息体副本比较逻辑

`LastMessageStore` 保存最后一条已接受并进入广播序列的消息：

| 字段 | 含义 |
|---|---|
| `serverSeq` | 该消息的服务器接收序号 |
| `serverReceiveUs` | 服务器接收时间戳 |
| `sourceClientId` | 来源客户端 |
| `comparisonFingerprint` | 稳定内容摘要 |
| `normalizedBody` | 替换后的消息体副本 |

比较指纹排除易变字段：

- 客户端序号与服务端序号；
- 客户端时间戳与服务端时间戳；
- CRC 与完整性校验字段；
- 目标端点、跳数、路由快照等本地字段。

比较指纹覆盖：

- `sourceClientId`；
- 消息类型；
- QoS、优先级、目的方过滤 ID；
- 会话 ID / 消息 ID；
- 业务载荷与业务元数据。

判定规则：

| 场景 | 判定 | 处理 |
|---|---|---|
| 最后副本为空 | 正常 | 接受 |
| 来源相同，指纹相同 | 重复消息 | 抑制，不分配序号，不广播 |
| 来源不同，指纹相同 | 异常消息 | 拒绝并记录可疑来源 |
| 来源相同，指纹不同 | 新消息 | 接受 |
| 新序号不等于最后序号 + 1 | 内部顺序异常 | 拒绝并记录 |

### 5.6.5 并发接收与顺序保证

序号在“接受临界区”内分配，临界区覆盖：

1. 重复与异常比较；
2. 接受判定；
3. `serverSeq` 分配；
4. `serverReceiveUs` 规范化；
5. 更新最后消息体副本；
6. 按序写入广播队列。

保证：

- 每条已接受消息获得唯一序号；
- 已接受消息序号连续，无空洞；
- 最后消息体副本与广播队列一致；
- 并发接收不会造成重复比较或重复更新；
- 广播队列按 `serverSeq` 单调递增消费；
- 不允许较高序号消息先于较低序号消息进入网络。

并发下“先后顺序”以服务端接受临界区顺序为准，而不是线程调度顺序或微秒级到达时间差。

### 5.6.6 来源客户端回执语义

广播目标包含来源客户端，不排除发送者。

来源客户端收到服务端转发回来的自身消息时，应视为：

1. 服务端已接受该消息；
2. 服务端已分配 `serverSeq`；
3. 服务端已记录 `serverReceiveUs`；
4. 该消息已进入广播序列。

来源客户端处理规则：

- 用回执中的 `serverSeq` 更新本地最后确认序号；
- 将回执作为发送完成凭据；
- 不得将回执再次提交服务端；
- 不得触发二次转发，避免回执环回。

来源客户端与其他客户端收到的是同一份规范化广播消息。

### 5.6.7 异常消息处理策略

| 异常类型 | 判定条件 | 分配序号 | 广播 | 处理结果 |
|---|---|---:|---:|---|
| 消息过短或解析失败 | 无法解码 | 否 | 否 | `RejectedInvalid` |
| 校验失败 | CRC 或完整性校验错误 | 否 | 否 | `RejectedInvalid` |
| 必填字段缺失 | 来源、类型、载荷非法 | 否 | 否 | `RejectedInvalid` |
| 消息超限 | 超过服务端长度上限 | 否 | 否 | `RejectedInvalid` |
| 未登记客户端 | 来源 ID 不在客户端表 | 否 | 否 | `RejectedInvalid` |
| 重复消息 | 来源相同且指纹相同 | 否 | 否 | `SuppressedDuplicate` |
| 异源同内容 | 不同来源但指纹相同 | 否 | 否 | `RejectedAnomaly` |
| 序号不连续 | 内部序号分配异常 | 否 | 否 | `RejectedAnomaly` |
| 时间戳回退 | 接收时间早于最后消息 | 否，先修正后接受 | 是 | 记录 `TimestampRegression` |
| 广播队列满 | 服务端过载 | 否 | 否 | `Deferred` |
| 部分目标失败 | 某些客户端不可达 | 是 | 部分成功 | `ForwardedPartial` |
| 内部失败 | 编码、存储或队列异常 | 否 | 否 | `Failed` |

异常消息不更新最后消息体副本，不进入广播序列。

若其他客户端发送成功但来源客户端回执发送失败：

- 消息仍视为已进入广播序列；
- `serverSeq` 不回滚；
- 状态记为 `ForwardedPartial`；
- `sendOutcomes` 标明来源客户端回执失败；
- 来源客户端通过显式错误结果或重传机制获知服务端已接受。

## 5.7 短消息优先权竞争扩展

短消息竞争格局用于客户端在发送实际业务数据前，通过**无数据载荷的控制短消息**竞争发送权。服务端统一裁决并发放一次性发送令牌，避免多客户端无协调并发导致密度超限。

该机制属于 `PriorityCompetition` 扩展模块类，依赖 Core 的消息模型、CRC 与结果类型，不改变基础协议语义。

### 5.7.1 优先权定义与等级

优先权不是客户端自报生效的状态，而是服务端授予的一次性发送许可，包含：

- 唯一发送令牌 `tokenId`；
- 有效发送窗口 `[windowStartUs, windowEndUs]`；
- 实际授予等级 `grantedLevel`；
- 允许发送的数据量上限。

等级划分：

| 等级 | 名称 | 划分依据 | 典型场景 |
|---|---|---|---|
| L0 | BestEffort | 允许长时间延迟，无发送保证 | 普通日志、后台同步 |
| L1 | Normal | 默认业务，允许适度延迟 | 常规业务消息 |
| L2 | High | 较低延迟容忍 | 控制指令、状态更新 |
| L3 | Critical | 最高优先级 | 告警、紧急控制 |

规则：

1. 客户端在竞争消息中声明 `desiredLevel`，范围 `0~3`。
2. 服务端可根据负载、配额、公平性和等待时长对等级降级或升级。
3. 实际生效等级以服务端 `grantedLevel` 为准。

### 5.7.2 竞争短消息格式

竞争短消息是控制消息，业务载荷区仅包含固定控制段，不包含业务数据、附件或扩展 TLV。

`PriorityBid` 固定 36 字节：

| 字段 | 类型 | 长度 | 约束与含义 |
|---|---|---:|---|
| `magic` | uint32 | 4 | 固定 `PBD1` |
| `version` | uint8 | 1 | 当前为 `1` |
| `flags` | uint8 | 1 | 必须为 `0` |
| `clientId` | uint32 | 4 | 已注册客户端 ID，非 `0` |
| `bidSeq` | uint64 | 8 | 单调递增竞争序号 |
| `desiredLevel` | uint8 | 1 | `0~3` |
| `reserved` | uint8[3] | 3 | 必须为 `0` |
| `waitHintUs` | uint64 | 8 | 客户端就绪等待提示 |
| `dataSizeHint` | uint32 | 4 | 预计发送数据长度，`0` 表示未知 |
| `crc16` | uint16 | 2 | CRC16-CCITT，覆盖前 34 字节 |

内容限制：

- 禁止夹带业务数据、附件、扩展段或未定义字段；
- 消息长度固定，多余字节或缺字节均判为非法；
- `bidSeq` 必须严格递增；
- `clientId` 必须已注册；
- CRC 失败或字节序错误直接丢弃或拒绝。

### 5.7.3 裁决结果格式

服务端通过无数据载荷控制消息单播返回裁决结果。

`PriorityResult` 固定 54 字节：

| 字段 | 类型 | 长度 | 含义 |
|---|---|---:|---|
| `magic` | uint32 | 4 | 固定 `PRST` |
| `clientId` | uint32 | 4 | 目标客户端 |
| `bidSeq` | uint64 | 8 | 对应的竞争序号 |
| `resultCode` | uint8 | 1 | `0=Grant`、`1=Defer`、`2=Deny` |
| `grantedLevel` | uint8 | 1 | 实际授予等级 |
| `reasonCode` | uint8 | 1 | 拒绝或延迟原因 |
| `reserved` | uint8 | 1 | 必须为 `0` |
| `tokenId` | uint64 | 8 | 一次性发送令牌 |
| `windowStartUs` | uint64 | 8 | 发送窗口起点 |
| `windowEndUs` | uint64 | 8 | 发送窗口终点 |
| `nextBidUs` | uint64 | 8 | 下次允许竞争时间 |
| `crc16` | uint16 | 2 | CRC16-CCITT，覆盖前 52 字节 |

### 5.7.4 最小发送间隔

客户端两次竞争短消息之间必须满足：

```text
T_bid ≥ max(T_wire_bid, G_guard, T_bid_min)
```

其中：

- `T_wire_bid`：短消息线上传输时间；
- `G_guard`：临界保护带；
- `T_bid_min`：系统配置的竞争消息最小间隔，默认建议 `10 ms`。

补充规则：

- 收到上次裁决前不得再次提交同一批数据的 Bid；
- 服务端对同一客户端接收间隔小于 `T_bid_min` 的 Bid 判为洪泛；
- 连续违规可触发降级或临时禁竞。

### 5.7.5 服务端裁决判定依据

服务端在裁决窗口内收集 Bid，按以下顺序处理：

1. **合法性检查**：注册状态、格式、CRC、保留字段、最小间隔、`bidSeq` 单调性。
2. **权重计算**：

```text
Score = LevelWeight(desiredLevel)
      + WaitFactor(waitHintUs)
      + FairnessDeficit(clientId)
      - LoadPenalty(dataSizeHint)
```

3. **容量约束**：由全局密度、公平份额、突发信用和每窗口最大授予数决定。
4. **排序冲突处理**：按 `Score` 降序；相同则依次比较实际等待时长、公平欠款、`clientId`。

裁决输出：

| 结果 | 含义 | 输出内容 |
|---|---|---|
| `GRANT` | 获得发送权 | 令牌、授予等级、发送窗口、数据量上限 |
| `DEFER` | 有效但未获权 | 进入等待队列，返回最早重试时间 |
| `DENY` | 拒绝 | 返回拒绝原因和最早重试时间 |

### 5.7.6 竞争流程与冲突处理

流程：

1. 客户端有数据待发，随机退避后提交 Bid。
2. 服务端收集并校验 Bid。
3. 服务端计算权重、排序并分配发送权。
4. 服务端向客户端返回 `PriorityResult`。
5. 客户端收到 `GRANT` 后在窗口内发送数据并携带令牌。
6. 服务端校验令牌、窗口、等级和数据量，成功后消费令牌。

冲突处理：

| 场景 | 处理规则 |
|---|---|
| 多客户端同等级、同等待 | 按公平欠款降序、`clientId` 升序决胜 |
| 同一客户端重复 Bid | 同一 `bidSeq` 或同窗口多个 Bid 只取首个有效 |
| 高等级持续抢占 | 设置低等级等待上限，超时后升级权重防饥饿 |
| 客户端动态加入/离开 | 注册后才有资格；离开时撤销未用令牌和排队 Bid |
| 时钟偏差 | `waitHintUs` 仅作提示，服务端以本地接收时间为准 |
| 令牌过期 | 窗口结束未使用则作废，增加公平欠款 |
| Bid 洪泛 | 间隔违规丢弃，连续违规降级或禁竞 |

### 5.7.7 实现映射

| 设计项 | 实现对象 |
|---|---|
| Bid/Result 编解码 | `PriorityProtocolCodec` |
| Bid/Result 控制段 | `PriorityBid`、`PriorityResult` |
| 服务端裁决 | `PriorityArbiter` |
| 客户端竞争控制 | `PriorityClient` |
| 竞争消息类型 | `MessageType::PriorityBid`、`MessageType::PriorityResult` |
| 授权数据令牌 | `Meta` 段中的 8 字节 `tokenId` |
| 授权数据标志 | `FlagPriorityGrant` |
| UI 测试入口 | `Priority Competition` 测试区 |

## 5.8 多客户端高密消息最小间隔约束方案

该方案用于约束多个客户端并发发送时的全局发送密度，确保任意相邻两次发送之间满足最小间隔要求，并在突发、客户端动态变化、临界间隔和超限场景下保持可控行为。

该方案属于 `FlowControl` 扩展模块类，由 `IntervalScheduler` 实现，不改变基础消息格式。

### 5.8.1 场景定义与约束

并发场景定义：

- 服务端同时接受 N 个客户端的发送请求；
- 每个客户端可连续提交多条消息；
- 每条消息具有线长 `wireBytes`、优先级 `priority`、QoS、截止时间和投递类别；
- 所有客户端共享同一发送通道和全局速率上限；
- 客户端可以动态加入或离开。

系统约束：

| 约束 | 含义 |
|---|---|
| `maxBytesPerSec` | 全局最大字节速率 |
| `maxMessagesPerSec` | 全局最大消息速率 |
| `longWindowUs` | 长窗口，用于平均速率判定 |
| `shortWindowUs` | 短窗口，用于突发判定 |
| `burstBytes` / `burstMessages` | 突发信用 |
| `guardUs` | 临界保护带 |
| `criticalToleranceUs` | 临界值容差 |
| `maxQueueItems` / `maxQueueBytes` | 队列容量上限 |
| 每客户端公平份额 | `maxBytesPerSec / activeClients` |

### 5.8.2 传输密度与最小间隔关系

相邻两次发送的最小间隔由线上传输时间和保护带共同决定：

```text
Δmin(i,i+1) = max(Twire(prev), Twire(next), 1/Rmax, Gguard)
```

其中：

- `Twire(prev)`：前一条消息的线上传输时间；
- `Twire(next)`：下一条消息的线上传输时间；
- `1/Rmax`：系统允许的最大消息速率对应的间隔；
- `Gguard`：临界保护带。

线上传输时间按消息线长计算：

```text
Twire = wireBytes × 8 / bitRate
```

以 1KB 业务负荷为例，实际线上长度约 `1210B`。在 1GbE 下理论传输时间约 `9.68µs`；计入保护带后，建议 pacing 约 `12µs`。

### 5.8.3 核心问题与处理机制

需要处理的问题包括：

1. **消息排队**
   - 当前不可发送且未超截止时间时进入队列；
   - 队列按优先级、老化、公平发送次数、截止时间和入队序号排序；
   - 等待过久的消息通过老化提升有效优先级。

2. **速率限制**
   - 长窗口限制平均速率；
   - 短窗口限制突发密度；
   - 同时检查全局字节速率、全局消息速率、客户端字节速率和客户端消息速率；
   - 突发信用允许短时超过平均值，但不得突破长窗口上限。

3. **间隔调度**
   - 每次发送后计算 `nextAllowedSendUs`；
   - 新请求早于允许时间时返回 `Delay`，并给出 `notBeforeUs`；
   - 临界值附近叠加 `guardUs`，避免边界碰撞。

4. **公平调度**
   - 每客户端公平份额随活跃客户端数量变化；
   - 已服务次数较少的候选优先；
   - 高优先级不能无限抢占低优先级。

5. **超限策略**
   - 可发送：`Send`；
   - 暂时不可发送：`Delay`；
   - 队列满且可靠消息：`Reject`；
   - 队列满且 BestEffort 消息：`Drop`；
   - 无待处理消息：`NoWork`。

### 5.8.4 调度输入输出

调度输入：

| 字段 | 含义 |
|---|---|
| `sourceId` | 来源客户端 |
| `wireBytes` | 消息线长 |
| `priority` | 客户端优先级 |
| `qos` | 服务质量类别 |
| `deadlineUs` | 截止时间 |
| `delivery` | 单播/组播/广播 |
| `userData` | 透传给调用方的用户数据 |

调度输出：

| 字段 | 含义 |
|---|---|
| `action` | `Send/Delay/Reject/Drop/NoWork` |
| `reason` | 限速、间隔、队列、注册、非法请求等原因 |
| `notBeforeUs` | 最早可发送时间 |
| `minIntervalUs` | 当前计算出的最小间隔 |
| `fairShareBytesPerSec` | 当前客户端公平字节份额 |
| `userData` | 输入透传数据 |

### 5.8.5 边界情况

| 场景 | 处理规则 |
|---|---|
| 突发流量 | 短窗口 + 突发信用允许有限突发，超出则排队或拒绝 |
| 客户端数量动态变化 | 重新计算公平份额；离开客户端的排队消息和状态被清理 |
| 间隔临界值 | 剩余等待时间落入 `criticalToleranceUs` 时追加保护带 |
| 队列满 | 可靠消息 `Reject`，BestEffort 消息 `Drop` |
| 截止时间过期 | 入队前直接拒绝或丢弃，入队后清理 |
| 未注册客户端 | 拒绝，不分配发送机会 |
| 零长度消息 | 判为非法请求 |
| 时钟或窗口边界 | 窗口事件以服务端本地时间为准，过期事件及时清理 |

### 5.8.6 预期行为与验证方式

预期行为：

- 任意时刻全局发送速率不超过配置上限；
- 相邻发送间隔不小于计算出的 `minIntervalUs`；
- 公平份额随活跃客户端数量动态调整；
- 突发流量不会突破长窗口平均限制；
- 长时间等待的消息不会饥饿；
- 队列满、超时和非法请求有明确结果；
-  rejected / dropped 消息不消耗发送机会。

验证方式：

- 单元验证：消息速率间隔、负荷大小影响、排队排空、队列满、截止时间、全局字节速率、突发信用、动态客户端、临界保护；
- 指标验证：排队数、已调度数、拒绝数、丢弃数、公平份额；
- 集成验证：多客户端并发发送时服务端实际发送顺序与调度顺序一致。

### 5.8.7 实现映射

| 设计项 | 实现对象 |
|---|---|
| 调度接口 | `IIntervalScheduler` |
| 调度实现 | `IntervalScheduler` |
| 输入结构 | `ScheduleInput` |
| 输出结构 | `ScheduleDecision` |
| 配置结构 | `SchedulerConfig` |
| 快照结构 | `SchedulerSnapshot` |
| 单元测试 | `interval_scheduler_tests.cpp` |

## 5.9 基于硬件参数的客户端 GUID

该机制为客户端生成稳定的 32 字节 GUID，用于区分不同物理设备。实现属于 `HardwareIdentity` 扩展模块类，采集器与生成器均可替换，便于扩展到其他平台或接入第三方硬件信息来源。

### 5.9.1 抽象接口

```cpp
using ClientGuid = std::array<std::uint8_t, 32>;

struct HardwareIdentity {
    std::vector<std::string> cpuIds;
    std::vector<std::string> gpuIds;
    std::uint64_t memoryBytes = 0;
    std::vector<std::string> memorySerials;
    std::vector<std::string> diskSerials;
    std::vector<std::string> boardIds;
};

class IHardwareInfoCollector {
public:
    virtual ~IHardwareInfoCollector() = default;
    virtual ClientIdError collect(HardwareIdentity& identity) const = 0;
};

class IClientIdGenerator {
public:
    virtual ~IClientIdGenerator() = default;
    virtual ClientIdError generate(const HardwareIdentity& identity,
                                   ClientGuid& guid) const = 0;
};

class IClientIdProvider {
public:
    virtual ~IClientIdProvider() = default;
    virtual ClientIdResult get() const = 0;
    virtual ClientIdError refresh() = 0;
    virtual HardwareIdentity lastIdentity() const = 0;
};
```

`ClientIdProvider` 组合采集器与生成器，提供缓存读取和显式刷新，是业务层默认使用的入口。

### 5.9.2 硬件参数采集方式

Windows 平台实现 `WindowsHardwareInfoCollector`，采集规则如下：

| 参数 | 采集方式 | 稳定性说明 |
|---|---|---|
| CPU | WMI `Win32_Processor.ProcessorId` / `Name`，失败时读取注册表 `HARDWARE\DESCRIPTION\System\CentralProcessor\0` | 使用 CPU ID 优先，名称作为补充 |
| 显卡 | WMI `Win32_VideoController.DeviceID` / `Name` | 多显卡按规范化排序后参与生成 |
| 内存 | WMI `Win32_PhysicalMemory.SerialNumber` / `Capacity`，失败时用 `GlobalMemoryStatusEx` | 序列号优先，总容量作为降级信号 |
| 硬盘 | WMI `Win32_DiskDrive.SerialNumber`，失败时读取 `PhysicalDrive0` 设备描述符 | 磁盘序列号是强稳定信号 |
| 主板 | WMI `Win32_ComputerSystemProduct.UUID`、`Win32_BaseBoard.SerialNumber`，失败时读取注册表 BIOS 序列号 | 主板 UUID / 序列号优先 |

采集器只负责收集原始信号，不负责生成最终 GUID。不同平台可提供新的 `IHardwareInfoCollector` 实现替换默认采集器。

### 5.9.3 GUID 生成规则

生成流程：

1. 对每组参数执行规范化：
   - 去除首尾空白；
   - 将换行、制表符和分隔符统一为空格；
   - 折叠连续空格；
   - ASCII 字符转大写；
   - 组内排序并去重。

2. 构造版本化规范串：

```text
SC-CLIENT-ID-V1
CPU=<SHA256_HEX(cpu group)>
GPU=<SHA256_HEX(gpu group)>
MEM=<SHA256_HEX(memory bytes)>
MSERIAL=<SHA256_HEX(memory serial group)>
DISK=<SHA256_HEX(disk serial group)>
BOARD=<SHA256_HEX(board id group)>
```

3. 最终 GUID：

```text
ClientGuid = SHA256(canonicalString)
```

输出为 32 字节二进制数组；`guidToHex()` 可转换为 64 字符小写十六进制字符串，仅用于显示和日志。

稳定性约束：

- 同一台设备、同一组稳定硬件信号，生成结果一致；
- 参数顺序变化不影响结果；
- 大小写和空白差异不影响结果；
- 版本前缀 `SC-CLIENT-ID-V1` 用于未来算法升级时避免旧结果混淆；
- 至少需要两个有效信号组，否则返回 `InsufficientEntropy`。

### 5.9.4 异常与降级策略

| 异常 | 处理策略 |
|---|---|
| 单项硬件采集失败 | 跳过该项，继续采集其他项 |
| 全部采集失败 | 返回 `CollectionFailed` |
| 少于两个有效信号组 | 返回 `InsufficientEntropy` |
| 非 Windows 平台未注册采集器 | 返回 `UnsupportedPlatform` |
| 哈希计算失败 | 返回 `HashFailed` |
| 采集器或生成器为空 | 返回 `InvalidArgument` |
| 缓存读取失败 | 不返回旧 GUID，返回错误；显式 `refresh()` 后可重试 |

默认 `createDefaultClientIdProvider()` 在 Windows 上使用 `WindowsHardwareInfoCollector` 与 `StableClientIdGenerator`；其他平台返回 `UnsupportedHardwareInfoCollector`，由上层注入平台实现。

### 5.9.5 实现映射

| 设计项 | 实现对象 |
|---|---|
| GUID 类型 | `ClientGuid`（`std::array<std::uint8_t, 32>`） |
| 客户端 ID 接口 | `IClientIdProvider` |
| 采集接口 | `IHardwareInfoCollector` |
| 生成接口 | `IClientIdGenerator` |
| Windows 采集实现 | `WindowsHardwareInfoCollector` |
| 稳定生成实现 | `StableClientIdGenerator` |
| 缓存与刷新 | `ClientIdProvider` |
| 默认工厂 | `createDefaultClientIdProvider()` |
| 单元测试 | `client_id_tests.cpp` |

## 5.10 协议栈代码实现状态

本版本将开发文档中规划的主要协议组件补齐为可编译、可测试、可接入的代码，并接入 `LocalServer` / `LocalClient`。实现状态如下：

| 分层 | 组件 | 状态 | 代码接入点 |
|---|---|---|---|
| Core | `ProtocolCodec`、`Crc32C`、`BodyGuardValidator`、`BusinessPayloadCodec`、分片重组 | 完成 | `SharePanelCore` |
| Core | `AckNackEngine` | 完成 | `LocalServer` / `LocalClient` 的 ACK、NACK、去重与 `retransmitDue()` |
| Core | `SessionRegistry`、`GroupRegistry`、`RouteTable`、`MessageRouter` | 完成 | `LocalServer` 的会话注册、组管理、目标解析和转发 |
| Core | `CloudEnvelope` | 完成 | 云端消息编解码，头部与整体 CRC32C、版本和长度校验 |
| Core | `DataTransformChain`、`RleTransform`、`NullCipher` | 完成 | 云消息变换链；`NullCipher` 仅占位，不提供安全性 |
| Persistence | `FileOutboxInbox` | 完成 | 云消息 outbox/inbox，原子写入与幂等记录 |
| Transport | `TcpControlChannel` | 完成 | 4 字节大端长度帧、服务端全广播/定向单播、客户端发送 |
| Transport | `UdpDataChannel` | 完成 | 既有 UDP 数据面，保留原分片/重组与转发流程 |
| Cloud | `LoopbackCloudTransport` | 完成 | 本地闭环、主题前缀匹配和后备切换测试 |
| Cloud | `HttpCloudTransport` | 完成 | HTTP POST 发布、请求头、超时与状态码判定 |
| Cloud | `MqttCloudTransport` | 完成（QoS 0 子集） | MQTT 3.1.1 CONNECT/SUBSCRIBE/PUBLISH、PINGREQ |
| Cloud | `WebSocketCloudTransport` | 完成（基础帧子集） | WS/WSS 握手、文本订阅帧、二进制消息帧、PING/PONG |
| Cloud | `TransportSelector` | 完成 | 主/备传输自动回退 |
| Identity | 硬件 GUID 与协议 ID 映射 | 完成 | `deriveProtocolClientId()` 将 32 字节 GUID 稳定映射为 32 位 `clientId` |
| Test | 单元测试 | 完成 | `reliability_tests.cpp`、`routing_tests.cpp`、`persistence_tests.cpp`、`network_protocol_tests.cpp` |

当前工程边界：

1. ACK/NACK 的重传由 `retransmitDue(nowUs)` 显式驱动，尚未绑定后台定时器线程；上层应用按调度周期调用即可。
2. `TcpControlChannel` 的 socket 保持在所属线程，尚未实现真正的 TCP 多线程池或 I/O shard。
3. MQTT 支持 QoS 0 与 QoS 1；QoS 2、持久化会话和共享订阅不在本版本范围。
4. WebSocket 实现处理基础未分片帧；扩展帧、分片消息和业务鉴权由上层协议补充。
5. `FileOutboxInbox` 是文件型 journal 实现；SQLite/PAL 适配接口仍可由平台层注入替换。

## 5.11 MinGW 编译器支持

本项目除 MSVC 外，使用 MinGW 作为独立构建工具链。MinGW 构建与 MSVC 构建使用不同构建目录，禁止混用对象文件和 Qt 库。

### 5.11.1 工具链基线

| 项目 | 值 |
|---|---|
| 编译器 | MinGW-W64 x86_64-posix-seh GCC 13.1.0 |
| 编译器路径 | `C:/Qt/Tools/mingw1310_64/bin` |
| Qt 基线 | Qt 6.12.0 `mingw_64` |
| CMake Generator | `MinGW Makefiles` |
| 构建类型 | `Release`（单配置生成器） |
| 独立构建目录 | `build-mingw` |

### 5.11.2 构建命令

```powershell
$env:PATH = 'C:\Qt\Tools\mingw1310_64\bin;C:\Qt\6.12.0\mingw_64\bin;' + $env:PATH

cmake -S d:/CodeBudd/SHarePanel -B d:/CodeBudd/SHarePanel/build-mingw `
  -G 'MinGW Makefiles' `
  -DCMAKE_BUILD_TYPE=Release `
  -DCMAKE_CXX_COMPILER='C:/Qt/Tools/mingw1310_64/bin/g++.exe' `
  -DCMAKE_PREFIX_PATH='C:/Qt/6.12.0/mingw_64' `
  -DQt6_DIR='C:/Qt/6.12.0/mingw_64/lib/cmake/Qt6'

cmake --build d:/CodeBudd/SHarePanel/build-mingw --parallel 4

$env:PATH = 'C:\Qt\Tools\mingw1310_64\bin;C:\Qt\6.12.0\mingw_64\bin;' + $env:PATH
ctest --test-dir d:/CodeBudd/SHarePanel/build-mingw --output-on-failure
```

说明：`MinGW Makefiles` 是单配置生成器，不传 `--config Release`。运行测试前必须将 Qt MinGW `bin` 加入 `PATH`。

### 5.11.3 MinGW 兼容修复

| 问题 | 修复 |
|---|---|
| 缺少 `SharePanel/Core/MetricsCollector.h`，MSVC 旧对象掩盖了该问题 | 补齐专用头文件并在实现和 `LocalServer` / `LocalClient` 中统一引用 |
| `std::filesystem::remove(path, std::error_code{})` 在 libstdc++ 下不能绑定临时 `error_code` | 改为具名 `std::error_code` 后再调用 |
| MinGW `wbemcli.h` 已定义 `CLSID_WbemLocator` / `IID_IWbemLocator` | 仅在 MSVC 下显式 `DEFINE_GUID`，避免 MinGW 重复定义 |

### 5.11.4 验证结论

- MinGW 13.1.0 + Qt 6.12.0 `mingw_64` 配置成功。
- `SharePanelCore`、`SharePanelNet`、`SharePanelTestUI`、`SharePanelLoadProbe`、`SharePanelLoadProbeMT` 和测试程序全部编译链接成功。
- `ctest` 结果为 `100% tests passed, 0 tests failed`。
- 编译过程中存在非阻断警告：WMI `BSTR` 字符串常量转换和测试代码中的拷贝告警，不影响构建与测试通过。

---

## 5.12 数据负荷与编解码器

本节落实 `FR-073`。`sc::load` 系列定义数据负荷（Load）的字段级结构与编解码抽象：把负荷内容与网络帧、业务载荷外层 TLV、文件块编码分离，通过抽象接口和注册表让二次集成者定义自己的负荷格式，以涵盖更多协议内容。

### 5.12.1 设计目标与定位

1. 负荷编解码器只处理数据负荷：把 `LoadBlock` 中的字段编码为线字节，或把线字节还原为 `LoadBlock`；不处理 UDP/TCP 帧、网络头、分片、ACK/NACK 或云信封。
2. 通过 `ILoadDataEncoder` / `ILoadDataDecoder` / `ILoadDataCodec` 隔离接口与实现，调用方只依赖抽象接口，便于替换和 mock。
3. 通过 `ILoadCodecRegistry` 按 `protocolId` 与 `name` 注册、查找编解码器，同一进程内可并存多种负荷协议。
4. 通过 `ILoadSchemaRegistry` 对 `schemaId` 对应的字段定义做可选校验，保证字段类型、范围和必选性符合约定。
5. 错误通过 `CodecResult<T>` 与 `Diagnostic` 返回，不依赖异常。

| 层次 | 组件 | 职责 |
|---|---|---|
| 网络帧层 | `IProtocolCodec`、UDP/TCP 传输 | 消息头、CRC、目的方、云信封，不解释负荷字段 |
| 业务载荷外层 | `IBusinessPayloadCodec`、`BusinessPayload`（5.1.2） | 固定头 + TLV 段、LZ4/Zstd 压缩、附件引用；加密为协议预留 |
| 文件块层 | `FileBlockCodec`（10.31.1.1） | 文件传输消息头、块描述与块载荷校验 |
| 数据负荷字段层 | `sc::load` 系列（本节） | 定长槽位内的字段级编解码、schema 校验与编解码器选择 |

### 5.12.2 数据负荷结构

结构定义位于 `include/SharePanel/Load/LoadCodec.h`，实现位于 `src/load/LoadCodec.cpp`。

#### 5.12.2.1 Profile 与容量常量

| 常量 | 值 | 说明 |
|---|---:|---|
| `kLoadMagic` | `0x444C`（`"LD"`） | 块头魔数 |
| `kLoadVersion` | `1` | 负荷格式版本 |
| `kBlockHeaderSize` | `40` | 块头字节数 |
| `kSlotHeaderSize` | `6` | 单槽位头字节数 |
| `kLogicalBytes` | `1024` | 全部槽位区总字节数 |
| `kBlockCrcSize` | `4` | CRC32C 字节数 |
| `kWireBytes` | `1068` | `40 + 1024 + 4`，含 CRC 的线长度；不含 CRC 时为 `1064` |

`LoadProfile` 有三种规格，槽位数 × 单槽大小恒为 `kLogicalBytes`：

| Profile | 编码值 | `slotCount` | `slotSize` | `maxFieldValueBytes` | `maxUserBytes` |
|---|---:|---:|---:|---:|---:|
| `K1_32` | `0` | 32 | 32 | 26 | 832 |
| `K1_16` | `1` | 16 | 64 | 58 | 928 |
| `K1_8` | `2` | 8 | 128 | 122 | 976 |

`ProfileInfo` 描述规格容量，由 `LoadDataCodec::profileInfo()` 返回：

| 字段 | 类型 | 说明 |
|---|---|---|
| `profile` | `LoadProfile` | 规格枚举 |
| `slotCount` | `uint16` | 可用槽位数，也是最大字段数 |
| `slotSize` | `uint16` | 单槽位字节数 |
| `slotHeaderSize` | `uint16` | 固定为 `kSlotHeaderSize` |
| `maxFieldValueBytes` | `uint16` | 单字段值上限，等于 `slotSize - slotHeaderSize` |
| `maxUserBytes` | `uint32` | 用户字段值总上限，等于 `slotCount * maxFieldValueBytes` |
| `wireBytes` | `uint32` | 固定为 `kWireBytes` |

#### 5.12.2.2 核心结构与字段

`LoadBlock` 是一个待编码的数据负荷：

| 字段 | 类型 | 说明 |
|---|---|---|
| `profile` | `LoadProfile` | 编码所用规格 |
| `sequence` | `uint64` | 负荷序号 |
| `timestampUs` | `uint64` | 微秒时间戳 |
| `sourceId` / `targetId` | `uint32` | 来源与目标 ID |
| `schemaId` | `uint32` | `0` 表示不做 schema 校验 |
| `flags` | `uint16` | `LoadBlockFlag` 位组合 |
| `fields` | `vector<LoadField>` | 字段列表，数量不得超过 `slotCount` |

`LoadField` 描述单个字段：

| 字段 | 类型 | 说明 |
|---|---|---|
| `id` | `uint16` | 字段 ID，`0` 保留，块内不得重复 |
| `type` | `LoadFieldType` | 字段类型 |
| `flags` | `uint8` | `LoadFieldFlag` 位组合 |
| `value` | `Bytes` | 字段值字节 |

`LoadFieldType` 包括 `U8`、`U16`、`U32`、`U64`、`I8`、`I16`、`I32`、`I64`、`F32`、`F64`、`TimestampUs`、`Uuid`、`Bytes`、`Utf8`、`Custom`。定长类型按 1/2/4/8/16 字节校验值长度，`Bytes` / `Utf8` / `Custom` 为变长，所有类型的 `value.size()` 均不得超过 `maxFieldValueBytes`。

`LoadFieldFlag` 包括 `FieldCritical`、`FieldCompressed`、`FieldReference`、`FieldSigned`、`FieldInline`；`LoadBlockFlag` 包括 `BlockHasCrc` 与 `BlockSchemaChecked`，分别标识 CRC 是否存在与是否已按 schema 校验。

`LoadSchema` 由 `schemaId`、`name`、`fields` 组成；每个 `FieldDefinition` 含 `id`、`name`、`type`、`critical`、`minValue`、`maxValue`、`maxBytes`，用于 `ILoadSchemaRegistry::validate()`。`CapacityUsage` 返回 `usedSlots`、`usedValueBytes`、`usedSlotBytes` 与 `utilization`，供调用方观察容量使用情况。

`LoadFieldType`、`LoadFieldFlag`、`LoadBlockFlag` 的完整枚举值以 `include/SharePanel/Load/LoadCodec.h` 为准。

#### 5.12.2.3 线格式与校验

```text
[BlockHeader 40B][slot 0][slot 1]...[slot fieldCount-1][CRC32C 4B，可选]

单个 slot（固定 slotSize 字节，由编码器内部按 Profile 组织）：
[fieldId 2B][type 1B][flags 1B][valueLength 2B][value（其余字节补零）]
```

`BlockHeader` 为 40 字节小端序，主要字段按偏移排列：

| 偏移 | 类型 | 字段 |
|---:|---|---|
| 0 | `uint16` | `magic`（`kLoadMagic`） |
| 2 | `uint8` | `version`（`kLoadVersion`） |
| 3 | `uint8` | `profile` 编码值 |
| 4 | `uint16` | `flags`（`LoadBlockFlag`） |
| 8 | `uint64` | `sequence` |
| 16 | `uint64` | `timestampUs` |
| 24 | `uint32` | `sourceId` |
| 28 | `uint32` | `targetId` |
| 32 | `uint32` | `schemaId` |
| 36 | `uint16` | `fieldCount` |
| 38 | `uint16` | 保留（当前为 0） |

解码时先校验魔数、版本、profile 与长度，再按 `fieldCount` 与 `ProfileInfo` 解析槽位；`BlockHasCrc` 置位时 CRC32C 覆盖前 `1064` 字节，多余字节按 `TrailingBytes` 拒绝。是否追加 CRC、是否按 schema 校验分别由 `EncodeRequest::appendCrc` / `validateBySchema` 与 `DecodeRequest::verifyCrc` / `validateBySchema` 控制。

### 5.12.3 编解码器抽象接口

```cpp
namespace sc::load {

class ILoadSchemaRegistry {
public:
    virtual ~ILoadSchemaRegistry() = default;

    virtual CodecStatus registerSchema(const LoadSchema& schema) = 0;
    virtual bool hasSchema(std::uint32_t schemaId) const = 0;
    virtual CodecStatus validate(std::uint32_t schemaId,
                                 const LoadBlock& block) const = 0;
};

class ILoadDataEncoder {
public:
    virtual ~ILoadDataEncoder() = default;

    virtual CodecResult<EncodeOutput> encode(const EncodeRequest& request) const = 0;
    virtual ProfileInfo profileInfo(LoadProfile profile) const = 0;
};

class ILoadDataDecoder {
public:
    virtual ~ILoadDataDecoder() = default;
    virtual CodecResult<DecodeOutput> decode(const DecodeRequest& request) const = 0;
};

class ILoadDataCodec : public ILoadDataEncoder, public ILoadDataDecoder {};

} // namespace sc::load
```

错误模型：`CodecResult<T>` 含 `status`、`value`、`diagnostic` 与 `ok()`；`Diagnostic` 含 `status`、`message`、`offset`、`fieldId`，可定位到具体字段。`CodecStatus` 共 15 种：`Ok`、`InvalidArgument`、`UnsupportedProfile`、`FieldCountOverflow`、`FieldTooLarge`、`DuplicateFieldId`、`InvalidFieldType`、`ValueOutOfRange`、`SchemaMismatch`、`CrcMismatch`、`TruncatedInput`、`TrailingBytes`、`VersionUnsupported`、`UnknownField`、`InternalError`，可用 `codecStatusName()` 转为名称。

请求与输出结构：

| 结构 | 字段 | 说明 |
|---|---|---|
| `EncodeRequest` | `block` / `appendCrc` / `validateBySchema` | 待编码负荷、是否追加 CRC、是否按 schema 校验 |
| `EncodeOutput` | `encoded` / `profile` / `profileInfo` / `usage` | 线字节、规格、容量信息与 `CapacityUsage` 使用情况 |
| `DecodeRequest` | `data` / `verifyCrc` / `validateBySchema` / `expectedProfile` / `checkExpectedProfile` | 输入字节与校验开关、期望规格 |
| `DecodeOutput` | `block` / `profileInfo` / `usage` | 还原的负荷与容量信息 |
| `CapacityUsage` | `usedSlots` / `usedValueBytes` / `usedSlotBytes` / `utilization` | 槽位、字节与利用率统计 |

默认实现为 `LoadDataCodec final`，构造时可按 `shared_ptr<ILoadSchemaRegistry>` 注入 schema 注册表，也提供 `setSchemaRegistry()`；静态辅助方法 `isValidProfile()`、`profileCode()`、`profileFromCode()` 处理规格枚举与线格式编码值的转换。`LoadSchemaRegistry final` 以 `std::map<uint32_t, LoadSchema>` 实现 `ILoadSchemaRegistry` 的注册、存在性查询与校验；`LoadSchema` 由 `schemaId`、`name`、`fields`（`FieldDefinition`）组成。

### 5.12.4 编解码器注册与选择

注册表接口定义在 `include/SharePanel/Load/LoadCodecRegistry.h`，实现位于 `src/load/LoadCodecRegistry.cpp`：

```cpp
namespace sc::load {

struct LoadCodecInfo {
    std::uint16_t protocolId;
    std::string name;
};

class ILoadCodecRegistry {
public:
    virtual ~ILoadCodecRegistry() = default;
    virtual CodecStatus registerCodec(std::uint16_t protocolId,
                                      const std::string& name,
                                      std::shared_ptr<ILoadDataCodec> codec) = 0;
    virtual std::shared_ptr<ILoadDataCodec> findCodec(std::uint16_t protocolId) const = 0;
    virtual std::shared_ptr<ILoadDataCodec> findCodec(const std::string& name) const = 0;
    virtual bool hasCodec(std::uint16_t protocolId) const = 0;
    virtual std::vector<LoadCodecInfo> listCodecs() const = 0;
};

class LoadCodecRegistry final : public ILoadCodecRegistry {
    // 内部以 std::map<uint16_t, Entry> 保存条目，并通过互斥量保证线程安全
};

} // namespace sc::load
```

| 方法 | 语义 |
|---|---|
| `registerCodec(protocolId, name, codec)` | 以 `protocolId` 与 `name` 双键登记编解码器实例，返回 `CodecStatus` 表示成功或拒绝（如重复注册） |
| `findCodec(protocolId)` / `findCodec(name)` | 按数字键或名称键查找，返回 `shared_ptr<ILoadDataCodec>` 供调用方取得已注册实例 |
| `hasCodec(protocolId)` | 判断数字键是否已注册 |
| `listCodecs()` | 列出全部已注册条目的 `LoadCodecInfo`（`protocolId` 与 `name`） |

`protocolId` 用于线协议选择，`name` 提供可读标识，两者共同构成双键；`LoadCodecRegistry` 的注册、查找与列举受互斥量保护，可在多线程场景下使用。SDK 默认注册表预注册 `protocolId = 1`、`name = "load-native-k1"` 的默认编解码器，其余协议由集成者自行注册。

### 5.12.5 SDK 暴露与扩展指南

`include/SharePanel/SDK/SharePanelSdk.h` 暴露以下别名与工厂：

| SDK 名称 | 对应类型 | 用途 |
|---|---|---|
| `LoadCodec` | `ILoadDataCodec` | 自定义负荷编解码器接口 |
| `DefaultLoadCodec` | `LoadDataCodec` | 默认实现 |
| `LoadCodecRegistry` | `ILoadCodecRegistry` | 编解码器注册表接口 |
| `DefaultLoadCodecRegistry` | `LoadCodecRegistry` | 默认注册表实现 |

| 工厂函数 | 说明 |
|---|---|
| `SharePanelSdk::makeDefaultLoadCodec()` | 构造默认 `LoadDataCodec` |
| `SharePanelSdk::makeDefaultLoadDataCodec()` | `makeDefaultLoadCodec()` 的兼容别名，同样构造默认 `LoadDataCodec` |
| `SharePanelSdk::makeDefaultLoadCodecRegistry()` | 构造默认注册表，并预注册 `protocolId=1`、`name="load-native-k1"` 的默认编解码器 |

扩展新协议类型的步骤：

1. 实现 `ILoadDataCodec` 的 `encode()`、`decode()`、`profileInfo()`；`encode()` 输出自定义负荷线字节，`decode()` 从输入字节还原 `LoadBlock`，错误一律通过 `CodecResult<T>` 返回。
2. 调用 `makeDefaultLoadCodecRegistry()`（或自行构造 `LoadCodecRegistry`）取得注册表，用唯一的 `protocolId` 与 `name` 调用 `registerCodec()`。
3. 收发两端按同一 `protocolId` 查找编解码器，再调用 `encode()` / `decode()`，并按需要使用 `LoadSchemaRegistry` 校验字段定义。

```cpp
class MyProtocolLoadCodec final : public sc::load::ILoadDataCodec {
public:
    sc::load::CodecResult<sc::load::EncodeOutput> encode(
        const sc::load::EncodeRequest& request) const override;
    sc::load::CodecResult<sc::load::DecodeOutput> decode(
        const sc::load::DecodeRequest& request) const override;
    sc::load::ProfileInfo profileInfo(sc::load::LoadProfile profile) const override;
};

auto registry = SharePanelSdk::makeDefaultLoadCodecRegistry();
auto codec = std::make_shared<MyProtocolLoadCodec>();
sc::load::CodecStatus status = registry->registerCodec(7, "my-protocol-v1", codec);
if (status == sc::load::CodecStatus::Ok) {
    auto chosen = registry->findCodec(std::uint16_t{7});   // 或 findCodec("my-protocol-v1")
    auto result = chosen->decode(request);                 // request 为 DecodeRequest
}
```

示例中 `protocolId = 7` 仅用于示意，集成者应为自己的协议分配不与默认 `1` 及其他协议冲突的编号。

### 5.12.6 验证结果

1. `tests/test_core/load_codec_tests.cpp` 的 `testProfileInfo()` 验证三种 Profile 的槽位、单字段上限与用户字节上限。
2. `testAllProfilesRoundTrip()` 验证 `K1_32`、`K1_16`、`K1_8` 三种规格的编码后解码往返。
3. `testFieldTypes()` 验证各字段类型的编解码与取值。
4. `testDuplicatesAndLimits()` 验证重复字段 ID、字段过多、字段值过大等限制与拒绝。
5. `testCorruptionDetection()` 验证魔数、版本、截断、尾部多余字节与 CRC 损坏的检测。
6. `testSchemaRegistry()` 验证 `LoadSchemaRegistry` 的注册、`hasSchema()` 与按 schema 校验。
7. 新增注册工厂测试覆盖编解码器注册、重复注册拒绝、按 `protocolId` 与 `name` 查找、取出后编解码往返，以及 SDK 默认工厂（含预注册 `protocolId=1` / `"load-native-k1"`）。

---

# 6. 分层、多接口设计与主要接口对象规划

## 6.1 设计原则

1. 上层依赖下层接口，不依赖具体实现。
2. Core 不依赖平台、UI、网络库具体实现。
3. 一个对象只暴露必要能力，避免巨型接口。
4. 平台差异通过 PAL 注入。
5. 所有关键接口都可 mock。
6. 对象生命周期由组合根统一管理。

## 6.2 接口对象总览

| 层 | 接口对象 | 实现 | 职责 |
|---|---|---|---|
| Core | `IProtocolCodec` | `ProtocolCodec` | 编解码、CRC |
| Core | `IBodyGuardValidator` | `BodyGuardValidator` | 校验消息体固定字节 |
| Core | `IBusinessPayloadCodec` | `BusinessPayloadCodec` | 业务载荷 TLV 编解码 |
| Core | `IFragmenter` | `MessageFragmenter` | 分片 |
| Core | `IReassembler` | `MessageReassembler` | 重组 |
| Core | `IMessageForwarder` | `MessageForwarder` | 全量广播、来源回执、时间戳与序号规范化、异常判定 |
| Core | `ILastMessageStore` | `LastMessageStore` | 最后消息体副本与稳定指纹 |
| Core | `ISequenceAllocator` | `SequenceAllocator` | 服务端接收序号 |
| Core | `IBodyComparator` | `BodyComparator` | 重复与异常比较 |
| Core | `IRouteTable` | `RouteTable` | 路由快照 |
| Core | `IMessageRouter` | `MessageRouter` | 分发 |
| Core | `ISessionRegistry` | `SessionRegistry` | 会话管理 |
| Core | `IGroupRegistry` | `GroupRegistry` | 组管理 |
| Core | `IAckNackEngine` | `AckNackEngine` | 重传 |
| Core | `IFlowController` | `FlowController` | 流控 |
| Core | `ISyncJournal` | `SqliteSyncJournal` | 持久化 |
| Core | `IMetricsCollector` | `MetricsCollector` | 指标 |
| Core | `ILoadDataCodec` | `LoadDataCodec` | 数据负荷字段级编解码（组合编码与解码） |
| Core | `ILoadCodecRegistry` | `LoadCodecRegistry` | 按 `protocolId` / `name` 注册、查找与列举负荷编解码器 |
| Core | `ILoadSchemaRegistry` | `LoadSchemaRegistry` | 负荷 schema 注册、存在性查询与字段校验 |
| Extension | `IIntervalScheduler` | `IntervalScheduler` | 最小间隔、排队、限速、公平调度 |
| Extension | `IPriorityProtocolCodec` | `PriorityProtocolCodec` | 竞争短消息与裁决结果编解码 |
| Extension | `IPriorityArbiter` | `PriorityArbiter` | 服务端集中裁决、令牌与发送窗口 |
| Extension | `PriorityClient` | `PriorityClient` | 客户端竞争、本地间隔控制、授权管理 |
| Extension | `IHardwareInfoCollector` | `WindowsHardwareInfoCollector` | 采集 CPU/GPU/内存/硬盘/主板参数 |
| Extension | `IClientIdGenerator` | `StableClientIdGenerator` | 规范化硬件参数并生成 32 字节 GUID |
| Extension | `IClientIdProvider` | `ClientIdProvider` | GUID 缓存、读取与显式刷新 |
| Transport | `IControlChannel` | `TcpControlChannel` | TCP 控制面 |
| Transport | `IDataChannel` | `UdpDataChannel` | UDP 数据面 |
| Transport | `ICloudTransport` | MQTT/WS/HTTP Adapter | 云同步 |
| Transport | `ITransportSelector` | `TransportSelector` | 协议选择 |
| PAL | `IPlatformAdapter` | 平台 Adapter | 平台能力 |
| Application | `IServerApp` | `ServerEngine` | 服务端总控 |
| Application | `IClientApp` | `ClientEngine` | 客户端总控 |
| Application | `IPublishUseCase` | `PublishUseCase` | 发布消息 |
| Application | `ICloudSyncUseCase` | `CloudSyncUseCase` | 云同步编排 |
| UI | `IViewModel` | 各 ViewModel | UI 状态绑定 |

## 6.3 基础接口

```cpp
namespace sc::core {

enum class ErrorCode {
    Ok,
    InvalidHeader,
    InvalidBodyGuard,
    CrcFailed,
    RateLimited,
    NotConnected,
    Timeout,
    PersistenceFailed,
    PermissionDenied,
    Unsupported,
    InternalError
};

template <typename T>
struct Result {
    ErrorCode error = ErrorCode::InternalError;
    T value{};
    bool ok() const { return error == ErrorCode::Ok; }
};

struct VoidResult {
    ErrorCode error = ErrorCode::InternalError;
    bool ok() const { return error == ErrorCode::Ok; }
};

class IEventDispatcher {
public:
    virtual ~IEventDispatcher() = default;
    virtual void post(std::function<void()> task) = 0;
};

}
```

## 6.4 Core 接口

```cpp
class IProtocolCodec {
public:
    virtual ~IProtocolCodec() = default;
    virtual Result<Bytes> encodeHeader(const MessageHeader& header) const = 0;
    virtual Result<MessageHeader> decodeHeader(const Bytes& data) const = 0;
    virtual Result<Bytes> encodeMessageBody(const MessageDestination& destination,
                                            const Bytes& wirePayload) const = 0;
    virtual Result<std::pair<MessageDestination, Bytes>> decodeMessageBody(
        const Bytes& body) const = 0;
    virtual Result<Bytes> encodeCloudEnvelope(const CloudEnvelope& envelope) const = 0;
    virtual Result<CloudEnvelope> decodeCloudEnvelope(const Bytes& data) const = 0;
    virtual quint32 crc32c(const Bytes& data) const = 0;
};

class IBodyGuardValidator {
public:
    virtual ~IBodyGuardValidator() = default;
    virtual Bytes makeGuard() const = 0;
    virtual bool validate(const MessageBodyGuard& guard) const = 0;
};

class IDestinationFilter {
public:
    virtual ~IDestinationFilter() = default;
    virtual bool accepts(const MessageDestination& destination,
                         const ReceiverContext& receiver) const = 0;
};

class IBusinessPayloadCodec {
public:
    virtual ~IBusinessPayloadCodec() = default;
    virtual Result<Bytes> encode(const BusinessPayload& payload) const = 0;
    virtual Result<BusinessPayload> decode(const Bytes& wirePayload) const = 0;
    virtual Result<Bytes> encodeSections(const BusinessPayload& payload) const = 0;
    virtual Result<BusinessPayload> decodeSections(const Bytes& sectionsWire) const = 0;
};

class IFragmenter {
public:
    virtual ~IFragmenter() = default;
    virtual Result<std::vector<Message>> fragment(
        const Message& message, std::size_t maxFragmentPayload) = 0;
};

class IReassembler {
public:
    virtual ~IReassembler() = default;
    virtual Result<Message> addFragment(const Message& fragment) = 0;
    virtual void cleanupExpired(std::uint64_t nowUs) = 0;
};

class IMessageRouter {
public:
    virtual ~IMessageRouter() = default;
    virtual VoidResult route(const Message& message) = 0;
};

class IAckNackEngine {
public:
    virtual ~IAckNackEngine() = default;
    virtual void onSent(const Message& message) = 0;
    virtual void onAck(const AckPacket& ack) = 0;
    virtual void onNack(const NackPacket& nack) = 0;
    virtual std::vector<Message> retryDue(std::uint64_t nowUs) = 0;
};

class IFlowController {
public:
    virtual ~IFlowController() = default;
    virtual bool acquire(const RouteKey& key, std::size_t bytes) = 0;
    virtual void release(const RouteKey& key, std::size_t bytes) = 0;
    virtual void updateCredit(const RouteKey& key, std::uint32_t creditBytes) = 0;
    virtual bool highWaterMarkReached() const = 0;
};
```

数据负荷编解码接口（`namespace sc::load`，详见 5.12）：

```cpp
class ILoadSchemaRegistry {
public:
    virtual ~ILoadSchemaRegistry() = default;
    virtual CodecStatus registerSchema(const LoadSchema& schema) = 0;
    virtual bool hasSchema(std::uint32_t schemaId) const = 0;
    virtual CodecStatus validate(std::uint32_t schemaId,
                                 const LoadBlock& block) const = 0;
};

class ILoadDataEncoder {
public:
    virtual ~ILoadDataEncoder() = default;
    virtual CodecResult<EncodeOutput> encode(const EncodeRequest& request) const = 0;
    virtual ProfileInfo profileInfo(LoadProfile profile) const = 0;
};

class ILoadDataDecoder {
public:
    virtual ~ILoadDataDecoder() = default;
    virtual CodecResult<DecodeOutput> decode(const DecodeRequest& request) const = 0;
};

class ILoadDataCodec : public ILoadDataEncoder, public ILoadDataDecoder {};

class ILoadCodecRegistry {
public:
    virtual ~ILoadCodecRegistry() = default;
    virtual CodecStatus registerCodec(std::uint16_t protocolId,
                                      const std::string& name,
                                      std::shared_ptr<ILoadDataCodec> codec) = 0;
    virtual std::shared_ptr<ILoadDataCodec> findCodec(std::uint16_t protocolId) const = 0;
    virtual std::shared_ptr<ILoadDataCodec> findCodec(const std::string& name) const = 0;
    virtual bool hasCodec(std::uint16_t protocolId) const = 0;
    virtual std::vector<LoadCodecInfo> listCodecs() const = 0;
};
```

## 6.5 持久化接口

```cpp
class IOutbox {
public:
    virtual ~IOutbox() = default;
    virtual VoidResult enqueue(const CloudEnvelope& envelope) = 0;
    virtual VoidResult markSent(const std::string& envelopeId,
                                CloudProtocol protocol) = 0;
    virtual VoidResult markAcked(const std::string& envelopeId) = 0;
    virtual std::vector<CloudEnvelope> pending(std::size_t limit) = 0;
};

class IInbox {
public:
    virtual ~IInbox() = default;
    virtual bool contains(const std::string& envelopeId) const = 0;
    virtual VoidResult insert(const CloudEnvelope& envelope) = 0;
    virtual VoidResult markDelivered(const std::string& envelopeId) = 0;
};

class ISyncJournal : public IOutbox, public IInbox {
public:
    virtual ~ISyncJournal() = default;
};
```

## 6.6 Transport 接口

```cpp
class IControlChannel {
public:
    virtual ~IControlChannel() = default;
    virtual VoidResult connect(const Endpoint& endpoint) = 0;
    virtual VoidResult disconnect() = 0;
    virtual bool connected() const = 0;
    virtual VoidResult send(const ControlMessage& message) = 0;
};

class IDataChannel {
public:
    virtual ~IDataChannel() = default;
    virtual VoidResult sendUnicast(const Endpoint& endpoint,
                                   const Bytes& datagram) = 0;
    virtual VoidResult sendMulticast(const MulticastEndpoint& endpoint,
                                     const Bytes& datagram) = 0;
    virtual VoidResult joinMulticast(const MulticastEndpoint& endpoint) = 0;
    virtual VoidResult leaveMulticast(const MulticastEndpoint& endpoint) = 0;
};

class ICloudTransport {
public:
    virtual ~ICloudTransport() = default;
    virtual CloudProtocol protocol() const = 0;
    virtual VoidResult connect() = 0;
    virtual VoidResult disconnect() = 0;
    virtual SendResult send(const CloudEnvelope& envelope) = 0;
    virtual bool healthy() const = 0;
    virtual double latencyMs() const = 0;
};
```

## 6.7 PAL 接口

```cpp
class IPlatformAdapter {
public:
    virtual ~IPlatformAdapter() = default;
    virtual PlatformId id() const = 0;
    virtual IFileSystemProvider& fileSystem() = 0;
    virtual INetworkProvider& network() = 0;
    virtual ISecurityProvider& security() = 0;
    virtual IPermissionProvider& permissions() = 0;
    virtual ILifecycleProvider& lifecycle() = 0;
    virtual IEventDispatcher& uiDispatcher() = 0;
};
```

平台实现：

| 平台 | 实现对象 |
|---|---|
| Windows | `WindowsPlatformAdapter` |
| macOS | `MacOsPlatformAdapter` |
| Linux | `LinuxPlatformAdapter` |
| Android | `AndroidPlatformAdapter` |
| HarmonyOS | `HarmonyPlatformAdapter` |

## 6.8 Application 接口

```cpp
class IServerApp {
public:
    virtual ~IServerApp() = default;
    virtual VoidResult start(const ServerConfig& config) = 0;
    virtual VoidResult stop() = 0;
    virtual VoidResult publishUnicast(std::uint32_t targetId,
                                      Bytes payload,
                                      QosLevel qos,
                                      std::uint8_t priority) = 0;
    virtual MetricsSnapshot metrics() const = 0;
};

class IClientApp {
public:
    virtual ~IClientApp() = default;
    virtual VoidResult connect(const Endpoint& server) = 0;
    virtual VoidResult disconnect() = 0;
    virtual VoidResult joinGroup(std::uint32_t groupId) = 0;
    virtual VoidResult leaveGroup(std::uint32_t groupId) = 0;
    virtual VoidResult sendToServer(Bytes payload,
                                    QosLevel qos,
                                    std::uint8_t priority) = 0;
};
```

## 6.9 组合根

```cpp
class AppCompositionRoot {
public:
    explicit AppCompositionRoot(std::unique_ptr<IPlatformAdapter> platform)
        : platform_(std::move(platform)) {}

    std::unique_ptr<IServerApp> createServerApp();
    std::unique_ptr<IClientApp> createClientApp();

private:
    std::unique_ptr<IPlatformAdapter> platform_;
};
```

要求：

- 不允许业务对象内部 `new` 具体平台对象。
- 不允许跨层访问全局单例。
- 所有依赖通过构造函数注入。

## 6.10 目录映射

```text
src/
  core/
    protocol/
      MessageBodyGuard.h
      MessageDestination.h
      BusinessPayload.h
      BusinessPayloadCodec.h/.cpp
    routing/
    session/
    reliability/
    sync/
    metrics/
  transports/
    local/
    cloud/
  pal/
  platforms/
    windows/
    macos/
    linux/
    android/
    harmonyos/
  app/
    usecase/
  ui/
    viewmodel/
    qml/
    arkui/
tests/
  unit/
  integration/
  mocks/
```

## 6.11 实现顺序建议

1. 定义 `Result<T>`、错误码、事件分发接口。
2. 定义 Core 数据模型和协议接口。
3. 实现 `MessageBodyGuard`、`ProtocolCodec`、`MessageFragmenter`、`MessageReassembler`。
4. 实现 `BusinessPayloadCodec`。
5. 实现 `SessionRegistry`、`GroupRegistry`、`RouteTable`。
6. 实现 `FakeDataChannel`、`FakeControlChannel`，先完成 Router 单测。
7. 实现真实 `TcpControlChannel`、`UdpDataChannel`。
8. 实现 `AckNackEngine`、`FlowController`。
9. 实现 `SqliteSyncJournal`。
10. 实现三个云 Transport。
11. 实现 `TransportSelector` 与 `CloudSyncGateway`。
12. 实现 PAL 和各平台 Adapter。
13. 实现 UseCase。
14. 实现 UI ViewModel。
15. 接入集成测试、密度测试、平台测试。

---

# 7. 云端同步协议方案

## 7.1 协议优先级

| 协议 | 实现优先级 | 运行时优先级 | 定位 |
|---|---:|---:|---|
| MQTT | P0 | 1 | 主链路，遥测、状态、命令 |
| WebSocket | P1 | 2 | 实时交互 |
| HTTP | P1 | 3 | 批量、对象引用、降级 |

## 7.2 可靠同步流程

```text
本地消息
  → 校验消息体固定字节
  → 判断 syncScope
  → 构造 CloudEnvelope
  → 写入 outbox
  → TransportSelector 选择协议
  → Adapter 发送
  → ACK 后标记完成
  → 失败进入重试队列
```

云端下行：

```text
Adapter 收到 CloudEnvelope
  → 验签/验 TTL/验 ACL
  → 写入 inbox
  → 去重
  → streamSeq 顺序检查
  → 校验消息体固定字节
  → 转换本地 Message
  → 进入 MessageRouter
  → ACK 云端
```

## 7.3 MQTT 参数

| 参数 | 默认值 |
|---|---|
| `mqtt.enabled` | true |
| `mqtt.brokerUri` | `mqtts://broker:8883` |
| `mqtt.protocolVersion` | 5 |
| `mqtt.cleanStart` | false |
| `mqtt.sessionExpirySec` | 604800 |
| `mqtt.keepAliveSec` | 60 |
| `mqtt.defaultQos` | 1 |
| `mqtt.criticalConfigQos` | 2 |
| `mqtt.maxInflight` | 100 |
| `mqtt.maxInlinePayloadBytes` | 262144 |
| `mqtt.retryMinMs` | 1000 |
| `mqtt.retryMaxMs` | 60000 |

Topic：

```text
sc/v1/{tenantId}/edge/{edgeId}/up/{type}/{targetKind}/{targetId}
sc/v1/{tenantId}/edge/{edgeId}/down/device/{deviceId}
sc/v1/{tenantId}/edge/{edgeId}/down/group/{groupId}
sc/v1/{tenantId}/edge/{edgeId}/down/all
sc/v1/{tenantId}/edge/{edgeId}/state/{deviceId}
sc/v1/{tenantId}/edge/{edgeId}/status
```

## 7.4 WebSocket 参数

| 参数 | 默认值 |
|---|---|
| `ws.enabled` | true |
| `ws.uri` | `wss://cloud.example.com/sc/v1` |
| `ws.subprotocol` | `sc-cloud-v1` |
| `ws.maxConnections` | 4 |
| `ws.heartbeatMs` | 15000 |
| `ws.timeoutMs` | 30000 |
| `ws.maxFrameBytes` | 4194304 |
| `ws.maxMessageBytes` | 16777216 |
| `ws.ackTimeoutMs` | 1000 |
| `ws.sendWindow` | 16 |

Channel：

```text
tenant/{tenantId}/edge/{edgeId}/device/{deviceId}
tenant/{tenantId}/edge/{edgeId}/group/{groupId}
tenant/{tenantId}/edge/{edgeId}/all
tenant/{tenantId}/edge/{edgeId}/state
```

## 7.5 HTTP 参数

| 参数 | 默认值 |
|---|---|
| `http.enabled` | true |
| `http.baseUrl` | `https://cloud.example.com` |
| `http.connectTimeoutMs` | 5000 |
| `http.requestTimeoutMs` | 15000 |
| `http.retryCount` | 3 |
| `http.batchMaxMessages` | 100 |
| `http.batchMaxBytes` | 1048576 |
| `http.maxBodyBytes` | 67108864 |
| `http.pollIntervalMs` | 1000 |
| `http.objectInlineThresholdBytes` | 262144 |

Endpoint：

```text
POST /v1/tenants/{tenantId}/edges/{edgeId}/messages:batch
GET  /v1/tenants/{tenantId}/edges/{edgeId}/messages?afterSeq={seq}
POST /v1/tenants/{tenantId}/edges/{edgeId}/messages:ack
POST /v1/tenants/{tenantId}/edges/{edgeId}/objects
GET  /v1/tenants/{tenantId}/edges/{edgeId}/config
```

---

# 8. 局域网使用限制

## 8.1 设备数量

| 参数 | 默认值 | 上限 |
|---|---:|---:|
| `lan.maxClients` | 100 | 256 |
| `lan.recommendedClients` | 50 | - |
| `lan.maxGroups` | 32 | 128 |
| `lan.maxGroupMembers` | 100 | 256 |
| `lan.maxMulticastGroups` | 8 | 32 |
| `lan.maxReassemblyContexts` | 1000 | 10000 |

## 8.2 连接方式

| 参数 | 值 |
|---|---|
| 控制面 | TCP |
| 数据面 | UDP 单播 + UDP 组播 |
| 客户端直连 | 禁止 |
| 客户端访问云端 | 禁止 |
| TCP 控制端口 | 9000 |
| UDP 单播端口 | 9001 |
| UDP 组播起始端口 | 9002 |
| 组播地址范围 | `239.10.0.0/16` |
| 组播 TTL | 1 |
| 数据广播方式 | `GROUP_ALL` 组播 |

## 8.3 数据同步规则

| syncScope | 方向 | 说明 |
|---|---|---|
| `LOCAL_ONLY` | LAN | 只本地投递 |
| `CLOUD_UP` | LAN → Cloud | 本地投递后异步上行 |
| `CLOUD_DOWN` | Cloud → LAN | 云端命令下发 |
| `BIDIRECTIONAL` | 双向 | HLC 解决冲突 |
| `AGGREGATE_UP` | LAN → Cloud | 聚合后上行 |
| `REFERENCE_UP` | LAN → Cloud | 大对象 HTTP 引用 |

## 8.4 安全边界

```text
[LAN 可信区]
  Client 只能连接本地 Server
  Client 无云凭证

[边界]
  Edge Server / Cloud Sync Gateway
  唯一鉴权、验签、持久化出口

[Cloud 不可信区]
  云端消息必须鉴权、验签、TTL/ACL 检查
```

---

# 9. 多平台支持方案

## 9.1 平台矩阵

| 项目 | Windows | macOS | Linux | Android | HarmonyOS |
|---|---|---|---|---|---|
| UI | Qt Quick | Qt Quick | Qt Quick | Qt Quick | ArkUI |
| 主要输入 | 鼠标键盘 | 触控板 | 鼠标键盘 | 触摸 | 触摸 |
| 安全存储 | Credential Manager | Keychain | libsecret | Keystore | HUKS |
| 配置路径 | `%APPDATA%` | `~/Library/Application Support` | XDG | filesDir | filesDir |
| 后台 | Service | LaunchAgent | systemd | Foreground Service | Background Ability |
| 包格式 | MSIX/EXE | DMG/PKG | AppImage/deb/rpm | AAB/APK | HAP/APP |

## 9.2 响应式断点

| 类型 | 宽度 | 布局 |
|---|---:|---|
| Compact | `<600dp` | 单列、底部导航 |
| Medium | `600~839dp` | rail、局部双栏 |
| Expanded | `840~1279dp` | 列表-详情 |
| Extra Large | `>=1280dp` | 三栏布局 |

## 9.3 构建、测试与发布

| 平台 | 构建 | 测试 | 发布 |
|---|---|---|---|
| Windows | MSVC + CMake | CTest、QtTest、安装升级 | 签名 EXE/MSIX |
| macOS | Clang + CMake | 权限、公证、UI | DMG/PKG、notarize |
| Linux | GCC/Clang | Xvfb、多发行版 | AppImage/deb/rpm |
| Android | CMake + Gradle | JVM/Instrumented/真机 | AAB/APK |
| HarmonyOS | hvigor + CMake + NDK | ArkUI/NAPI/真机 | HAP/APP |

---

# 10. 高密度消息必达验收条件

## 10.1 验收口径

在额定消息密度内，使用 `AckNack` 或 `Reliable` QoS 的消息，Server 一旦返回 `ACCEPTED`，必须在规定时间内完整、唯一、按流有序地投递到目标应用层。

- `BestEffort` 不承诺必达。
- 超限消息必须明确拒绝，不得静默丢弃。
- “到达”指业务层收到完整消息。
- 消息体固定字节校验失败的消息不得计入到达。

## 10.2 必达指标

| 指标 | 标准 |
|---|---|
| 必达成功率 | 100% |
| 重复率 | 0 |
| 损坏率 | 0 |
| 消息体校验失败率 | 0 |
| 乱序率 | 0 |
| 实时消息 P99 | ≤50ms |
| AckNack 最大投递时间 | ≤3s |
| Reliable 最大投递时间 | ≤10s |
| outbox 清空时间 | ≤60s |

## 10.3 分级密度测试

| 等级 | 参数 | 通过标准 |
|---|---|---|
| D0 | 1 Client，10 msg/s，256B，10min | 必达 100%，P99 ≤50ms |
| D1 | 50 Client，1000 msg/s，30min | 必达 100%，无重复损坏 |
| D2 | 50 Client，5000 msg/s，8组，突发2x，30min | 必达 100%，outbox 60s 清空 |
| D3 | 100 Client，10000 msg/s，16组，突发4x，15min | 必达 100%，超限明确拒绝 |
| D4 | 20000 msg/s 过载5min + 云断60s + 断连10次 | 恢复 ≤10s，补传 ≤60s |
| D5 | D2~D3 波动，随机故障，2h | 必达 100%，内存增长 ≤5% |

## 10.4 失败判定

出现以下任一情况即失败：

1. 已接收必达消息丢失。
2. 必达消息重复投递。
3. payload 校验失败。
4. 消息体固定字节校验失败后仍继续投递。
5. 同 stream 乱序。
6. 超限消息静默丢弃。
7. outbox 无限增长。
8. 进程崩溃或死锁。

## 10.5 补充说明

以下补充说明用于消除高密度验收中的口径歧义，适用于 FR-011、FR-028、FR-029、FR-030。

### 10.5.1 ACCEPTED 证据口径

- 客户端本地调用发送接口成功，不等于服务端已接受。
- 启用服务端全量广播后，来源客户端收到的规范化回执才作为 `ACCEPTED` 证据。
- 回执中必须包含服务端接收时间戳 `serverReceiveUs` 和服务端全局序号 `serverSeq`。
- 服务端已接受但来源客户端回执发送失败时，状态记为 `ForwardedPartial`；该消息仍计入已接受集合，但来源客户端需通过显式错误结果或重传确认获知。
- 被抑制的重复消息、被拒绝的非法消息和被丢弃的 BestEffort 消息不产生 `ACCEPTED`。

### 10.5.2 顺序与去重口径

- 广播后的权威顺序由 `serverSeq` 决定，不再使用客户端序号或客户端时间戳。
- 同一 `serverSeq` 的消息只允许投递一次；客户端必须将回执与远端消息统一按 `serverSeq` 去重。
- 来源客户端收到自身消息的回执后不得再次提交服务端，避免回执环回。
- 同 stream 的乱序判定以 `serverSeq` 连续性为准。
- 最后消息体副本判定为重复的消息不计入必达成功率分母，也不得重复投递。

### 10.5.3 最小间隔与密度合规口径

- 所有已发送消息的相邻间隔必须满足 `5.8` 中定义的 `Δmin`。
- 长窗口内平均字节速率与消息速率不得超过 `maxBytesPerSec`、`maxMessagesPerSec`。
- 短窗口内允许突发，但不得超过短窗口限额与突发信用之和。
- 排队消息按 `serverSeq` 顺序提交广播，不允许高序号先于低序号发送。
- 可靠消息在队列满时应明确 `Reject`，BestEffort 消息可 `Drop`，两者都必须记录指标。
- 被拒绝、被丢弃和被抑制的消息不计入必达成功率分母，但必须计入异常与超限统计。

### 10.5.4 优先权竞争合规口径

- 启用优先权竞争后，数据消息必须携带有效令牌、处于授权窗口内，且数据量不超过授权上限。
- 无令牌、过期令牌、重复消费令牌或来源不匹配的令牌均视为异常，不得计入必达。
- 高等级消息优先，但不得导致低等级消息无限饥饿；长时间等待消息应获得权重提升。
- 令牌一次性有效，服务端消费后不得再次使用。
- 优先权等级只影响发送权排序，不改变消息体校验、去重、排序和必达判定规则。

### 10.5.5 异常注入要求

D2~D5 测试必须覆盖以下异常注入：

| 注入项 | 预期行为 |
|---|---|
| CRC 损坏 | 拒绝并计入损坏统计，不投递业务层 |
| BodyGuard 错误 | 拒绝并计入消息体校验失败，不投递业务层 |
| 重复投递 | 由 `serverSeq` 或最后消息体副本判定，抑制重复 |
| 乱序到达 | 服务端按 `serverSeq` 重新排序后再投递 |
| 丢包 | AckNack/Reliable 触发重传，最终完整投递 |
| 客户端断连 | 会话清理，未确认消息进入补偿流程 |
| 云链路中断 | outbox 保留，恢复后补传 |
| 队列满 | 明确 Reject/Drop，不静默丢弃 |

### 10.5.6 验收证据要求

每轮高密度验收必须留存以下证据：

- 服务端与客户端日志，包含 `serverSeq`、`serverReceiveUs`、消息长度、QoS、结果码；
- `ForwardOutput` 汇总，包含发送、部分失败、重复抑制、拒绝、丢弃统计；
- `IntervalScheduler` 快照，包含排队数、已调度数、拒绝数、丢弃数、公平份额；
- `PriorityArbiter` 快照，包含授予、延迟、拒绝、活跃令牌数；
- ACK/NACK 与重传统计；
- outbox/inbox 清空时间与幂等记录；
- 必要时提供抓包文件用于核对线上顺序和间隔。

验收报告必须明确：测试拓扑、客户端数量、消息密度、负荷长度、突发倍率、异常注入项、必达成功率、重复率、乱序率、P99、最大投递时间、outbox 清空时间和失败明细。

### 10.5.7 补充失败判定

除 `10.4` 外，出现以下任一情况也判定验收失败：

1. `ACCEPTED` 证据缺失，且无法由服务端日志补证。
2. 客户端收到的 `serverSeq` 不连续且无明确拒绝或抑制记录。
3. 来源客户端回执被再次提交服务端并形成环回。
4. 相邻已发送间隔违反 `Δmin` 且无配置容差依据。
5. 突发流量突破短窗口限额与突发信用之和。
6. 有效令牌消息被误判为异常，或无效令牌消息被投递业务层。
7. 验收报告缺少必需指标或证据。

## 10.6 1ms 发送间隔最大负荷实测

本节记录在本地实际运行环境下，对“客户端发送间隔控制在 1ms”场景的最大可承受负荷测算结果。

### 10.6.1 测量环境与方法

测量工具：

```text
SharePanelLoadProbe.exe
```

工具通过 `LocalServer` 与多个 `LocalClient` 建立真实 UDP 通信链路：

1. 服务端启动在 `127.0.0.1` 独立测试端口；
2. N 个客户端连接服务端并等待登记完成；
3. 每个客户端按 1ms 目标间隔发送唯一定长消息；
4. 每条业务载荷内嵌来源客户端 ID、客户端序号和载荷校验值；
5. 服务端按当前全量广播机制把消息转发给所有客户端，包括来源客户端；
6. 每个客户端记录收到的 `serverSeq`、来源 ID、客户端序号和载荷校验结果；
7. 发送阶段结束后继续等待 drain 窗口，确保队列排空；
8. 统计每条消息是否被每个客户端成功接收，并计算正确率与吞吐量。

典型命令：

```text
SharePanelLoadProbe.exe --clients 2 --payload 1024 --interval-us 1000 --duration-ms 5000 --drain-ms 2000 --port 19011
```

测量环境：

| 项目 | 值 |
|---|---|
| 操作系统 | Windows |
| Qt | Qt 6.12.0 msvc2022_64 |
| 构建 | CMake Debug |
| 网络 | 本机回环 `127.0.0.1` |
| 业务载荷 | 1024 B |
| 单条完整 UDP 报文 | 约 1144 B，低于 1200 B 分片阈值 |
| 云同步 | 未启用 |
| 压缩/加密 | 未启用 |
| 日志输出 | 测量过程中关闭业务日志 |
| 发送间隔口径 | 平均实际发送间隔 ≤1000µs，采用单调时钟补偿 |

### 10.6.2 正确率判定标准

仅当全部指标满足以下标准时，该配置才判定为可承受：

| 指标 | 标准 |
|---|---|
| `delivery_rate` | 100%，每条消息都被所有客户端接收 |
| `reception_rate` | 100% |
| `loss_rate` | 0 |
| `duplicate_rate` | 0 |
| `corruption_rate` | 0 |
| `out_of_order_rate` | 0 |
| `send_failed` | 0 |
| `avg_send_interval_us` | ≤1000µs |

其中：

- `delivered_to_all`：被全部 N 个客户端各接收一次的消息数；
- `expected_receptions`：`sent × clients`；
- 重复：同一 `serverSeq` 或同一来源消息在同一客户端被接收超过一次；
- 乱序：同一客户端接收到的 `serverSeq` 非严格递增；
- 损坏：载荷 magic、来源 ID、序号或 FNV 校验不匹配。

### 10.6.3 实测数据

1KB 业务载荷，目标发送间隔 1000µs：

| 客户端数 | 时长 | 发送数 | 全客户端送达数 | 送达率 | 丢包率 | 重复率 | 损坏率 | 乱序率 | 平均间隔 | 发起消息速率 | 业务载荷吞吐 |
|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 1 | 3s | 2988 | 2988 | 100% | 0 | 0 | 0 | 0 | 1000.002µs | 996.0 msg/s | 0.91 MiB/s |
| 2 | 3s | 5990 | 5990 | 100% | 0 | 0 | 0 | 0 | 1000.002µs | 1996.7 msg/s | 1.95 MiB/s |
| 2 | 5s | 9982 | 9982 | 100% | 0 | 0 | 0 | 0 | 1000.009µs | 1996.4 msg/s | 1.95 MiB/s |
| 3 | 3s | 8991 | 7862 | 87.4% | 12.6% | 0 | 0 | 0 | 1000.220µs | 2997.0 msg/s | 2.56 MiB/s |
| 3 | 5s | 14988 | 11226 | 74.9% | 25.1% | 0 | 0 | 0 | 1000.027µs | 2997.6 msg/s | 2.19 MiB/s |

补充观察：

- 256B 载荷在 3 客户端时仍出现约 8.3% 丢失，4 客户端时约 30.3% 丢失；
- 说明当前瓶颈主要不是带宽，而是单线程事件循环下的 UDP 收包、业务解码和全量广播扇出处理能力；
- 测试期间重复率、损坏率和乱序率均为 0，失败场景主要表现为接收侧 UDP 队列溢出导致的丢失。

### 10.6.4 最大可承受负荷结论

在 1KB 业务载荷、平均发送间隔 ≤1ms、所有客户端必须全部正确接收的口径下，当前实现可稳定承受：

| 指标 | 最大可承受值 |
|---|---:|
| 客户端数 | 2 |
| 单客户端发送速率 | 约 1000 msg/s |
| 系统发起消息速率 | 约 1996 msg/s |
| 系统全客户端送达速率 | 约 1996 msg/s |
| 业务载荷吞吐量 | 约 2.04 MB/s（1.95 MiB/s） |
| 服务端入口线速率 | 约 2.28 MB/s |
| 服务端出口线速率 | 约 4.57 MB/s |
| 广播扇出 | 每条消息 2 份，包括来源客户端回执 |

配置升到 3 个客户端后，虽然发起速率接近 3000 msg/s，但出现 12.6%~25.1% 丢失，因此不能作为必达负荷上限。

### 10.6.5 成立条件与限制

上述最大负荷仅在以下条件同时成立时有效：

1. 运行在本机回环网络，无物理网卡、交换机、无线链路和公网抖动影响；
2. 使用当前 Debug 构建、Qt 6.12.0、单服务端 I/O 线程和单客户端 I/O 线程模型；
3. 业务载荷固定 1024B，完整 UDP 报文约 1144B，未触发分片；
4. 全量广播给所有客户端，包括来源客户端回执；
5. 不启用云同步、压缩、加密、持久化落盘和 ACK/NACK 重传流程；
6. 消息内容唯一，未触发最后消息体副本的重复抑制；
7. “1ms 间隔”按平均实际发送间隔 ≤1000µs 判定；当前 Windows/Qt 定时器存在抖动，2 客户端 5s 测试的最大单间隔为 5587µs，因此若要求单个间隔严格 ≤1000µs，则当前实现不能成立，需引入实时发送线程、硬件时间戳或专门 pacing 机制。

## 10.7 多线程 pacing 条件下的客户端数测算

本节测算“客户端采用独立线程 + 1ms pacing 定时器”时，在保证所有客户端正确接收的前提下可支持的最大客户端数。

测量工具：

```text
SharePanelLoadProbeMT.exe
```

与 `10.6` 的差异：

- 每个客户端在独立 `QThread` 中运行；
- `LocalClient` 在该线程内创建，UDP 接收和发送均在该线程事件循环内完成；
- 每个客户端使用 `Qt::PreciseTimer` 进行 1ms pacing；
- 服务端仍为当前单线程 I/O 模型，未做服务端线程池分片；
- 统计口径与 `10.6.2` 一致。

### 10.7.1 实测数据

1KB 业务载荷、目标 pacing 间隔 1000µs：

| 客户端数 | 时长 | 发送数 | 全客户端送达数 | 送达率 | 丢包率 | 平均发送间隔 | P95 | P99 | 最大间隔 | 发起消息速率 |
|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 2 | 5s | 8910 | 8910 | 100% | 0 | 1121.612µs | 1699µs | 2076µs | 5261µs | 1781.7 msg/s |
| 3 | 5s | 10720 | 8750 | 81.6% | 18.4% | 1397.973µs | 2809µs | 4200µs | 9670µs | 2143.9 msg/s |
| 4 | 3s | 6360 | 3823 | 60.1% | 39.9% | 1882.871µs | 4168µs | 6543µs | 14820µs | 2119.9 msg/s |

重复率、损坏率和乱序率在以上测试中均为 0。

### 10.7.2 结论

在“所有客户端 100% 正确接收”口径下，多线程客户端 + pacing 的最大客户端数为：

```text
2 个客户端
```

对应可观测负荷：

| 指标 | 值 |
|---|---:|
| 客户端数 | 2 |
| 系统发起消息速率 | 约 1782 msg/s |
| 系统全客户端送达速率 | 约 1782 msg/s |
| 业务载荷吞吐量 | 约 1.82 MB/s |
| 重复率/损坏率/乱序率 | 0 |

但该配置的实际平均发送间隔为 `1121.612µs`，超过 1000µs。因此：

- 若“满足 1ms 间隔”按配置目标或近似平均间隔判定，则最大为 2 个客户端；
- 若严格按“平均实际间隔 ≤1000µs”判定，则当前实现下没有经过验证的多客户端配置满足要求；
- 3 个客户端时不仅平均间隔升至约 1398µs，还出现 18.4% 丢失，不能作为必达配置。

### 10.7.3 限制与后续优化方向

当前服务端仍为单线程 I/O，客户端线程化只能减少客户端侧发送定时抖动，不能消除服务端的接收、解码、全量广播扇出瓶颈。

要进一步提升客户端数，需要同时满足：

1. 服务端采用 I/O 线程池或分片，每片负责一组客户端；
2. 广播扇出在服务端内部按片并行，最终仍按 `serverSeq` 排序投递；
3. 发送 pacing 与接收处理解耦，避免接收阻塞 pacing 定时器；
4. 使用 Release 构建、增大 UDP 接收缓冲区、减少日志和动态分配；
5. 对严格 1ms 场景使用专用 pacing 线程、单调时钟补偿或硬件时间戳。

在上述条件未落地前，不应把 3 个及以上客户端作为“1ms + 全客户端必达”的运行承诺。

## 10.8 MinGW Release 压力测试复测

本节为 MinGW 构建下的复测结果。由于压力测试暴露并修复了两个协议实现缺陷，本节结论取代 `10.6`、`10.7` 中旧版实现的上限数据。

### 10.8.1 测试环境与方法

| 项目 | 值 |
|---|---|
| 构建 | MinGW 13.1.0 + Qt 6.12.0 `mingw_64`，`Release` |
| 工具 | `SharePanelLoadProbe.exe`、`SharePanelLoadProbeMT.exe` |
| 载荷 | 1KB 业务载荷 |
| 目标间隔 | `1000µs` |
| 单次时长 | 发送 3s，排空 1.5s |
| 网络 | 本机回环，不启用云同步、压缩、加密 |
| 判定 | 全部客户端均收到且重复率、损坏率、乱序率为 0 |

测试中定位并修复的问题：

| 问题 | 现象 | 修复 |
|---|---|---|
| 服务端接收去重只按 `messageId` | 不同客户端相同序号消息被误判为重复，导致每批只转发一个来源 | 接收去重改为 `(sourceId, messageId)` 复合键 |
| 服务端转发保留客户端 `messageId` | 多客户端 `messageId` 空间冲突，放大去重误判 | `ServerMessageNormalizer` 用服务端全局序号改写 `messageId` |
| 所有 `AckNack` 消息无条件回 ACK | 高密场景产生 ACK 风暴 | 仅 `FlagAckRequired` 的数据消息发送 ACK |

压力工具新增诊断输出：`server_clients`、`last_fanout_targets`、`client_endpoints`、`client_<id>_received`。

### 10.8.2 单线程客户端实测数据

| 客户端数 | 发送数 | 全客户端送达数 | 送达率 | 丢包率 | 平均间隔 | P99 间隔 | 发起速率 | 送达速率 | 业务吞吐 |
|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 1 | 2991 | 2991 | 100.0% | 0.0% | 999.999µs | 1203µs | 997.0 msg/s | 997.0 msg/s | 1.02 MB/s |
| 2 | 5994 | 5994 | 100.0% | 0.0% | 1000.000µs | 1217µs | 1998.0 msg/s | 1998.0 msg/s | 2.05 MB/s |
| 3 | 8970 | 8970 | 100.0% | 0.0% | 999.982µs | 1247µs | 2990.0 msg/s | 2990.0 msg/s | 3.06 MB/s |
| 4 | 11948 | 11948 | 100.0% | 0.0% | 999.998µs | 1392µs | 3982.7 msg/s | 3982.7 msg/s | 4.08 MB/s |
| 8 | 24016 | 13950 | 58.1% | 41.9% | 1000.053µs | 13670µs | 8005.3 msg/s | 4650.0 msg/s | 4.76 MB/s |
| 10 | 29980 | 11042 | 36.8% | 63.2% | 1000.102µs | 16793µs | 9993.3 msg/s | 3680.7 msg/s | 3.77 MB/s |
| 20 | 59660 | 5008 | 8.4% | 91.6% | 1000.179µs | 35476µs | 19886.7 msg/s | 1669.3 msg/s | 1.71 MB/s |

重复率、损坏率、乱序率在以上测试中均为 0。

结论：单线程客户端 + 单线程服务端 I/O 模型下，1KB、目标 1ms、全客户端必达的最大客户端数为 4，约 `3982.7 msg/s`、`4.08 MB/s`。8 客户端及以上不再满足必达要求。

### 10.8.3 多线程 pacing 实测数据

| 客户端数 | 发送数 | 全客户端送达数 | 送达率 | 丢包率 | 平均间隔 | P99 间隔 | 发起速率 | 送达速率 | 业务吞吐 |
|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 1 | 2658 | 2658 | 100.0% | 0.0% | 1127.902µs | 2281µs | 885.9 msg/s | 885.9 msg/s | 0.91 MB/s |
| 2 | 5468 | 5468 | 100.0% | 0.0% | 1095.936µs | 1840µs | 1822.5 msg/s | 1822.5 msg/s | 1.87 MB/s |
| 3 | 8015 | 8015 | 100.0% | 0.0% | 1121.688µs | 2015µs | 2671.6 msg/s | 2671.6 msg/s | 2.74 MB/s |
| 4 | 10798 | 10798 | 100.0% | 0.0% | 1109.875µs | 2127µs | 3599.3 msg/s | 3599.3 msg/s | 3.69 MB/s |
| 8 | 15914 | 15914 | 100.0% | 0.0% | 1505.844µs | 3366µs | 5304.5 msg/s | 5304.5 msg/s | 5.43 MB/s |
| 10 | 16930 | 16918 | 99.9% | 0.1% | 1768.832µs | 4139µs | 5642.5 msg/s | 5638.5 msg/s | 5.77 MB/s |
| 20 | 14808 | 14800 | 99.9% | 0.0% | 3978.711µs | 17760µs | 4936.0 msg/s | 4933.3 msg/s | 5.05 MB/s |

重复率、损坏率、乱序率在以上测试中均为 0。10 客户端缺失 120 个接收，20 客户端缺失 27 个接收。

结论：

1. 按“全客户端 100% 送达”判定，多线程 pacing 最大为 8 客户端，约 `5304.5 msg/s`、`5.43 MB/s`。
2. 若严格按“平均实际间隔 ≤1000µs”判定，本轮所有多线程配置均未通过；即使 1 客户端平均间隔也为 `1127.902µs`。
3. 10 和 20 客户端可达到约 99.9% 送达，但不能作为必达承诺。
4. 当前服务端仍为单线程 I/O，客户端线程化只能提升客户端侧 pacing 与收包能力，不能消除服务端接收、解码和全量广播扇出瓶颈。

## 10.9 15ms 间隔压力测试

本节按 `10.8` 的同一工具链与判定口径，将发送间隔从 1ms 放宽到 15ms，复测全客户端必达上限。

### 10.9.1 测试条件

| 项目 | 值 |
|---|---|
| 构建 | MinGW 13.1.0 + Qt 6.12.0 `mingw_64`，`Release` |
| 工具 | `SharePanelLoadProbe.exe`、`SharePanelLoadProbeMT.exe` |
| 载荷 | 1KB 业务载荷 |
| 目标间隔 | `15000µs` |
| 单次时长 | 发送 3s，排空 1.5s |
| 网络 | 本机回环，不启用云同步、压缩、加密 |
| 判定 | 全部客户端均收到且重复率、损坏率、乱序率为 0 |

### 10.9.2 单线程客户端实测数据

| 客户端数 | 发送数 | 全客户端送达数 | 送达率 | 丢包率 | 平均间隔 | P99 间隔 | 发起速率 | 送达速率 | 业务吞吐 |
|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 1 | 199 | 199 | 100.0% | 0.0% | 14999.995µs | 15316µs | 66.3 msg/s | 66.3 msg/s | 0.07 MB/s |
| 4 | 796 | 796 | 100.0% | 0.0% | 15000.056µs | 15205µs | 265.3 msg/s | 265.3 msg/s | 0.27 MB/s |
| 10 | 1990 | 1990 | 100.0% | 0.0% | 14999.980µs | 15352µs | 663.3 msg/s | 663.3 msg/s | 0.68 MB/s |
| 20 | 3980 | 3980 | 100.0% | 0.0% | 15000.333µs | 15230µs | 1326.7 msg/s | 1326.7 msg/s | 1.36 MB/s |
| 22 | 4378 | 4298 | 98.2% | 1.8% | 14999.990µs | 46184µs | 1459.3 msg/s | 1432.7 msg/s | 1.47 MB/s |
| 24 | 4752 | 4696 | 98.8% | 1.2% | 15001.574µs | 41480µs | 1584.0 msg/s | 1565.3 msg/s | 1.60 MB/s |
| 25 | 4950 | 4338 | 87.6% | 12.4% | 15051.066µs | 46474µs | 1650.0 msg/s | 1446.0 msg/s | 1.48 MB/s |
| 30 | 5910 | 4410 | 74.6% | 25.4% | 15075.816µs | 44640µs | 1970.0 msg/s | 1470.0 msg/s | 1.51 MB/s |
| 40 | 7840 | 3114 | 39.7% | 60.3% | 15062.723µs | 60616µs | 2613.3 msg/s | 1038.0 msg/s | 1.06 MB/s |
| 60 | 11820 | 2088 | 17.7% | 82.3% | 15032.551µs | 90391µs | 3940.0 msg/s | 696.0 msg/s | 0.71 MB/s |
| 80 | 15360 | 1450 | 9.4% | 90.6% | 15015.539µs | 147344µs | 5120.0 msg/s | 483.3 msg/s | 0.49 MB/s |

重复率、损坏率、乱序率均为 0。

结论：单线程客户端 + 单线程服务端 I/O 下，15ms 间隔的全客户端必达上限为 **20 客户端**，约 `1326.7 msg/s`、`1.36 MB/s`。22 客户端开始出现丢失。

### 10.9.3 多线程 pacing 实测数据

| 客户端数 | 发送数 | 全客户端送达数 | 送达率 | 平均间隔 | P99 间隔 | 发起速率 | 送达速率 | 业务吞吐 |
|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 1 | 199 | 199 | 100.0% | 14999.985µs | 16526µs | 66.3 msg/s | 66.3 msg/s | 0.07 MB/s |
| 4 | 796 | 796 | 100.0% | 15003.120µs | 16227µs | 265.0 msg/s | 265.0 msg/s | 0.27 MB/s |
| 10 | 1990 | 1990 | 100.0% | 15002.151µs | 16924µs | 662.3 msg/s | 662.3 msg/s | 0.68 MB/s |
| 20 | 3948 | 3948 | 100.0% | 15118.348µs | 18446µs | 1313.5 msg/s | 1313.5 msg/s | 1.35 MB/s |
| 30 | 5829 | 5829 | 100.0% | 15297.166µs | 19160µs | 1942.7 msg/s | 1942.7 msg/s | 1.99 MB/s |
| 35 | 6804 | 6804 | 100.0% | 15335.977µs | 20041µs | 2267.6 msg/s | 2267.6 msg/s | 2.32 MB/s |
| 36 | 6996 | 6994 | 约 100.0% | 15345.701µs | 20427µs | 2332.0 msg/s | 2331.3 msg/s | 2.39 MB/s |
| 40 | 7751 | 7732 | 99.8% | 15375.637µs | 20171µs | 2583.6 msg/s | 2577.3 msg/s | 2.64 MB/s |
| 60 | 11505 | 5555 | 48.3% | 15457.679µs | 20793µs | 3834.6 msg/s | 1851.5 msg/s | 1.90 MB/s |
| 80 | 15187 | 3590 | 23.6% | 15513.588µs | 23298µs | 5061.9 msg/s | 1196.6 msg/s | 1.23 MB/s |

重复率、损坏率、乱序率均为 0。36 客户端缺失 26 个接收，40 客户端缺失 722 个接收。

结论：

1. 多线程 pacing 下，15ms 间隔的全客户端必达上限为 **35 客户端**，约 `2267.6 msg/s`、`2.32 MB/s`。
2. 36 客户端已出现缺失，40 客户端送达率降至 99.8%，60 客户端及以上不满足必达要求。
3. 15ms 是配置目标；多线程客户端数增加后平均间隔升至约 15.3~15.5ms，严格按平均实际间隔判定需另行定义容差。

## 10.10 发送 I/O shard 与 512B 负荷

本节记录 `FR-038` 的实现和复测结果。该版本先把**发送输出路径**分片，并将压力工具默认业务载荷从 1KB 改为 512B。

### 10.10.1 实现内容

| 项目 | 实现 |
|---|---|
| shard 数量 | `LocalServer(codec, ioShardCount)`，内部限制到 `1~8`，默认 `8` |
| shard 线程 | 每个 shard 一个 `QThread`，线程内拥有独立 `QUdpSocket` 与 `QTimer` |
| 分发规则 | 按目标 `host:port` 做 FNV-1a 哈希，固定映射到某个 shard |
| 发送方式 | 队列 + 定时批量排空，避免跨线程直接操作 socket |
| 广播优化 | 按 shard 分组，一次 fanout 只复制一份载荷，用 `shared_ptr<const Bytes>` 共享 |
| 工具参数 | 新增 `--io-shards`，默认 `8` |
| 默认载荷 | `SharePanelLoadProbe` 与 `SharePanelLoadProbeMT` 默认 `512B`，可用 `--payload` 覆盖 |

注意：当前实现是**发送 I/O shard**，接收、解码、去重、路由和 `MessageForwarder` 仍在单一接收线程，尚未实现完整收发 shard。

### 10.10.2 100 客户端 / 15ms / 512B / 8 shard 实测

| 模式 | 客户端 | 发送数 | 全客户端送达数 | 送达率 | 平均间隔 | P99 间隔 | 送达速率 |
|---|---:|---:|---:|---:|---:|---:|---:|
| 单线程客户端 | 100 | 7100 | 620 | 8.7% | 15139µs | 244853µs | 620 msg/s |
| 多线程 pacing | 100 | 6015 | 512 | 8.5% | 15677µs | 25076µs | 512 msg/s |

重复率、损坏率、乱序率仍为 0，但不能满足必达要求。

### 10.10.3 8 shard / 512B 下的边界复测

| 客户端数 | 发送数 | 全客户端送达数 | 缺失接收 | 送达率 |
|---:|---:|---:|---:|---:|
| 35 | 2216 | 2216 | 0 | 100.0% |
| 40 | 2531 | 2528 | 48 | 99.9% |
| 50 | 3177 | 3157 | 90 | 99.4% |
| 100 | 6015 | 512 | 465377 | 8.5% |

### 10.10.4 结论

1. 发送 I/O shard + 512B 载荷降低了发送线程压力，但未把 100 客户端/15ms 提升到必达。
2. 当前 8 shard 下，多线程 pacing 的必达边界仍约为 **35 客户端**。
3. 100 客户端时主要瓶颈已不在单纯的 `writeDatagram`，而在：
   - 单线程接收与解帧；
   - 单线程去重、路由与 `MessageForwarder`；
   - 单进程内 100 个模拟客户端的事件循环和全量接收处理；
   - 全广播带来的 `100 × 消息速率` 投递放大。
4. 下一步若仍要主打 100 客户端，需要把 shard 扩展到接收/解码/路由路径，或采用多进程 + 消息总线 + 客户端分布部署。

构建与测试：MinGW 和 MSVC 均完成全量编译，`SharePanelCoreTests` 均通过。

## 10.11 35 客户端硬上限锁定

根据 `10.10` 的实测边界，本版本将服务端有效客户端上限锁定为 **35**。

### 10.11.1 实现规则

| 项目 | 规则 |
|---|---|
| 上限常量 | `LocalServer::kMaxClientCount = 35` |
| 只读接口 | `LocalServer::maxClientCount()` |
| 准入控制 | 第 36 个唯一 `clientId` 的数据包不注册会话、不加入组、不参与路由和转发 |
| 丢弃原因 | `client_limit_reached` |
| 已注册客户端 | 允许持续更新端点并正常收发 |
| 压力工具 | `SharePanelLoadProbe` 与 `SharePanelLoadProbeMT` 默认 `35` 客户端；超过 35 直接返回参数错误 |

超限拒绝发生在服务端接收线程的错误校验之后、会话注册之前，避免超限客户端污染路由表和 ACK/NACK 状态。

### 10.11.2 锁定后的验收数据

使用默认配置：

```text
clients=35
payload=512
interval=15000us
io-shards=8
mode=threadpool_pacing
```

实测结果：

| 指标 | 值 |
|---|---:|
| 发送数 | 1101 |
| 全客户端送达数 | 1101 |
| 缺失接收 | 0 |
| 送达率 | 100.0% |
| 丢包率 | 0.0% |
| 送达速率 | 2184.6 msg/s |
| 业务吞吐 | 1.12 MB/s |

超过 35 的压力工具调用会直接失败：

```text
option error: clients must be in [1, 35]
```

MinGW 与 MSVC 全量编译通过，`SharePanelCoreTests` 全部通过。

## 10.12 显式连接拒绝消息

`FR-039` 只保证服务端不接收超限客户端，本版本进一步让超限客户端明确收到“连接被拒绝”结果。

### 10.12.1 协议行为

| 项目 | 规则 |
|---|---|
| 拒绝消息类型 | `MessageType::Error` |
| 目标 | 超限客户端的 `clientId` |
| 标记 | `FlagControl` |
| QoS | `Reliable` |
| 载荷编码 | `PayloadEncoding::Raw` |
| 载荷内容 | `client_limit_reached` |
| 原因常量 | `kRejectReasonClientLimit` |
| 节流 | 同一客户端每秒最多发送一次拒绝消息 |

拒绝消息在服务端会话注册之前发送，不进入路由表和 ACK/NACK 状态。

### 10.12.2 客户端行为

`LocalClient` 收到原因匹配的 `Error` 消息后：

1. 设置 `connectionRejected()` 为 `true`；
2. `rejectionReason()` 返回 `ConnectionRejectReason::ClientLimitReached`；
3. 将 `connected_` 置为 `false`；
4. 后续 `send()`、`joinGroup()`、`leaveGroup()`、`retransmitDue()` 不再产生发送；
5. 调用 `setRejectHandler()` 注册的回调；
6. 丢弃原因记为 `connection_rejected`。

重新调用 `connectToServer()` 会清除拒绝状态，允许重试连接。

### 10.12.3 验证

- MinGW 全量编译通过，`SharePanelCoreTests` 通过。
- MSVC 全量编译通过，`SharePanelCoreTests` 通过。
- 新增测试确认客户端初始状态为未拒绝。

## 10.13 35 客户端多载荷多轮压力测试

本节在已锁定的 35 客户端上限下，按 256B、512B、1KB 三种业务载荷分别进行 3 轮短窗压力测试，用于观察载荷增大后的送达稳定性。

### 10.13.1 测试条件

| 项目 | 值 |
|---|---|
| 构建 | MinGW 13.1.0 + Qt 6.12.0 `mingw_64`，`Release` |
| 客户端数 | 35 |
| 间隔 | 15000µs |
| I/O shard | 8 |
| 载荷 | 256B、512B、1024B |
| 每轮时长 | 发送 500ms，排空 300ms |
| 轮数 | 每种载荷、每种模式各 3 轮 |

短窗口测试用于观察波动，不等价于长时间稳定性认证。

### 10.13.2 单线程客户端模式

| 载荷 | 轮次 | 发送数 | 全客户端送达数 | 送达率 | P99 间隔 | 业务吞吐 |
|---:|---:|---:|---:|---:|---:|---:|
| 256B | 1 | 1190 | 1190 | 100.0% | 72321µs | 0.61 MB/s |
| 256B | 2 | 1155 | 1155 | 100.0% | 49397µs | 0.59 MB/s |
| 256B | 3 | 1295 | 1225 | 94.6% | 100781µs | 0.63 MB/s |
| 512B | 1 | 1155 | 973 | 84.2% | 59263µs | 1.00 MB/s |
| 512B | 2 | 1190 | 973 | 81.8% | 67198µs | 1.00 MB/s |
| 512B | 3 | 1190 | 973 | 81.8% | 60926µs | 1.00 MB/s |
| 1KB | 1 | 1155 | 708 | 61.3% | 47558µs | 1.45 MB/s |
| 1KB | 2 | 1225 | 766 | 62.5% | 48893µs | 1.57 MB/s |
| 1KB | 3 | 1190 | 708 | 59.5% | 46485µs | 1.45 MB/s |

单线程客户端模式下，35 客户端仅 256B 有 2/3 轮达到 100%；512B 与 1KB 均不能稳定必达。

### 10.13.3 多线程 pacing 模式

| 载荷 | 轮次 | 发送数 | 全客户端送达数 | 送达率 | P99 间隔 | 业务吞吐 |
|---:|---:|---:|---:|---:|---:|---:|
| 256B | 1 | 1101 | 1101 | 100.0% | 19322µs | 0.56 MB/s |
| 256B | 2 | 1087 | 1082 | 99.5% | 17854µs | 0.55 MB/s |
| 256B | 3 | 1101 | 1101 | 100.0% | 17480µs | 0.56 MB/s |
| 512B | 1 | 1084 | 1074 | 99.1% | 19265µs | 1.10 MB/s |
| 512B | 2 | 1067 | 1067 | 100.0% | 20081µs | 1.09 MB/s |
| 512B | 3 | 1065 | 1057 | 99.2% | 24620µs | 1.08 MB/s |
| 1KB | 1 | 1047 | 830 | 79.3% | 24778µs | 1.70 MB/s |
| 1KB | 2 | 1097 | 1097 | 100.0% | 18568µs | 2.25 MB/s |
| 1KB | 3 | 1064 | 931 | 87.5% | 25117µs | 1.91 MB/s |

### 10.13.4 结论

1. **256B** 是 35 客户端下最接近稳定必达的载荷；多线程模式下 2/3 轮 100%，另 1 轮 99.5%。
2. **512B** 在多线程模式下可达约 99.1%~100%，但不能保证每轮严格 100%；适合作为“实用上限”，不适合作为严格必达承诺。
3. **1KB** 在 35 客户端下波动显著，多线程模式为 79.3%~100%，单线程模式约 59.5%~62.5%，不建议作为 35 客户端锁定配置。
4. 交付口径建议：
   - 严格必达：35 客户端 + 15ms + 8 shard + 256B；
   - 近必达实用配置：35 客户端 + 15ms + 8 shard + 512B；
   - 1KB：需要降低客户端上限或继续扩展接收/解码/路由分片。

## 10.14 25ms 间隔稳定性测算

本节在锁定的 35 客户端上限下，将发送间隔从 15ms 放宽到 25ms，分别测试 256B、512B、1KB 载荷，每种载荷 3 轮。

### 10.14.1 稳定性口径

| 指标 | 定义 |
|---|---|
| 送达稳定性 | 3 轮中最低送达率；100% 表示 3 轮均全客户端送达 |
| 时序稳定性 | 平均实际间隔与目标 25ms 的偏差，以及 P99 间隔范围 |
| 吞吐 | 3 轮平均业务载荷吞吐 |

测试条件：MinGW Release、35 客户端、8 I/O shard、发送 500ms、排空 300ms，每载荷 3 轮。

### 10.14.2 单线程客户端模式

| 载荷 | 三轮送达率 | 平均实际间隔 | P99 范围 | 平均业务吞吐 |
|---:|---|---:|---:|---:|
| 256B | 100% / 100% / 100% | 25426µs | 49067~54854µs | 0.37 MB/s |
| 512B | 100% / 95.1% / 100% | 25519µs | 48817~92969µs | 0.75 MB/s |
| 1KB | 69.4% / 86.9% / 82.2% | 25357µs | 53366~68659µs | 1.21 MB/s |

结论：单线程模式下，256B 稳定；512B 有偶发抖动；1KB 不满足稳定性要求。

### 10.14.3 多线程 pacing 模式

| 载荷 | 三轮送达率 | 平均实际间隔 | P99 范围 | 平均业务吞吐 |
|---:|---|---:|---:|---:|
| 256B | 100% / 100% / 100% | 28033µs | 33032~33560µs | 0.30 MB/s |
| 512B | 100% / 100% / 100% | 28028µs | 33057~34319µs | 0.59 MB/s |
| 1KB | 100% / 100% / 100% | 27994µs | 33164~33620µs | 1.18 MB/s |

结论：多线程 pacing 模式下，三种载荷均连续 3 轮 100% 送达，送达稳定性最好；但平均实际间隔约为 28ms，比目标 25ms 高约 12%，这是客户端线程 pacing 开销带来的代价。

### 10.14.4 25ms 与 15ms 对比

| 对比项 | 15ms | 25ms |
|---|---|---|
| 理论消息速率降幅 | 基线 | 约降低 40% |
| 单线程 256B | 2/3 轮 100% | 3/3 轮 100% |
| 单线程 512B | 约 81.8%~84.2% | 2/3 轮 100%，1 轮 95.1% |
| 单线程 1KB | 约 59.5%~62.5% | 约 69.4%~86.9% |
| 多线程 256B | 2/3 轮 100% | 3/3 轮 100% |
| 多线程 512B | 约 99.1%~100% | 3/3 轮 100% |
| 多线程 1KB | 79.3%~100% | 3/3 轮 100% |

### 10.14.5 交付口径

1. **送达优先**：35 客户端 + 25ms + 8 shard + 多线程 pacing，256B/512B/1KB 均可作为稳定配置。
2. **严格 25ms 时序优先**：选择单线程客户端 + 256B；其平均间隔约 25.4ms，但 P99 抖动仍高于多线程模式。
3. **不推荐**：单线程 + 1KB，稳定性不足。
4. 25ms 相比 15ms 将负载降低约 40%，使多线程模式在 1KB 下也从波动变为稳定。

## 10.15 客户端收发解耦与 pacing 改进

本版本落实客户端侧改进：`FR-043`。

### 10.15.1 实现内容

| 项目 | 改动 |
|---|---|
| 接收路径 | UDP 回调只复制 datagram 并入队，不再在回调中解码和业务处理 |
| 处理线程 | `LocalClient` 新增独立接收处理线程，负责解码、去重、ACK/NACK 与业务回调 |
| 队列容量 | 默认 4096；溢出时丢弃并记为 `receive_queue_overflow` |
| 生命周期 | 析构时通知并 join 处理线程，确保回调不会悬挂 |
| 连接状态 | `connected_` 改为原子变量 |
| 优先权状态 | `PriorityClient` 相关访问加互斥保护 |
| pacing | 多线程压力工具改为 1ms tick + 单调时钟截止时间 `nextSendUs` |
| 补偿策略 | 超时后只补发到当前截止时间，避免长时间落后时突发 |

曾尝试 4ms pacing tick，实测平均间隔约 26.4ms、P99 约 76ms，效果不如 1ms tick，因此保留 1ms tick。

### 10.15.2 改进后 25ms / 35 客户端复测

| 载荷 | 三轮送达率 | 平均实际间隔 | P99 范围 | 对比改进前 |
|---:|---|---:|---:|---|
| 256B | 100% / 100% / 100% | 25.37~25.61ms | 40.4~48.1ms | 平均间隔从约 28ms 改善到约 25.5ms |
| 512B | 100% / 100% / 100% | 25.61~25.96ms | 42.5~59.8ms | 送达稳定，平均间隔更接近目标 |
| 1KB | 99.6% / 100% / 100% | 25.29~25.65ms | 40.6~59.6ms | 平均间隔改善，但首轮出现 3 个接收缺失 |

### 10.15.3 结论

1. 单调时钟截止时间显著改善平均 pacing 精度：多线程模式从约 28ms 降至约 25.3~25.9ms。
2. 接收处理线程降低了 UDP 回调中的工作，但短窗测试中 P99 反而升高到约 40~60ms，说明线程间队列与调度成为新的抖动来源。
3. 256B/512B 仍保持 3/3 轮 100% 送达；1KB 在短窗中有 1 轮 99.6%，尚不能认为严格稳定。
4. 后续应继续优化：
   - 多个客户端共享 worker，而不是每客户端一个处理线程；
   - 批量入队与批量处理；
   - 批量 ACK/NACK；
   - 处理线程优先级和队列水位控制。

MinGW 与 MSVC 全量编译通过，`SharePanelCoreTests` 全部通过。

## 10.16 TCP 同条件全广播压测

本节落实 `FR-044`，回答“如果把通信协议换成 TCP，在相同 35 客户端条件下结果如何”。测试使用新增的 `SharePanelLoadProbeTcp`，直接基于当前 `TcpServerChannel` / `TcpClientChannel` 做服务端全量广播。

### 10.16.1 测试口径与实现边界

| 项目 | 值 |
|---|---|
| 构建 | MinGW 13.1.0 + Qt 6.12.0 `mingw_64`，`Release` |
| 工具 | `SharePanelLoadProbeTcp` |
| 通道 | `TcpServerChannel` 收到客户端帧后向全部 TCP 客户端广播 |
| 帧格式 | 4 字节大端长度前缀 + payload |
| 客户端数 | 35 |
| 间隔 | 15000µs、25000µs |
| 载荷 | 256B、512B、1024B |
| 每轮时长 | 发送 3000ms，排空 1500ms |
| 轮数 | 每种载荷、每种间隔各 3 轮 |
| 判定 | `delivery_rate` 与 `reception_rate` 为 100%，缺失/重复/损坏/乱序均为 0 |

注意：本测试不是把 UDP 协议栈的 `ProtocolCodec`、ACK/NACK 与 8 个发送 shard 原样搬到 TCP 上，而是对当前 TCP 通道的原始 fanout 能力做同条件压测。工具本身把客户端数限制为 35；`TcpServerChannel` 当前尚未实现 `LocalServer::kMaxClientCount` 对应的服务端准入与拒绝。吞吐统计只计业务 payload，不含 4 字节帧头与 TCP/IP 头部。

### 10.16.2 15ms / 35 客户端实测数据

| 载荷 | 三轮送达率 | 发送数范围 | 平均实际间隔 | P99 间隔 | 平均业务吞吐 |
|---:|---|---:|---:|---:|---:|
| 256B | 100% / 100% / 100% | 5633~5841 | 16.76~16.89ms | 33.66~40.75ms | 0.468 MB/s |
| 512B | 100% / 100% / 100% | 5744~5838 | 16.52~16.57ms | 32.01~41.91ms | 0.944 MB/s |
| 1KB | 100% / 100% / 100% | 5671~6023 | 16.52~16.75ms | 36.07~39.07ms | 1.893 MB/s |

三轮的缺失、重复、损坏、乱序、连接失败与发送失败均为 0。

### 10.16.3 25ms / 35 客户端实测数据

| 载荷 | 三轮送达率 | 发送数范围 | 平均实际间隔 | P99 间隔 | 平均业务吞吐 |
|---:|---|---:|---:|---:|---:|
| 256B | 100% / 100% / 100% | 3717~3801 | 26.05~26.24ms | 49.08~53.95ms | 0.307 MB/s |
| 512B | 100% / 100% / 100% | 3859~3924 | 25.98~26.31ms | 46.66~57.94ms | 0.633 MB/s |
| 1KB | 100% / 100% / 100% | 3838~3895 | 25.99~26.84ms | 52.17~59.55ms | 1.260 MB/s |

三轮的缺失、重复、损坏、乱序、连接失败与发送失败均为 0。MSVC Debug 构建按同一矩阵复跑，18/18 轮同样达到 100% 送达。

### 10.16.4 与 UDP 对照

| 对比项 | UDP 15ms | TCP 15ms | UDP 25ms（客户端改进后） | TCP 25ms |
|---|---|---|---|---|
| 256B | 多线程 2/3 轮 100%，1 轮 99.5% | 3/3 轮 100% | 3/3 轮 100% | 3/3 轮 100% |
| 512B | 多线程 99.1%~100% | 3/3 轮 100% | 3/3 轮 100% | 3/3 轮 100% |
| 1KB | 多线程 79.3%~100% | 3/3 轮 100% | 2/3 轮 100%，1 轮 99.6% | 3/3 轮 100% |
| 时序抖动 | P99 约 17~25ms | P99 约 32~42ms | P99 约 40~60ms | P99 约 47~60ms |

### 10.16.5 结论

1. 在短窗压测口径下，TCP 全广播在 35 客户端、15ms/25ms、256B/512B/1KB 的 18 个组合中全部达到 100% 全客户端送达，未出现缺失、重复、损坏或乱序。
2. TCP 的主要收益是可靠性确定：它消除了 UDP 在 15ms/512B、15ms/1KB 以及 25ms/1KB 下观察到的偶发缺失。
3. TCP 并不自动带来更低的时序抖动。15ms 配置下平均实际间隔约 16.5~16.9ms、P99 约 32~42ms；25ms 配置下平均约 26.0~26.8ms、P99 约 47~60ms。可靠性提高的代价是连接缓冲与服务端顺序 fanout。
4. 本节数据对应加固前的 TCP 全广播基线；其中暴露的 35 客户端准入、显式拒绝、逐 socket 写队列、慢客户端隔离与加长窗口复测已在 `10.17` 补齐。
5. 交付口径不能外推为“TCP 下 30ms 以内全达标”。本次只能确认已测的 15ms 与 25ms 两个点；若需要 30ms 或连续区间承诺，必须按目标间隔补测。

## 10.17 TCP 准入、拒绝与背压加固

本节落实 `FR-045`，把 `10.16` 中列出的 TCP 剩余工程项推进完成：统一 35 客户端上限、显式拒绝、逐 socket 写队列、慢客户端隔离和加长窗口复测。

### 10.17.1 实现内容

| 项目 | 改动 |
|---|---|
| 统一上限 | 在 `MessageHeader.h` 增加共享常量 `kMaxClientCount = 35`，UDP `LocalServer` 与 TCP `TcpServerChannel` 都引用同一常量 |
| TCP 准入 | `TcpServerChannel` 默认最多接受 35 个客户端；`setMaxClientCount()` 只能下调，不能上调超过 35 |
| 显式拒绝 | 第 36 个连接收到 TCP 控制帧，原因为 `client_limit_reached`，随后被服务端断开 |
| 客户端状态 | `TcpClientChannel` 识别拒绝帧，提供 `setRejectHandler()`、`connectionRejected()` 与 `rejectionReason()` |
| 写队列 | `broadcast()` 不再在服务端线程顺序 `write()+flush()` 每个 socket，而是把同一帧入队到每个客户端的独立写队列 |
| 批量 flush | 通过事件循环调度批量写入；写缓冲区水位默认 1MB，批量写后主动 `flush()` |
| 慢客户端隔离 | 单客户端写队列默认上限 16384 帧 / 64MB；超过阈值只断开该慢客户端并计数，不影响其他客户端 |
| 可观测性 | 新增 `rejectedConnectionCount()`、`slowClientDisconnectCount()`、`pendingWriteBytes()`，压测工具输出对应统计 |
| 工具联动 | `SharePanelLoadProbeTcp` 收到拒绝后记录 `clients_rejected` 并停止发送 |

### 10.17.2 单元测试

`SharePanelCoreTests` 新增两项 TCP 加固测试：

1. 35 个客户端全部接入后，第 36 个客户端收到 `client_limit_reached` 拒绝帧；客户端 `connectionRejected()` 为 true；服务端仍保持 35 个连接，`rejectedConnectionCount()` 为 1。
2. 将单客户端帧队列上限设为 1 后连续广播两帧，服务端判定该客户端为慢客户端并断开，`slowClientDisconnectCount()` 大于等于 1。

验证结果：

- MSVC Debug：`SharePanelCoreTests` 1/1 通过。
- MinGW Release：`SharePanelCoreTests` 1/1 通过。
- 单元测试入口补充 `QCoreApplication`，消除了 Debug 下 Qt Network 静态对象断言。

### 10.17.3 加长窗口复测

测试条件：MinGW Release，35 客户端，发送 10000ms，排空 2000ms，载荷 512B/1KB，间隔 15ms/25ms。

| 载荷 | 间隔 | 发送数 | 送达率 | 平均实际间隔 | P99 间隔 | 业务吞吐 | 拒绝 | 慢客户端断开 |
|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 512B | 15ms | 19259 | 100.0% | 16.61ms | 33.90ms | 0.940 MB/s | 0 | 0 |
| 1KB | 15ms | 19152 | 100.0% | 16.67ms | 36.95ms | 1.870 MB/s | 0 | 0 |
| 1KB | 25ms | 12133 | 100.0% | 26.19ms | 49.57ms | 1.186 MB/s | 0 | 0 |

三轮加长窗口中，缺失、重复、损坏、乱序、连接失败、发送失败和剩余写队列字节均为 0。

### 10.17.4 结论

1. TCP 通道的 35 客户端准入与显式拒绝已与 UDP 口径统一，超限连接不再静默接入。
2. 逐 socket 写队列和慢客户端隔离已落地；正常 35 客户端高扇出下不会误触发，显式低阈值测试可稳定触发隔离。
3. 加固后没有引入送达回退：512B/15ms、1KB/15ms、1KB/25ms 的加长窗口均为 100% 全客户端送达。
4. TCP 交付口径仍限定为已测间隔和已测窗口；不据此承诺“30ms 以内连续区间全达标”。
5. 双构建与单元测试通过；MSVC Debug 下的 Qt `QCoreApplication` 运行时断言也已修复。

## 10.18 长时稳定性选型结论

本节落实 `FR-046`。在最终确定方案前，使用 3 分钟发送窗口对 TCP 加固方案与 UDP 当前最优方案做同条件对照。最坏载荷统一选择 1KB，客户端数锁定 35。

### 10.18.1 测试条件

| 项目 | 值 |
|---|---|
| 构建 | MinGW 13.1.0 + Qt 6.12.0 `mingw_64`，`Release` |
| 客户端数 | 35 |
| 载荷 | 1024B |
| 发送窗口 | 180000ms |
| 排空窗口 | 5000ms |
| UDP 配置 | `SharePanelLoadProbeMT`，8 I/O shard，25ms |
| TCP 配置 | `SharePanelLoadProbeTcp`，加固后通道，15ms / 25ms |

首次 3 分钟 TCP 15ms/1KB 测试在加固前一轮写队列参数下出现慢客户端误判，暴露出仅依赖 `bytesWritten` 驱动 flush 的不足。随后 TCP 服务端增加 1ms 定时 flush，并以 60 秒窗口先行验证通过，再完成正式 3 分钟复测。

### 10.18.2 3 分钟实测数据

| 方案 | 间隔 | 发送数 | 全客户端送达数 | 精确送达率 | 缺失接收 | 平均实际间隔 | P99 间隔 | 业务吞吐 |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| TCP 加固 | 15ms | 367417 | 367417 | 100.000% | 0 | 17.14ms | 35.72ms | 1.993 MB/s |
| TCP 加固 | 25ms | 244172 | 244172 | 100.000% | 0 | 25.80ms | 45.71ms | 1.325 MB/s |
| UDP 8 shard | 25ms | 205354 | 205293 | 99.970% | 80 | 26.30ms | 48.12ms | 1.114 MB/s |

重复、损坏、乱序、连接失败与发送失败均为 0。UDP 的 `delivery_rate` 在工具中按 3 位小数打印为 `1.000`，按计数精确计算为 `205293 / 205354 = 99.970%`。

### 10.18.3 最佳方案

1. **最佳方案选择 TCP 加固通道。** 在 35 客户端、1KB、3 分钟窗口下，TCP 15ms 与 25ms 均达到严格 100% 全客户端送达，无缺失；UDP 25ms 仍有 61 条消息未送达全部客户端、80 个接收缺失。
2. **推荐运行点：TCP 15ms / 1KB。** 它同时具有最高吞吐、最低 P99 和严格 100% 送达：约 `1.993 MB/s`、P99 `35.72ms`。若希望进一步降低总线负载，可选 TCP 25ms / 1KB，吞吐降为约 `1.325 MB/s`，但仍保持 100% 送达。
3. TCP 15ms 的平均实际间隔为 `17.14ms`，高于配置值 15ms，但仍低于 30ms；选型依据是交付稳定性优先，而不是把 15ms 解释为严格实时周期保证。
4. UDP 仍可作为既有 UDP 协议栈的兼容路径，但在 35 客户端、1KB、3 分钟窗口下不再作为最佳方案。
5. 交付边界保持不变：本次可以承诺已测的 15ms 与 25ms 点；不外推为“30ms 以内所有连续间隔均达标”。

## 10.19 SDK 组件化交付

本节落实 `FR-047`。现有代码已封装为独立 SDK 目标 `SharePanelSdk`，并补充完整使用说明书与可运行示例。

### 10.19.1 交付内容

| 项目 | 内容 |
|---|---|
| SDK 目标 | `SharePanelSdk` 静态库，PUBLIC 链接 `SharePanelNet`、`SharePanelCore`、`Qt6::Core`、`Qt6::Network` |
| 统一入口 | `include/SharePanel/SDK/SharePanelSdk.h` |
| 门面 API | `SharePanelSdk`、`ServerHandle`、`ClientHandle`、`TcpServerHandle`、`TcpClientHandle` |
| 返回值 | `Result` + `Status`，配套 `statusName()` |
| 配置结构 | `UdpServerOptions`、`UdpClientOptions`、`TcpServerOptions`、`TcpClientOptions` |
| 观测结构 | `MetricsSnapshot`、`TcpServerStats` |
| 安装导出 | `SharePanelSdk` 已加入 `SharePanelTargets` 导出 |
| 使用说明书 | `docs/SDK_USAGE.md` |
| 示例 | `examples/sdk/` 下四个可运行示例 |

### 10.19.2 典型场景

| 示例目标 | 场景 |
|---|---|
| `sdk_udp_unicast` | UDP 服务端 + 两个客户端 + 单播发送与接收 |
| `sdk_udp_broadcast` | 完整消息编码/解码往返 + UDP 广播 |
| `sdk_tcp_fanout` | TCP 服务端全广播、两个客户端接入、发送与广播 |
| `sdk_tcp_limit` | 下调 TCP 最大连接数，演示显式拒绝与状态查询 |

### 10.19.3 验证结果

1. MSVC Debug：`SharePanelSdk` 与四个示例全部编译通过。
2. 四个示例均实际运行并输出预期结果：
   - UDP 单播客户端收到 `hello from alice`；
   - UDP 广播三个客户端均收到广播载荷；
   - TCP fanout 服务端收到后广播，客户端收到相同载荷；
   - TCP 第三个连接收到 `client_limit_reached`，服务端连接数保持 2。
3. 修复 SDK 示例暴露的 `LocalServer` 发送 shard 退出问题：停止 shard 时不再跨线程 `moveToThread()`，避免 Qt Debug 断言和退出挂起。
4. `UdpClientOptions::scopeIds` 为空时，SDK 自动使用 `{clientId}` 作为接收作用域，简化基础接入。

## 10.20 SDK 统一日志出口

本节落实 `FR-048`，满足二次集成时只接一个日志出口的要求。

### 10.20.1 接口

| 接口 | 说明 |
|---|---|
| `SharePanelSdk::setLogSink(LogSink)` | 注册或清空全局日志出口 |
| `LogSink` | `void(LogLevel, component, message)` 回调 |
| `LogLevel` | `Debug` / `Info` / `Warning` / `Error` |
| `logLevelName(LogLevel)` | 日志级别稳定英文字符串 |

### 10.20.2 路由范围

统一出口接收：

- UDP 服务端与客户端运行日志，级别 `Info`；
- TCP socket、帧长度、背压等错误，级别 `Error`；
- UDP/TCP 连接拒绝，级别 `Warning`；
- SDK `Result` 同步失败，级别 `Error`；
- 消息编码/解码失败，级别 `Error`。

原有 `options.logHandler`、`options.errorHandler`、`options.rejectHandler` 仍会在统一出口之后继续调用，保证已有集成代码兼容。

### 10.20.3 验证结果

1. MSVC Debug 全量构建通过，`SharePanelSdk` 与五个示例全部编译通过。
2. 新增示例 `sdk_unified_log`，只注册一个 `setLogSink()` 回调即可收到服务端拒绝错误和客户端拒绝告警。
3. 实测输出：

```text
[ERROR][TcpServer] client_limit_reached
[WARN][TcpClient] connection rejected: client_limit_reached
summary clients=1 rejected=1
```

4. `SDK_USAGE.md` 已补充统一出口说明、路由表和完整示例。

## 10.21 UDP 心跳保活接口

本节落实 `FR-049`。

### 10.21.1 实现内容

| 项目 | 内容 |
|---|---|
| 客户端接口 | `setHeartbeatOptions()`、`setHeartbeatHandler()`、`sendHeartbeatNow()`、`heartbeatState()` |
| 配置 | `enabled`、`intervalMs`、`timeoutMultiplier`、`payload`、`replySuffix` |
| 间隔约束 | `intervalMs` 默认 15000ms，低于 15000ms 自动提升到 15000ms |
| 触发条件 | 距最近一次业务数据发送超过 `intervalMs` 时发送；业务数据发送成功后重置空闲计时 |
| 服务端回应 | 收到带 `FlagControl` 的心跳后，在用户载荷尾部追加 2 字节后缀并返回 |
| 默认后缀 | ASCII `!!`，可通过 `setHeartbeatReplySuffix()` 修改 |
| 状态识别 | 回应后清空 missed；连续未回应达到 `timeoutMultiplier` 触发 `Timeout` 回调 |
| SDK 暴露 | `UdpClientOptions::heartbeat`、`HeartbeatHandler`、`HeartbeatState` 与服务端心跳配置 |

注册连接使用的初始 Heartbeat 不带 `FlagControl`，服务端不会把它当作业务心跳回应，避免误触发用户回调。

### 10.21.2 验证结果

1. 新增 `testHeartbeatReply`：验证 50ms 间隔心跳可收到服务端回应、后缀被剥离、用户载荷一致、missed 清零且 `heartbeatAlive()` 为 true。
2. 新增 `sdk_heartbeat` 示例：200ms 空闲心跳，服务端追加 `!!` 返回。
3. 实测输出示例：

```text
heartbeat reply payload=ping rttUs=2096 missed=0
heartbeat reply payload=ping rttUs=2341 missed=0
heartbeat enabled=true alive=true missed=0
```

4. 修复心跳线程等待条件反向导致不发送的问题，以及注册心跳误触发用户回调的问题。
5. 修复 UDP 发送 shard 停止时在主线程删除仍属于工作线程的 `QObject`，避免 Qt Debug 下 `QCoreApplication::sendEvent` 断言和退出挂起；现在 shard 在自身线程内执行 `shutdownAndDestroy()`。
6. `SDK_USAGE.md` 已补充心跳配置、参数表、回调说明和完整示例。

## 10.22 带心跳稳定性测试

本节落实 `FR-050`。`SharePanelLoadProbeMT` 新增以下参数，使心跳只在业务空闲窗口内触发：

| 参数 | 说明 |
|---|---|
| `--heartbeat 1` | 启用心跳 |
| `--heartbeat-interval-ms` | 心跳间隔，最小 15000ms |
| `--heartbeat-timeout-multiplier` | 连续未回应心跳超时倍数 |
| `--business-window-ms` | 每个周期的业务发送窗口 |
| `--heartbeat-idle-ms` | 每个周期的业务空闲窗口，心跳在该窗口内触发 |

### 10.22.1 测试结果

心跳默认间隔与最小间隔均为 15000ms。压测工具会把低于 15000ms 的配置自动提升到 15000ms，并保证空闲窗口不小于一个心跳周期。

| 场景 | 时长 | 业务载荷 | 间隔 | 心跳间隔 | 空闲窗口 | 业务发送 | 全客户端送达 | 精确送达率 | 心跳回应 | 心跳超时 | 最大 missed | 平均心跳 RTT |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 连续交替窗口 | 45s | 1KB | 25ms | 15000ms | 20000ms | 3416 | 3416 | 100.000% | 74 | 0 | 0 | 5.00ms |

测试配置：35 客户端、8 I/O shard、业务窗口 1000ms、超时倍数 3、服务端后缀 `!!`。

### 10.22.2 结论

1. 心跳在 15 秒最小间隔约束下稳定触发，45 秒窗口共收到 74 次心跳回应。
2. 心跳超时为 0，最大 missed 为 0，说明服务端心跳回应稳定。
3. 心跳平均 RTT 约 5ms，未观察到心跳路径异常。
4. 业务窗口内的 `25ms/1KB` 达到 100% 全客户端送达、0 缺失、0 乱序。
5. 带心跳测试的发送间隔 P99 会包含设计中的长空闲窗口，不应误读为网络抖动。

## 10.23 载荷数据集编解码器

本节落实 `FR-051`。编解码器只处理业务负荷数据集，不处理 UDP/TCP 协议帧或网络头部，因而可供二次集成者定义自己的通讯格式。

### 10.23.1 接口与默认实现

1. 接口：`IBusinessPayloadCodec`，SDK 别名为 `PayloadDatasetCodec`。
2. 默认实现：`BusinessPayloadCodec`，SDK 别名为 `DefaultPayloadDatasetCodec`。
3. 数据模型：`BusinessPayload` 由 `PayloadHeader` 与多个 `PayloadSection` 组成，SDK 别名分别为 `PayloadDataset`、`PayloadDatasetHeader`、`PayloadDatasetSection`。
4. 默认线路格式为 28 字节数据集头、8 字节段头、段值序列，并带 CRC32C 校验。

接口方法：

| 方法 | 作用 |
|---|---|
| `encode` / `decode` | 完整数据集线路格式编解码 |
| `encodeSections` / `decodeSections` | 仅段序列编解码，便于使用者自定义外层封装 |

### 10.23.2 SDK 接入方式

1. `UdpServerOptions::payloadCodec` 与 `UdpClientOptions::payloadCodec` 可注入使用者实现的编解码器。
2. `SharePanelSdk` 构造 `ProtocolCodec` 后调用 `setBusinessPayloadCodec()`；未注入时仍使用默认实现。
3. 新增 `ClientHandle::publish(const PayloadDataset&, ...)` 与 `ClientHandle::sendWithPriority(const PayloadDataset&, ...)`，允许直接发送多段数据集。
4. 原 `publish(const Bytes&, ...)` 保持不变，内部仍包装为单个 `Body` 段。
5. `SharePanelSdk::makePayloadDataset()` 与 `makeDefaultPayloadDatasetCodec()` 提供 SDK 层构造入口。

### 10.23.3 验证结果

1. `testBusinessPayloadCodec()` 验证默认实现的完整数据集编解码、段序列编解码与头部损坏检测。
2. `testCustomPayloadDatasetCodec()` 定义 `SPC1` 前缀编解码器，注入 `ProtocolCodec` 后验证自定义线路字节可被正确解码。
3. `sdk_payload_codec` 示例同时给服务端和客户端注入同一前缀编解码器，并发送含 `Meta` 与 `Body` 两个段的数据集。
4. MSVC Debug 全量构建通过；`SharePanelCoreTests` 通过；示例输出 `server received dataset body=custom wire format`。

## 10.24 SDK 发送队列

本节落实 `FR-052`。发送队列用于把重复、延迟和间隔发送纳入 SDK 内部管理，避免二次集成者自行创建定时器、线程或睡眠循环。

### 10.24.1 接口与实例

1. 接口：`ISendQueue`。
2. 默认实现：`SendQueue`，通过内部工作线程和条件变量调度。
3. 实例来源：`ClientHandle::sendQueue()`；每个 UDP 客户端句柄持有一个实例，创建后自动启动。
4. 入队重载：`Bytes`、`std::string`、`PayloadDataset`。
5. 控制接口：`start()`、`stop()`、`pause()`、`resume()`、`clear()`、`cancel(taskId)`、`stats()`。

策略参数：

| 参数 | 说明 |
|---|---|
| `count` | 发送次数；`0` 表示持续发送直到取消或清空 |
| `intervalMs` | 相邻两次发送的间隔 |
| `delayMs` | 首帧发送前的延迟 |

### 10.24.2 行为约定

1. 队列按 FIFO 串行处理任务，前一个任务完成后才调度下一个任务。
2. 队列消息最终调用 `LocalClient::sendPayload()`，因此会计入业务发送并抑制心跳空闲计时。
3. `pause()` 保留任务，`clear()` 删除任务，`disconnect()` 会同时停止并清空队列。
4. `enqueue()` 返回任务 ID；返回 `0` 表示失败。
5. 统计包含 `enqueued`、`sent`、`failed`、`cancelled`、`pending` 与当前状态。

### 10.24.3 验证结果

1. `runSendQueueTests()` 验证指定次数发送、间隔下限、暂停/恢复与取消行为。
2. `sdk_send_queue` 示例以 5 次、300ms 间隔演示队列发送，并输出队列统计。
3. 用户场景可直接使用 `enqueue(payload, {100, 3000, 0})` 完成“100 次、每 3 秒一次”的发送，无需外部循环控制。
4. MSVC Debug 全量构建通过；`SharePanelCoreTests` 通过。

## 10.25 TCP 心跳保活

本节落实 `FR-053`。此前心跳仅存在于 UDP 协议栈，本次为 TCP 通道补齐应用层保活和连接识别。

### 10.25.1 控制帧格式

TCP 心跳在 `TcpFrame` 的 payload 内使用独立魔数，避免与业务帧混淆：

| 类型 | 格式 |
|---|---|
| 心跳请求 | `SHBQ` + 使用者自定义 payload |
| 心跳回应 | `SHBP` + 原始 payload + 后缀 |

默认后缀为 `!!`，可通过服务端 options 和句柄修改。客户端校验后缀后剥离，再把原始 payload 回调给使用者。

### 10.25.2 接口与行为

1. 底层 `TcpClientChannel` 新增 `TcpHeartbeatOptions`、`TcpHeartbeatStatus`、`TcpHeartbeatHandler`、`TcpHeartbeatState`。
2. 底层 `TcpServerChannel` 新增 `setHeartbeatReplyEnabled()`、`setHeartbeatReplySuffix()` 及对应 getter。
3. SDK 的 `TcpClientOptions`、`TcpServerOptions` 与 UDP 共用 `HeartbeatOptions`、`HeartbeatHandler`、`HeartbeatState` 类型，由 `SharePanelSdk.cpp` 做类型转换。
4. SDK 句柄新增 TCP 心跳配置、手动发送和状态查询接口。
5. 自动心跳由 `QTimer` 在客户端线程内调度；业务 `send()` 会刷新空闲计时。
6. 默认与最小间隔均为 15000ms，低于最小值时自动提升。
7. 心跳帧不会进入使用者的 `TcpDataHandler`；`close()` 会停止心跳定时器。

### 10.25.3 验证结果

1. `testTcpHeartbeatReply()` 验证服务端回包、后缀剥离、RTT、missed、alive 状态，以及心跳不进入业务回调。
2. `sdk_tcp_heartbeat` 示例通过 `sendHeartbeatNow()` 在 300ms 间隔下演示短时效果，并输出 TCP 心跳状态。
3. MSVC Debug 全量构建通过；`SharePanelCoreTests` 通过。

## 10.26 SDK MQTT 客户端与服务端

本节落实 `FR-054`。MQTT 接入遵循现有云传输分层，不新增平行协议栈：

```text
SDK MqttClientHandle / MqttServerHandle
  -> ICloudTransport / MqttCloudTransport
  -> CloudEnvelope 编码与解码
  -> broker 上的 topic 发布/订阅
```

### 10.26.1 SDK 接口

1. `MqttOptions` 统一配置 `brokerUri`、`clientId`、`topic`、`subscribeTopic`、`timeoutMs`、`enableTls`。
2. `MqttClientOptions` 与 `MqttServerOptions` 是 `MqttOptions` 的别名。
3. `MqttClientHandle` 与 `MqttServerHandle` 是 `MqttHandle` 的别名；MQTT 是 broker 中转模型，客户端/服务端共享发布、订阅和统计能力。
4. `SharePanelSdk::connectMqttClient()` 和 `startMqttServer()` 分别创建客户端/服务端端点。
5. 句柄提供 `setDataHandler()`、`publish()`、`stats()`、`healthy()`、`close()`、`raw()`。
6. `MqttStats` 记录发布数、接收数、字节数、解码失败数、健康状态和连接时延。

### 10.26.2 关键修正

1. `MqttCloudTransport::connect()` 的 CONNECT 报文补齐协议名长度字段，解决 Mosquitto 直接断开连接的问题。
2. `MqttCloudTransport::onReadyRead()` 从剩余长度字段开始解析 PUBLISH，修复 received 始终为 0 的问题。
3. CONNECT 握手期间不允许 `readyRead` 提前消费 CONNACK。
4. MQTT 发布统一使用 `CloudTransportConfig::topic`，不再把 `envelopeId` 当作 topic。
5. SDK 发布内容使用 `CloudEnvelope` 封装，订阅端先解码信封再回调业务 payload。

### 10.26.3 设计符合性结论

1. 符合现有 `ICloudTransport` 抽象：MQTT 只是 `CloudProtocol::Mqtt` 的具体传输实现。
2. 符合现有信封模型：云端消息仍使用 `CloudEnvelope` 统一携带版本、类型和 CRC。
3. 符合 SDK 门面风格：使用者只接触 options、handle、Result 和 stats，不直接处理 MQTT 报文。
4. 当前底层支持 MQTT 3.1.1 QoS 0 与 QoS 1；QoS 2、持久会话和共享订阅不在本版本范围。
5. QoS 1 已具备 ACK、in-flight 窗口、持久化重投、退避重试与背压拒绝，满足必达型设计的基本条件。

### 10.26.4 MinGW 构建与密度验证

按用户要求，本轮不使用 MSVC，改用 Qt MinGW：

- Qt：`C:/Qt/6.12.0/mingw_64`
- 编译器：`C:/Qt/Tools/mingw1310_64`
- 生成器：`MinGW Makefiles`
- 全量构建通过；`ctest --test-dir build-mingw` 为 `1/1` 通过。

新增 `SharePanelLoadProbeMqtt`，本机 Mosquitto `127.0.0.1:1883` 实测：

| 场景 | 数量 | payload | 发送 | 接收 | 丢失 | 送达率 | 平均时延 | 速率 |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| 5ms 间隔，QoS1 窗口 64 | 500 | 256B | 500 | 500 | 0 | 100% | 约 1.57ms | 约 66.8 msg/s |
| 突发，QoS1 窗口 64 | 5000 | 256B | 5000 | 5000 | 0 | 100% | 约 49ms | 约 987 msg/s |
| 背压，窗口 1/队列 2 | 50 | 64B | 3 | 3 | 0 | 接受消息 100% | 约 2.15ms | - |

测试命令：

```powershell
$env:PATH = "C:\Qt\6.12.0\mingw_64\bin;C:\Qt\Tools\mingw1310_64\bin;$env:PATH"
.\build-mingw\SharePanelLoadProbeMqtt.exe --qos 1 --count 500 --interval-ms 5 --payload-bytes 256 --drain-ms 5000 --max-in-flight 64 --ack-timeout-ms 1000
.\build-mingw\SharePanelLoadProbeMqtt.exe --qos 1 --count 50 --interval-ms 0 --payload-bytes 64 --drain-ms 5000 --max-in-flight 1 --max-queued 2 --ack-timeout-ms 200
```

## 10.27 MQTT QoS1 必达机制

本节落实 `FR-055`，在既有 MQTT QoS0 通道上补齐必达能力。

### 10.27.1 协议与状态机

1. QoS1 PUBLISH 固定首字节为 `0x32`，重投时使用 `0x3A` 设置 DUP 标志。
2. PUBLISH 可变头在 topic 后追加 2 字节 packetId。
3. 收到服务端 PUBACK（`0x40`）后按 packetId 删除 in-flight 记录并清理 outbox。
4. 每 100ms 检查一次在途消息；超过 ACK 超时后按指数退避重投，上限 30 秒。
5. 对端不回 PUBACK 时，消息持续保留在 outbox，直到 ACK 或人工清理。

### 10.27.2 窗口、背压与持久化

| 机制 | 实现 |
|---|---|
| in-flight 窗口 | `maxInFlight` 限制未确认消息数 |
| 背压队列 | 窗口满时进入有界 `waiting` 队列 |
| 拒绝 | 窗口和队列都满时返回 `ErrorCode::RateLimited`，SDK 映射为 `Status::Busy` |
| 持久化 | QoS1 消息先写入 `FileOutboxInbox`，PUBACK 后 `remove()` |
| 重连恢复 | `connect()` 成功后 `reloadOutbox()` 并重新进入发送窗口 |
| 去重 | SDK 按 `CloudEnvelope::envelopeId` 去重，避免重投重复回调业务层 |

### 10.27.3 验证结果

1. QoS1 500 条、5ms 间隔：`clientAcked=500`、`retransmitted=0`、`inFlight=0`。
2. 背压场景：`maxInFlight=1`、`maxQueuedPublishes=2`、突发 50 条，接受 3 条、拒绝 47 条，`clientRateLimited=47`。
3. 无 PUBACK 故障注入：1 条 QoS1 消息在 2 秒内重投 3 次，outbox 仍保留 1 条记录。
4. MinGW 全量构建通过；`ctest --test-dir build-mingw` 为 `1/1` 通过。
5. 结论：当前设计已具备“ACK + 窗口 + 持久化重投 + 背压”的必达基础；QoS2、持久会话与共享订阅仍属于后续扩展。

## 10.28 SDK WebSocket 客户端与服务端

本节落实 `FR-056`。WebSocket 作为云通道协议接入，复用 `CloudEnvelope` 封装；服务端基于 Qt 的 `QWebSocketServer`，客户端沿用既有握手和帧编解码实现。

### 10.28.1 SDK 接口

1. `WebSocketOptions` 统一配置 `url`、`topic`、`subscribeTopic`、`timeoutMs`、`maxClients` 和 `maxFrameBytes`。
2. `WebSocketClientOptions` / `WebSocketServerOptions` 是 `WebSocketOptions` 的别名。
3. `WebSocketClientHandle` / `WebSocketServerHandle` 是 `WebSocketHandle` 的别名。
4. `SharePanelSdk::connectWebSocketClient()` 和 `startWebSocketServer()` 创建端点。
5. 句柄提供 `setDataHandler()`、`publish()`、`stats()`、`healthy()`、`clientCount()` 和 `close()`。
6. CMake 增加 `Qt6::WebSockets` 组件，并链接到 `SharePanelNet`、`SharePanelSdk` 和密度探针。

### 10.28.2 关键修正

1. WebSocket 客户端 publish 统一使用配置 topic，不再把 `envelopeId` 当 topic。
2. 客户端握手期间禁止帧解析器提前消费 HTTP 101 响应。
3. 握手等待从阻塞 `waitForReadyRead` 改为事件循环，使同线程服务端可以处理接入。
4. 服务端统一广播收到的应用帧，SDK 句柄只做信封解码和用户回调，避免重复广播。
5. SDK 按 `CloudEnvelope::envelopeId` 去重。

### 10.28.3 35 终端 25ms 验证

新增 `SharePanelLoadProbeWebSocket`，命令：

```powershell
$env:PATH = "C:\Qt\6.12.0\mingw_64\bin;C:\Qt\Tools\mingw1310_64\bin;$env:PATH"
.\build-mingw\SharePanelLoadProbeWebSocket.exe --clients 35 --count 20 --interval-ms 25 --payload-bytes 256 --drain-ms 5000
```

实测结果：

| 指标 | 结果 |
|---|---:|
| 终端数量 | 35，接入 35，拒绝 0 |
| 每终端发送次数 | 20 |
| 配置间隔 | 25ms |
| 实测平均间隔 | 25ms |
| 总发送 | 700，失败 0 |
| 服务端接收 | 700 |
| 每终端接收 | 700 |
| 总接收 | 24500 |
| 送达率 | 100% |
| 解码失败 | 0 |
| 发送速率 | 约 125.8 msg/s |
| 广播接收速率 | 约 4404 msg/s |
| 平均端到端时延 | 约 4.12ms |

发送侧使用绝对 deadline 调度，抵消每轮 35 终端广播造成的节拍漂移，使实测平均间隔回到 25ms。

### 10.28.4 结论

1. 35 个终端并发接入满足。
2. 25ms 平均发送间隔满足。
3. 服务端广播模式下 700 条发送对应 24500 条接收，送达率 100%。
4. WebSocket 接入符合现有 `ICloudTransport + CloudEnvelope + SDK Handle` 设计。
5. 当前仍不支持 WebSocket 分片帧、permessage-deflate 扩展和业务鉴权；如需可继续在现有分层上扩展。

## 10.29 TCP 服务端定向单播

本节落实 `FR-057`。此前 TCP 服务端 `send()` 与 `broadcast()` 等价，只能向所有连接扇出；本次补齐服务端到指定客户端的单播接口。

### 10.29.1 接口与行为

1. 底层：`TcpServerChannel::sendToClient(quint64 clientId, const QByteArray& bytes)`。
2. SDK：`TcpServerHandle::sendTo(std::uint64_t clientId, const Bytes& payload)`。
3. `clientId` 来自服务端 `TcpDataHandler` 的第一个参数，由服务端为每条连接分配，连接断开后失效。
4. 发送时按 `clientId` 查找 socket，复用逐 socket 写队列、`enqueueFrame()` 和背压隔离，不经过广播路径。
5. 目标不存在或连接已断开时底层返回 `false`，SDK 返回 `Status::InvalidArgument`，不会投递给其他客户端。
6. 跨线程调用通过 `BlockingQueuedConnection` 切换回 socket 所属线程，避免跨线程操作 `QTcpSocket`。

### 10.29.2 验证结果

1. `testTcpServerSendToClient()` 验证两台客户端在线时，只有目标客户端收到单播帧，另一台接收为空，且无效 `clientId` 返回失败。
2. `testTcpSdkServerSendTo()` 验证 SDK 句柄按服务端回调中的 `clientId` 定向回包，另一台客户端未收到，且无效目标返回失败状态。
3. `sdk_tcp_unicast` 示例演示来源客户端回包，目标名已加入 `examples/sdk/CMakeLists.txt`。
4. `SDK_USAGE.md` 已补充接口、错误语义、示例清单和预期输出。
5. Qt MinGW 全量构建通过；`ctest --test-dir build-mingw` 为 `1/1` 通过；示例实际输出仅来源客户端收到 `hello tcp unicast`。

## 10.30 分组账号、成员资料与按 GUID 定向发送

本节落实 `FR-058`~`FR-062`。分组功能以 SQLite3 为持久化底座，以管理账号作为逻辑分组 ID，协议层使用唯一数值 `groupCode` 支撑既有报文头；CDN/云通道下通过控制信封和目标 GUID 过滤实现逻辑定向。

### 10.30.1 数据库与分组 ID

1. `groups` 表保存管理账号、唯一分组 ID、显示名、密码盐、密码哈希和迭代次数。
2. `peers` 表保存客户端 GUID、名称、所属分组、传输类型、连接定位信息、在线状态和最后鉴权时间。
3. 创建分组时指定 `groupId = 0` 即自动分配从 1001 开始的最小可用 ID；显式指定 ID 时数据库唯一约束保证不重复。
4. 客户端名称不做分组内唯一约束，GUID 是客户端唯一标识。

### 10.30.2 控制消息与协议覆盖

1. 控制载荷使用 `SPGROUP1\n` 前缀 + JSON，避免与业务报文混淆。
2. 支持 `group.auth.req/resp`、`group.list.req/resp`、`group.send.req/resp` 和 `group.deliver`。
3. UDP/TCP 服务端按连接定位信息直接下发目标客户端。
4. MQTT/WebSocket 服务端在共享 topic 上发布带目标 GUID 的投递消息，客户端按 GUID 过滤；实现逻辑定向发送。
5. 服务端在处理发送前校验来源与目标分组一致，跨分组直接拒绝。

### 10.30.3 SDK 接口

1. `SharePanelSdk::openGroupDatabase()` 返回 `GroupAdminHandle`。
2. `GroupAdminHandle` 提供 `createGroup()`、`listGroups()`、`listClients()`、`close()` 和 `stats()`。
3. `UdpServerOptions`、`TcpServerOptions`、`MqttOptions`、`WebSocketOptions` 增加 `groupServer`。
4. `UdpClientOptions`、`TcpClientOptions`、`MqttOptions`、`WebSocketOptions` 增加 `groupClient`。
5. 客户端句柄统一提供 `requestGroupClients()`、`sendToGroupClient()` 和 `groupAuthState()`。

### 10.30.4 验证结果

1. `group_tests.cpp` 验证自动/显式分组 ID、重复 ID 拒绝、重复名称允许、密码错误拒绝、成员查询、跨分组目标拒绝、控制消息编解码、鉴权/列表/定向投递全链路。
2. `sdk_group_managed_chat` 示例输出自动分组 ID `1001`、两个客户端成功鉴权、成员列表包含 1 个对端、Bob 收到 Alice 的定向消息。
3. Qt MinGW 全量构建通过；`ctest --test-dir build-mingw` 为 `1/1` 通过。

## 10.31 纯转发文件分块传输

本节落实 `FR-063`~`FR-065`。设计参考 `D:/TraeCode/FileServer` 的 v3 协议机制，但不再定义独立文件线协议：每条文件传输消息都是统一的核心 `Data` 消息，分组路由与文件传输控制字段都放在 `BusinessPayload.Meta` 段，文件块放在 `BusinessPayload.Body` 段。服务端只读取 Meta 中的 GUID 路由并转发 Body，不解析文件传输语义、不写文件。

TCP 单帧由 4 字节大端长度和载荷组成，载荷上限由 `TcpClientOptions::maxFrameBytes` / `TcpServerOptions::maxFrameBytes` 控制，默认 16MiB。核心消息自身占用 72 字节头、8 字节体校验、4 字节目的方、28 字节 PayloadHeader、Meta 与 Body 各 8 字节段头；当前文件分块默认 64KiB、上限 1MiB，远低于单帧上限。

### 10.31.1 消息结构

1. 文件传输消息复用 `MessageHeader` + `BusinessPayload`：Meta 段的 `application` 只标记 `app = filetransfer`、`kind = file.message` 与 GUID 路由；文件级元信息与数据块由 `FileBlockCodec` 序列化后写入 Body 段。
2. `GroupDataRouting` 的 GUID 字段与 `application` 共存于同一个 Meta 段，服务端按 GUID 路由并原样转发 Body。
3. 协议层对齐 `D:/TraeCode/FileServer` v3：保留 `req/ready/data/done/ok/error/cancel`，并扩展 `list_req/entry/list_end`、`sync_req/sync_plan/progress`、`delete/rmdir`。`req` 的 `op` 对齐 `send/pull/list/delete/rmdir`，目录同步对齐 `send-dir/pull-dir/sync`。云端 `fsrelay/1` 的 hello/auth/presence/open/window/close 属于隧道控制面，不写入文件业务 Body。
4. 文件操作、递归、哈希/mtime、dry-run、overwrite、并行与续传位图由 `FileOperation` 和 `TransferFlag` 表达；错误码对齐 FileServer 的 `bad_request/not_found/exists/busy/no_space/quota_exceeded/frame_corrupt/hash_mismatch/timeout/unauthorized` 等，并保留 SHarePanel 原有错误码枚举。
5. 数据块默认 64KiB，单块上限 1MiB；每块由 `FileBlockCodec` 记录索引、偏移、长度和校验值，整文件以 SHA-256 校验；核心消息本身另有 PayloadHeader CRC 与 MessageHeader payloadCrc。
6. `FileTransferCodec` 负责统一 `Message` 与 `FileBlockCodec` 输出的映射；`FileTransferService` 负责文件 IO 与状态机，不再定义独立传输帧头。

#### 10.31.1.1 `FileBlockCodec` 编解码器

`include/SharePanel/File/FileBlockCodec.h` 定义文件级元信息、文件列表条目、同步计划条目、块描述结构和统一接口；其序列化结果只作为统一 `Data` 消息 Body 段的内容。对外接口为 `encodeHeader/decodeHeader`、`encodeBlock/decodeBlock`、`encode/decode`、`checksum` 与 `blockCountFor`。协议语义参考 `D:/TraeCode/FileServer` 的本地 v3 协议与云端 `fsrelay/1`，将 `send/pull/list/delete/rmdir/send-dir/pull-dir/sync` 的操作语义映射到同一套 `MessageType`、`FileOperation` 和 `TransferFlag`，云隧道的握手/通道/流控仍保留在核心控制面。

文件头固定 128 字节，小端序，字段如下：

| 偏移 | 类型 | 字段 | 含义 |
|---:|---|---|---|
| 0 | `char[4]` | `magic` | 固定 `SPFB`，标识文件块编码格式 |
| 4 | `uint8` | `version` | 编码器版本，当前为 2 |
| 5 | `uint8` | `messageType` | `req/ready/data/done/ok/error/cancel/list_req/entry/list_end/sync_req/sync_plan/progress/delete/rmdir` |
| 6 | `uint8` | `transferFlags` | Push/Pull/Resume/Recursive/WithHash/WithMtime/DryRun/Overwrite/Parallel |
| 7 | `uint8` | `errorCode` | SHarePanel 文件错误码，`0` 表示无错误 |
| 8 | `uint8` | `checksumMethod` | `0=None`、`1=CRC32C`、`2=SHA-256` |
| 9 | `uint8` | `operation` | `send/pull/list/delete/rmdir/sync_push/sync_pull/sync` |
| 10 | `uint8` | `protocolVersion` | 对齐 FileServer v3，当前为 3 |
| 11 | `uint8` | `reserved1` | 保留 |
| 12 | `uint8[16]` | `fileId` | 16 字节事务 ID |
| 28 | `uint64` | `totalSize` | 文件总字节数 |
| 36 | `uint64` | `offset` | 当前块在文件中的起始偏移 |
| 44 | `uint32` | `chunkSize` | 固定分块大小，0 表示控制消息无分块 |
| 48 | `uint32` | `totalBlocks` | `ceil(totalSize/chunkSize)`，支持位图续传 |
| 52 | `uint32` | `blockCount` | 本消息携带的块数 |
| 56 | `uint32` | `sequence` | 当前块序号，等于块索引 |
| 60 | `uint16` | `metadataLength` | path/error TLV 长度 |
| 62 | `uint16` | `listCount` | 文件列表条目数 |
| 64 | `uint16` | `syncCount` | 同步计划条目数 |
| 66 | `uint16` | `bitmapLength` | 续传位图字节数 |
| 68 | `uint64` | `mtimeMs` | 文件修改时间，毫秒 |
| 76 | `uint32` | `blockSize` | 位图续传块大小 |
| 80 | `uint32` | `parallel` | 并行段数，0 按 1 处理 |
| 84 | `uint32` | `flags2` | bit0=skipped，bit1=verified |
| 88 | `uint8[32]` | `fileDigest` | 整文件 SHA-256 |
| 120 | `uint32` | `resultCount` | `list_end.count` 或计划条目总数 |
| 124 | `uint32` | `headerCrc` | CRC32C，覆盖固定头前 124 字节 + 所有扩展段 |

文件列表条目：`pathLen:uint16 + path + size:uint64 + mtimeMs:uint64 + sha256:uint8[32] + flags:uint8`，flags 的 bit0/1/2 分别表示有哈希、目录、符号链接。同步计划条目：`sourceLen:uint16 + source + targetLen:uint16 + target + size:uint64 + mtimeMs:uint64 + sha256:uint8[32] + action:uint8 + flags:uint8`。块描述固定 56 字节：`index:uint32`、`reserved:uint32`、`offset:uint64`、`length:uint64`、`checksum:uint8[32]`。

协议映射：

| FileServer 语义 | SHarePanel `MessageType` | `FileOperation` |
|---|---|---|
| `req{op=send}` / `req{op=pull}` | `Req` | `Send` / `Pull` |
| `req{op=list}` / `entry` / `list_end` | `ListReq` / `ListEntry` / `ListEnd` | `List` |
| `req{op=delete}` / `req{op=rmdir}` | `Delete` / `Rmdir` | `Delete` / `Rmdir` |
| `send-dir` / `pull-dir` / `sync` | `SyncReq` / `SyncPlan` / `Progress` | `SyncPush` / `SyncPull` / `Sync` |
| `ready/data/done/ok/error/cancel` | 同名类型 | 沿用请求 operation |
| `beat` | `Progress` 或核心 `Heartbeat` | 沿用请求 operation |

编码格式：

```text
[FileBlockHeader 128B][metadata TLV][list entries][sync items][bitmap][BlockDescriptor * blockCount][block payload 拼接]
```

解码流程：

1. 校验定长头长度、魔数、版本；读取 `metadataLength/listCount/syncCount/bitmapLength/blockCount`，确认剩余长度足够。
2. 解析 path/error TLV、`listCount` 个列表条目、`syncCount` 个同步条目和位图；解析全部块描述，并校验 `index < totalBlocks`、`offset == index * chunkSize`、`length <= chunkSize`、`offset + length <= totalSize`。
3. 用固定头前 124 字节 + 所有扩展段重新计算 `headerCrc`，与字段值比较。
4. 校验 `sum(block.length) == Body 剩余字节数`，保证块边界无重叠、无缺口。
5. 按块描述顺序切分载荷，逐块重算校验值并与描述一致后拼接还原。
6. 列表、删除、目录与同步消息携带空块区，解码后由上层状态机按 `MessageType` 分派。

分块策略：按 `chunkSize` 固定长度切分，最后一块可更短；`blockCountFor()` 计算总块数，`sequence` 与 `index` 一致，位图按 LSB-first 标记已完成块（对齐 FileServer `BlockMap`），因此顺序与续传状态可以由偏移、序号、位图三重约束还原。异常处理全部通过返回 `false` + 错误字符串完成，不抛出异常；覆盖魔数/版本错误、长度截断、CRC 不匹配、块索引或偏移非法、块长度越界、块校验失败、块顺序被交换、列表/同步条目截断与非法动作等场景。编码与解码逐项对应：头部字段、TLV、列表/同步段、位图、块描述区与块载荷按相同顺序处理。

### 10.31.2 推送与拉取流程

1. push：`pushFile()` 计算源文件摘要并发送 `req`；接收端按安全相对路径准备 `.part` 文件并回 `ready`；发送端按 `ready.offset/chunkSize` 连续发送 `data`，以 `done` 结束；接收端校验摘要后提交正式文件并回 `ok`。
2. pull：`pullFile()` 发送带 Pull 标志的 `req`；文件持有端解析自身 `outgoingRoot` 下的源文件，回 `ready` 后发送 `data/done`；请求端校验并提交到指定目的路径后回 `ok`。
3. 任一端可发送 `cancel`；校验失败、IO 失败或序号/偏移不连续时回 `error` 并中止会话。
4. 会话以 16 字节事务 ID 绑定，回调事件携带角色、方向、进度、结果与错误信息。
5. 文件路径仅接受安全相对路径，拒绝绝对路径、盘符和 `..` 穿越。

### 10.31.3 服务端边界

1. TCP 文件传输消息本身就是统一 `Data` 消息；发送端通过 `TcpClientHandle::send()` 发出，Meta 段同时包含 GUID 路由与文件传输字段，服务端仅按 GUID 转发完整消息。
2. 原有 `sendToGroupClient()` 仍用于 `SPGROUP1\n` + JSON 控制消息，不承担文件数据面；`sendToGroupClientData()` 保留为通用二进制数据封装，文件传输不再使用它。
3. 服务端不新增文件存储路径，不使用 FileServer 的 spool 或 `--store-dir` 语义。
4. 客户端各自持有所需目录：`incomingDirectory` 保存接收文件，`outgoingRoot` 限定 pull 可读路径。

### 10.31.4 验证结果

1. `file_transfer_tests.cpp` 验证 `FileBlockCodec` 头/块/列表/同步条目编解码、损坏帧与块顺序拒绝、`list/sync/delete/rmdir` 协议消息往返、push/pull 全链路、路径穿越拒绝与内存中继目录零落盘。
2. `sdk_file_transfer` 示例在真实 TCP + 分组 GUID 通道下完成一次 push 与一次 pull，输出 `push=ok pull=ok`，服务端存储目录文件数为 0。
3. Qt MinGW Release 全量构建与 CTest 通过；Debug 构建启用 `assert()` 后 `SharePanelCoreTests` 全部通过。

## 10.32 超级管理员与管理员账号管理

本节落实 `FR-066`~`FR-067`。分组数据库新增独立 `administrators` 表，用于区分超级管理员与普通管理员；原有 `groups` 表继续承载分组鉴权所需的账号、ID、显示名和密码摘要。

### 10.32.1 初始化与凭据存储

1. `GroupDirectory::open()` 在确保表结构后检查 `admin` 超级管理员；不存在时自动创建，初始用户名为 `admin`，初始密码为 `admin`。
2. 数据库不保存明文密码；保存 16 字节随机盐、PBKDF2 风格的迭代 SHA-256 摘要与迭代次数。
3. 校验时使用常量时间比较，避免普通字符串比较带来的时序差异。
4. 未知账号使用固定盐执行同成本派生计算，缩小账号枚举的时间差。
5. 已存在的超级管理员不会被初始化逻辑覆盖；可通过 `changeSuperAdminPassword()` 修改初始密码。

### 10.32.2 权限模型

1. `administrators.role = 1` 表示超级管理员，`0` 表示普通管理员。
2. `verifySuperAdmin()` 同时校验账号、密码、角色与启用状态；所有管理操作在数据库锁内复核凭据。
3. `createGroup(superAdminAccount, superAdminPassword, ...)` 同时创建 `groups` 记录与对应普通管理员记录，两步在同一事务内完成。
4. `createGroup(...)` 的 `account` / `password` 可传空：此时自动生成 `grp-<uuid>` 内部标识与随机密码，仅用于数据库关联，不参与客户端登录；Web 分组管理只填写显示名和可选分组 ID。
5. 超级管理员账号 `admin` 被保留，不能作为普通管理员创建，也不能删除。
6. 删除普通管理员时在同一事务中删除 `administrators` 与 `groups` 记录，`peers` 由外键级联清理，并同步内存计数。

### 10.32.3 SDK 接口

1. `GroupAdminHandle::authenticateSuperAdmin()` 单独校验超级管理员凭据。
2. `GroupAdminHandle::createGroup()` 新增带超级管理员凭据的重载。
3. `GroupAdminHandle::deleteAdministrator()` 删除普通管理员。
4. `GroupAdminHandle::listAdministrators()` 列出管理员及角色；`changeSuperAdminPassword()` 修改超级管理员密码。
5. 新增 `Status::PermissionDenied` 与 `Status::AlreadyExists`，用于区分权限拒绝与重复账号。

### 10.32.4 验证结果

1. `testSuperAdminManagement()` 覆盖默认超级管理员、错误密码、保留账号、重复账号、错误凭据删除、超级管理员删除保护、账号列表、修改密码以及 SDK 层新增/删除。
2. `sdk_group_managed_chat` 与 `sdk_file_transfer` 示例已改为使用超级管理员凭据创建普通管理员账号。
3. Qt MinGW 全量构建与测试通过；Debug 断言测试用于确认权限与事务路径。

## 10.33 文件传输测试 Web 控制台

本节落实 `FR-068`。控制台由浏览器页面和本地 HTTP 网关组成；网关本身是一个加入 TCP 分组的独立客户端，使用 `FileTransferService` 完成实际文件传输。文件帧仍由服务器按 GUID 纯转发，服务端不保存文件内容。

### 10.33.1 架构

1. `sdk_file_transfer_web` 启动分组数据库、TCP 服务端、Web 网关客户端和一个内置演示对端。
2. 浏览器只访问本地 HTTP 网关，不直接复刻 SHarePanel 私有二进制协议。
3. 网关以 `guid-web-console` 加入分组，演示对端以 `guid-web-peer` 加入分组。
4. 页面通过 `GroupAdminHandle::listClients()` 获取当前分组在线客户端。
5. 推送时浏览器上传文件到网关临时目录，网关向目标客户端发送 `req/data/done`。
6. 拉取时网关向目标客户端发送 Pull `req`，文件通过分块协议回传到网关 `incomingDirectory`，页面再按需下载。

### 10.33.2 HTTP API

| 方法 | 路径 | 说明 |
|---|---|---|
| GET | `/` | 返回响应式控制台页面 |
| GET | `/api/config` | 分组账号、网关 GUID、演示对端 GUID、目录提示 |
| GET | `/api/clients` | 当前分组在线客户端及自身标识 |
| POST | `/api/push?targetGuid=&remotePath=` | 原始请求体作为上传文件，启动推送任务 |
| POST | `/api/pull` | JSON 指定 `targetGuid/sourcePath/localName`，启动拉取任务 |
| GET | `/api/tasks` | 任务状态、进度、速率、耗时和错误 |
| GET | `/api/files` | 网关已接收文件列表 |
| GET | `/api/download?id=` / `/api/file?name=` | 流式下载文件 |
| POST | `/api/cancel?id=` | 取消进行中的任务 |

### 10.33.3 页面能力

1. 首屏显示当前分组所有客户端，网关自身不可选。
2. 选择目标后可推送浏览器本地文件，并指定目标客户端保存路径。
3. 可选择目标客户端拉取文件，并指定目标本地源路径和网关保存路径。
4. 上传阶段显示浏览器到网关的进度；文件传输阶段显示真实任务进度。
5. 每个任务展示传输方向、字节数、百分比、实时速率、耗时、状态和错误文本。
6. 拉取完成后可在“网关已接收文件”列表下载，下载过程显示字节进度。
7. 页面采用响应式栅格布局，兼容主流现代浏览器。

### 10.33.4 路径与安全约定

1. 推送保存路径相对目标客户端 `incomingDirectory`。
2. 拉取源路径相对目标客户端 `outgoingRoot`。
3. 网关保存路径相对网关 `incomingDirectory`。
4. 所有路径拒绝绝对路径、盘符和 `..` 穿越；未知或离线目标返回 `403`。
5. 页面轮询使用 `no-store`，避免状态缓存；上传请求流式落盘，避免大文件整体驻留内存。

### 10.33.5 验证结果

1. `curl` 验证 `/` 返回完整 HTML，`/api/clients` 返回 2 个在线客户端。
2. 推送 `web-test/pushed.txt` 与拉取 `sample.txt` 均完成任务，目标端和网关端文件哈希一致。
3. `/api/file` 下载返回 88 字节样例文件；错误目标返回 `403`，路径穿越返回 `400`。
4. Qt MinGW Release 构建通过，Web 网关实测 `push=completed`、`pull=completed`。

## 10.34 文件传输单播边界与 MQTT 分组广播分发

本节落实 `FR-069`~`FR-070`。文件数据面只提供单播能力；需要把同一文件分发给一个桥接分组内的多个客户端时，改用 MQTT 的订阅/发布机制。两种方式共用 `FileTransferCodec`、`FileBlockCodec`、统一 `Data` 消息和 SHA-256/逐块校验，但运行在不同的通道与状态机上。

### 10.34.1 单播约束

1. `FileTransferService::pushFile()` 与 `pullFile()` 只接受一个具体对端 GUID。空字符串、逗号/分号/竖线分隔的多目标、`*`/`#`/`+` 通配符，以及 `all`、`broadcast`、`multicast`、`group` 等伪目标一律返回 `InvalidArgument`。
2. 每个会话在 `Session::peerGuid` 上绑定唯一对端；`FileTransferCodec::encode()` 写入的 `GroupDataRouting.targetGuid` 必须是单个具体 GUID。
3. `FileTransferService::handleFrame()` 校验发送方 GUID、Meta 中的原始 GUID 和接收方自身 GUID；没有具体 `targetGuid` 的 MQTT 广播帧会被识别为非法单播帧并拒绝进入状态机。
4. TCP 转发端仍只按 GUID 路由完整 `Data` 消息，不保存文件内容；单播约束不改变服务端纯转发边界。

### 10.34.2 MQTT 主题规则

广播通道由 `MqttFileBroadcast` 管理，主题固定为：

```text
分组前缀：<topicPrefix>/groups/<groupId>/files
订阅过滤：<topicPrefix>/groups/<groupId>/files/#
请求/完成/错误：<topicPrefix>/groups/<groupId>/files/<distributionId>/control
数据块：      <topicPrefix>/groups/<groupId>/files/<distributionId>/data
```

1. `distributionId` 是 32 位小写十六进制的 16 字节事务 ID；`control` 与 `data` 通道分离，避免控制帧被当作数据块处理。
2. 发布主题禁止包含 `+`、`#`；订阅过滤由 `MqttCloudTransport::subscribe()` 在缺少 `#` 时自动追加 `/#`。
3. `MqttHandle::publishToTopic()` 将统一云信封发布到指定主题；`MqttHandle::setTopicDataHandler()` 在收到消息时把实际 topic 交给上层，并在上层返回 `true` 后停止旧控制面分发。
4. `ICloudTransport::publishTo()` 为新增的主题发布入口；MQTT 实现按调用主题打包 PUBLISH，QoS>0 时持久化记录也保存该主题，重传不会退回配置里的默认 topic。Loopback 与 TransportSelector 亦支持该入口。

### 10.34.3 广播发送与接收流程

1. 发送端 `broadcastFile()` 读取本地源文件，计算 SHA-256，生成 `distributionId`，向 `control` 发布 `Req`。
2. 发送端按 `chunkSize` 连续读取文件，为每个数据块发布带序号和偏移的 `Data` 到 `data`，最后向 `control` 发布 `Done`。任一发布失败会发布 `Error` 并结束本地会话。
3. 接收端按 topic 解析分组、分发 ID 与通道，随后解码统一文件消息；`Req` 建立接收会话，`Data` 校验序号/偏移后写入 `.part`，`Done` 校验整文件 SHA-256 后提交正式文件。
4. 接收文件落在 `incomingDirectory/<senderGuid>/<distributionId>/<remotePath>`，通过发送者、分发 ID 与安全相对路径三重隔离，避免多发送者同名文件互相覆盖。
5. `Error`/`Cancel` 结束会话并发出失败/取消事件；`FileTransferEvent` 的 `peerGuid` 在广播模式下表示发布者 GUID。

### 10.34.4 分组隔离与错误边界

1. 接收端可用 `groupId`、`groupState()` 与 `membershipChecker` 三种方式校验分组；至少配置一种，否则丢弃广播帧。
2. 主题中的 `groupId` 必须等于配置的分组或已鉴权的客户端分组；`membershipChecker` 可继续用 `GroupDirectory` 校验发布者是否属于该桥接分组。
3. 自己发布的消息按 `selfGuid` 忽略，避免 MQTT 回环造成重复会话；跨分组主题即使携带合法文件帧也返回组不匹配错误。
4. 广播帧的 `GroupDataRouting.targetGuid` 为空，分组由 topic 表达；单播帧的 `targetGuid` 必须是具体 GUID。两类帧不得混用。
5. MQTT Broker 只承担消息发布/订阅，不落盘文件；本实现不设置 retained 消息，文件字节只在发送端与接收端本地出现。

### 10.34.5 验证结果

1. `testUnicastOnlyConstraints()` 验证空目标、多目标、通配符和伪目标均被单播服务拒绝。
2. `testMqttTopicAwareTransport()` 验证 `publishTo()` 把消息投递到实际 topic 的订阅者，而不再固定使用配置 topic。
3. `testMqttFileBroadcast()` 验证 1500 字节文件经 512 字节分块通过 `control/data` 主题分发后完整落盘、SHA-256 一致、跨分组主题被拒绝，且广播帧不会进入 `FileTransferService` 单播状态机。
4. Qt MinGW 全量构建通过，`ctest --test-dir build-mingw --output-on-failure` 为 `1/1` 通过。

## 10.35 跨平台 SDK 与独立进程

本节落实 `FR-071`。交付物分为两层：`SharePanelCore`、`SharePanelNet`、`SharePanelSdk` 静态库供二次开发集成；`sharepanel-node` 是基于同一 SDK 的独立进程，可直接部署为分组服务端、客户端或 MQTT 广播收发节点。目标平台为 Windows、Android、Linux x86-64 与 Linux arm64。

### 10.35.1 SDK 边界

1. SDK 公开头只依赖 Qt6 `Core/Network/WebSockets/Sql`，安装导出的 `SharePanelConfig.cmake` 也只查找这四个组件；`Widgets` 与 `Test` 仅用于本地测试 UI 和单元测试，不再成为 SDK 消费者的依赖。
2. 三个静态库统一开启 `POSITION_INDEPENDENT_CODE`，便于在 Linux/Android 上被动态库或 APK 复用。
3. Windows 继续使用 WMI 硬件采集器；Android 与 Linux 使用 `PortableHardwareInfoCollector`，通过 Qt 的 CPU 架构、内核/产品信息、机器唯一 ID、挂载卷和网络接口生成稳定信号，不再返回 `UnsupportedPlatform`。
4. `SHAREPANEL_BUILD_STANDALONE` 默认开启；`SHAREPANEL_BUILD_TESTS`、`SHAREPANEL_BUILD_EXAMPLES`、`SHAREPANEL_BUILD_TOOLS`、`SHAREPANEL_BUILD_UI` 在 Android 上默认关闭，在桌面平台默认开启。Android 独立进程通过 `qt_add_executable()` 生成 APK。

### 10.35.2 独立进程模式

`sharepanel-node` 使用 Qt `QCommandLineParser`，支持环境变量兜底：

| `--mode` | 作用 |
|---|---|
| `server` | 启动 TCP 分组服务；按 `--udp-port` / `--ws-port` / `--broker` 可选启动 UDP、WebSocket、MQTT 桥 |
| `client` | 以分组账号鉴权连接 TCP 服务，鉴权后请求成员列表并保持在线 |
| `broadcast-send` | 连接 MQTT Broker，把 `--file` 按 `--remote-path` 发布到分组广播主题后退出 |
| `broadcast-receive` | 连接 MQTT Broker，按实际 topic 接收广播文件并写入 `--incoming-dir` |

通用参数覆盖数据库路径、超级管理员、分组账号、GUID、MQTT Broker/topic、TCP/UDP/WebSocket 端口、chunk size 与文件目录。SIGINT/SIGTERM 通过定时器轮询转换为 `QCoreApplication::quit()`，四平台用同一套退出路径。

### 10.35.3 构建矩阵

```bash
# Windows x86-64（MinGW）
cmake -S . -B build-win -G "MinGW Makefiles" \
  -DCMAKE_PREFIX_PATH=C:/Qt/6.12.0/mingw_64/lib/cmake/Qt6
cmake --build build-win -j

# Linux x86-64
cmake -S . -B build-linux-x64 \
  -DCMAKE_PREFIX_PATH=/opt/Qt/6.12.0/gcc_64/lib/cmake/Qt6
cmake --build build-linux-x64 -j
ctest --test-dir build-linux-x64 --output-on-failure

# Linux arm64（交叉编译）
cmake -S . -B build-linux-arm64 \
  -DCMAKE_TOOLCHAIN_FILE=/opt/toolchains/linux-arm64.cmake \
  -DCMAKE_PREFIX_PATH=/opt/Qt/6.12.0/gcc_arm64/lib/cmake/Qt6 \
  -DSHAREPANEL_BUILD_UI=OFF -DSHAREPANEL_BUILD_EXAMPLES=OFF \
  -DSHAREPANEL_BUILD_TOOLS=OFF
cmake --build build-linux-arm64 -j

# Android arm64-v8a
cmake -S . -B build-android-arm64 \
  -DCMAKE_TOOLCHAIN_FILE=$ANDROID_NDK_ROOT/build/cmake/android.toolchain.cmake \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-24 \
  -DQT_ANDROID_ABIS=arm64-v8a \
  -DCMAKE_PREFIX_PATH=$QT_ANDROID_ROOT/lib/cmake/Qt6 \
  -DSHAREPANEL_BUILD_TESTS=OFF -DSHAREPANEL_BUILD_EXAMPLES=OFF \
  -DSHAREPANEL_BUILD_TOOLS=OFF -DSHAREPANEL_BUILD_UI=OFF
cmake --build build-android-arm64 -j
```

### 10.35.4 验证结果

1. Windows MinGW 全量构建通过，`sharepanel-node.exe --help` 正常输出四种模式与全部参数。
2. Windows MinGW 下 `ctest --test-dir build-mingw --output-on-failure` 为 `1/1` 通过。
3. 无 Widgets/Test 参与的 headless 选项组合可完成配置并构建独立进程；Android/Linux 交叉编译需在各目标 Qt 工具链环境执行，本仓库不内置 Qt/NDK 二进制。

## 10.36 常驻内存守护程序方案

本节落实 `FR-072`。建议在现有 `sharepanel-node` 之外新增 `sharepanel-supervisor` 可执行程序：它只依赖 Qt6 Core，作为开机自启的常驻父进程，负责按配置拉起、监控并恢复多个子进程。被守护目标可以是 `sharepanel-node --mode server`、Web 网关或其他第三方可执行文件；守护程序不解析其业务载荷，只管理进程生命周期。

### 10.36.1 总体架构

```text
OS 开机自启
   │
   ▼
sharepanel-supervisor --daemon
   ├── ConfigWatcher      读取/热更新 JSON 配置
   ├── ProcessRegistry    维护 name → QProcess + 期望状态
   ├── HealthMonitor      存活、退出码、可选 TCP/HTTP 探针
   ├── RestartPolicy      退避、熔断、稳定期重置
   ├── ResourceGuard      RSS/CPU/句柄/日志速率控制
   ├── LogWriter          轮转日志 + 结构化事件
   └── ControlServer      QLocalServer（Unix socket / Windows named pipe）
          ▲
          └── sharepanel-supervisor start|stop|restart|status
```

守护进程自身不依赖事件循环之外的阻塞等待：所有子进程状态变化通过 `QProcess` 信号进入事件循环，健康与资源检查用低频 `QTimer` 驱动，控制命令通过本地 IPC 处理。

### 10.36.2 配置格式

配置文件默认从 `--config` 指定；未指定时依次查找应用数据目录和当前目录的 `sharepanel-supervisor.json`。示例：

```json
{
  "control": {
    "socket": "sharepanel-supervisor.sock",
    "tokenFile": "sharepanel-supervisor.token"
  },
  "log": {
    "path": "logs/sharepanel-supervisor.log",
    "level": "info",
    "maxBytes": 10485760,
    "maxFiles": 5
  },
  "defaults": {
    "gracefulStopMs": 5000,
    "pollIntervalMs": 1000,
    "restart": {
      "enabled": true,
      "baseDelayMs": 1000,
      "maxDelayMs": 60000,
      "maxAttempts": 5,
      "windowMs": 300000,
      "stableAfterMs": 60000,
      "normalExitCodes": [0]
    }
  },
  "targets": [
    {
      "name": "tcp-server",
      "command": "sharepanel-node",
      "args": ["--mode", "server", "--tcp-port", "19020"],
      "workingDirectory": ".",
      "environment": { "SHAREPANEL_DB": "./sharepanel_groups.sqlite3" },
      "enabled": true,
      "healthCheck": { "type": "tcp", "host": "127.0.0.1", "port": 19020, "timeoutMs": 2000 },
      "limits": { "maxRssMb": 512, "maxCpuPercent": 85, "violationSeconds": 30 }
    }
  ]
}
```

命令行可覆盖关键字段：`--target-name`、`--command`、`--arg`、`--work-dir`、`--restart-delay-ms`、`--max-restarts`、`--config`。同时指定配置文件与 `--command` 时，命令行目标追加到配置目标列表中。

### 10.36.3 生命周期与状态机

每个目标维护以下状态：

```text
Disabled → Stopped → Starting → Running → Stopping → Stopped
                         │          │
                         │          └─ Failed → Restarting → Starting
                         └─ StartFailed → Quarantined
```

- `start`：把目标期望状态置为 `Running` 并立即拉起；已运行则直接返回成功。
- `stop`：期望状态置为 `Stopped`，先 `terminate()`，超时后 `kill()`；停止过程禁止自动重启。
- `restart`：等价于受控 stop + start，计入人工操作日志，不消耗异常重启额度。
- `status`：返回目标状态、PID、启动时间、重启次数、最近退出码、最近错误、RSS/CPU 与下一次重启时间。
- `quarantine`：窗口内超过 `maxAttempts` 后进入隔离态，不再自动重启；需要人工 `restart` 或配置热更新清除。

### 10.36.4 异常检测与重启策略

1. `QProcess::errorOccurred()` 记录启动失败；`finished(exitCode, exitStatus)` 判断是否正常退出。`normalExitCodes` 之外的退出码或被信号终止视为异常。
2. 进程运行超过 `stableAfterMs` 后视为稳定，清零连续失败计数；未达到稳定期即退出则累加。
3. 第 `n` 次失败延迟为 `min(baseDelayMs * 2^(n-1), maxDelayMs)`，叠加不超过 20% 的随机抖动，避免多个目标同时重启。
4. 在 `windowMs` 内失败次数超过 `maxAttempts` 时进入隔离态并写 `quarantine` 事件；`restart` 命令可手动解除。
5. 可选 `healthCheck` 在进程存活但端口不可达时判定为失活；类型支持 `tcp` 与 `http`，连续失败次数达到阈值后按异常退出处理。
6. Windows 使用 Job Object，POSIX 使用独立进程组，确保停止目标时其子进程一并退出。

### 10.36.5 管理能力与 IPC

控制通道使用 `QLocalServer`：Linux/Android 为 Unix domain socket，Windows 为 named pipe。每条消息为一行 JSON：

```json
{"command":"status","target":"tcp-server","token":"..."}
{"ok":true,"message":"","data":{"state":"Running","pid":12345}}
```

命令集合：

| 命令 | 说明 |
|---|---|
| `start` | 启动全部或指定目标；守护进程未运行时可先拉起自身 |
| `stop` | 停止全部或指定目标，禁用自动重启直到再次 start |
| `restart` | 受控重启全部或指定目标 |
| `status` | 查询守护进程与全部/指定目标状态 |
| `reload` | 重新加载配置并对新增/删除目标生效 |
| `install-autostart` / `remove-autostart` | 安装/卸载开机自启 |

安全约束：socket 文件权限设为仅当前用户可访问；`tokenFile` 创建为 0600 并写入随机令牌；控制命令缺少或错误令牌直接拒绝。远程管理不在 v1 范围内，应通过 SSH/系统服务管理工具间接使用。

### 10.36.6 日志与资源控制

- 日志采用 JSON Lines，字段包含 `timestamp`、`target`、`event`、`pid`、`exitCode`、`attempt`、`message`；事件类型为 `start/stop/exit/restart/quarantine/health/limit/config/control`。
- 文件日志按 `maxBytes`/`maxFiles` 轮转；单条错误日志做去重和速率限制，避免崩溃循环写爆磁盘。
- `ResourceGuard` 默认每秒采样一次 RSS/CPU；连续 `violationSeconds` 超阈值则受控重启并写 `limit` 事件。
- 全局限制：最大并发目标数、最大日志队列、最大同时重启数；达到上限时新启动请求返回 `Busy`。
- 守护进程不缓存子进程 stdout/stderr 全量内容，只保留尾部固定字节数并落盘；配置热更新不重启已健康运行的目标。

### 10.36.7 开机自启与平台映射

| 平台 | 推荐方式 | 说明 |
|---|---|---|
| Windows | 任务计划程序 `ONLOGON` 或 Windows Service 包装 | 用户级用 `schtasks /create /sc onlogon`；系统级服务需管理员权限并以 `--daemon` 运行 |
| Linux x86-64/arm64 | systemd user/service unit | 用户级 `~/.config/systemd/user/sharepanel-supervisor.service` + `WantedBy=default.target`；开机前启动需 `loginctl enable-linger` |
| Android | 前台 Service + `RECEIVE_BOOT_COMPLETED` | 必须显示常驻通知；Android 不保证任意 native 子进程长期存活，被守护对象应为应用内组件或绑定服务，受 Doze/厂商省电策略约束 |

`install-autostart` 只生成平台对应的启动项并打印需要用户确认的命令；不会静默修改系统目录。Android 不提供传统守护进程语义，方案以常驻前台服务替代，并在文档中明确系统限制。

### 10.36.8 分阶段实现建议

1. P0：核心 daemon 循环、JSON 配置、`QProcess` 监管、重启退避、控制 socket、JSONL 日志与四平台构建。
2. P1：资源阈值、健康探针、`reload`、Windows Job Object/POSIX 进程组、autostart 安装命令。
3. P2：Android 前台服务适配、系统服务集成、指标导出与远程状态只读接口。

### 10.36.9 验收标准

1. 配置三个目标进程，其中两个异常退出后能在退避时间内自动恢复，第三个正常退出不被重启。
2. 连续快速崩溃超过阈值后目标进入隔离态，日志包含完整 `exit/restart/quarantine` 事件链。
3. `stop` 后子进程及其后代全部退出；`start/status/restart/reload` 通过本地 socket 均返回正确结果。
4. 守护进程空闲 RSS 与 CPU 低于平台预设阈值，崩溃循环不会导致磁盘或日志无限增长。
5. Windows、Linux x86-64、Linux arm64 可完成守护进程构建；Android 以前台服务形态满足平台限制下的等价能力。

---

# 11. 开发计划与要求

## 11.1 开发流程

```text
需求确认 → 需求评审 → 架构设计 → 任务拆分 → 迭代开发
→ 集成联调 → 分级测试 → RC → UAT → 正式发布
```

门禁：

| 门禁 | 条件 |
|---|---|
| GR | 需求和验收标准明确 |
| DR | 接口、模块、异常路径明确 |
| CR | 无 P0/P1 评论 |
| TR | 用例覆盖需求 ID |
| RR | D0~D5、平台测试、回滚方案通过 |

## 11.2 阶段计划

| 阶段 | 周期 | 里程碑 | 退出标准 |
|---|---|---|---|
| P0 启动 | W1 | M0 | 需求冻结 |
| P1 工程底座 | W1~W2 | M1 | CI/PAL 可用 |
| P2 核心协议 | W3~W4 | M2 | 协议单测通过 |
| P3 LAN 引擎 | W5~W7 | M3 | D0/D1 通过 |
| P4 必达流控 | W7~W9 | M4 | D2 通过 |
| P5 云同步 | W8~W11 | M5 | 云集成测试通过 |
| P6 多平台 | W10~W13 | M6 | 平台 smoke 通过 |
| P7 分级测试 | W13~W14 | M7 | D3/D4/D5 通过 |
| P8 发布 | W15~W16 | M8 | 发布评审通过 |

## 11.3 开发要求

1. core 层禁止直接调用平台 API。
2. socket 只能在创建线程中操作。
3. 必达消息先落盘，再返回 ACCEPTED。
4. 所有协议字段变更必须升级 schemaVersion。
5. 每个公共接口必须有 mock/fake。
6. 每个 P0 缺陷修复必须补充回归用例。
7. Core 单测覆盖率 ≥80%，关键模块 ≥90%。
8. 每次提交跑 D0/D1，每次发布跑 D0~D5。

---

# 12. 测试策略与追踪矩阵

## 12.1 测试分层

| 层级 | 内容 | 频率 |
|---|---|---|
| 单元测试 | codec、CRC、重组、路由、流控、高密最小间隔调度、目的方过滤、业务载荷 TLV、消息体校验字节、服务端转发与回执、短消息优先权竞争、客户端硬件 GUID | 每次提交 |
| 组件测试 | socket mock、outbox、ACK/NACK | 每次提交 |
| 集成测试 | Server/Client、LAN、云同步 | 每日 |
| 性能测试 | D0~D5、SharePanelLoadProbe、SharePanelLoadProbeMT 负荷实测 | 按阶段 |
| 平台测试 | 安装、权限、存储、后台、UI | 每周/RC |
| 回归测试 | 缺陷用例、核心协议用例 | 每次发布 |

## 12.2 追踪矩阵

| 需求 ID | 模块 | 阶段 | 测试 |
|---|---|---|---|
| FR-001~003 | Protocol | M2 | TC-U-001~008 |
| FR-025 | Protocol/Dispatcher | M2/M3 | TC-U-009~012 |
| FR-026 | Protocol/BusinessPayload | M2 | TC-U-013~020 |
| FR-027 | Protocol/BodyGuard | M2 | TC-U-021~024 |
| FR-028 | Forwarder/Dispatcher | M3 | TC-U-025~032、TC-I-012~015 |
| FR-029 | PriorityCompetition | M4 | TC-U-033~040、TC-I-016~018 |
| FR-030 | FlowControl/IntervalScheduler | M4 | TC-U-041~049、D2/D3/D4 |
| FR-031 | Identity/ClientId | M4 | TC-U-050~055 |
| FR-032 | LoadProbe/Net | M7 | TC-P-001~006、D0~D5 |
| FR-033 | LoadProbeMT/Net | M7 | TC-P-007~012、D0~D5 |
| FR-034 | Core/Persistence/Net/Cloud | M3/M4 | TC-U-001~064、TC-I-001~011 |
| FR-035 | Build/MinGW | M1/M4 | 全量编译、SharePanelCoreTests |
| FR-036 | Net/LoadProbe | M7 | SharePanelLoadProbe、SharePanelLoadProbeMT、10.8 压力梯度 |
| FR-037 | Net/LoadProbe | M7 | SharePanelLoadProbe、SharePanelLoadProbeMT、10.9 15ms 压力梯度 |
| FR-038 | Net/LocalServer | M4/M7 | LocalServer 发送 shard、MessageForwarder 批量扇出、10.10 复测 |
| FR-039 | Net/LocalServer/LoadProbe | M4/M7 | 35 客户端准入控制、超限丢弃、10.11 验收 |
| FR-040 | Net/LocalServer/LocalClient | M4 | Error 拒绝消息、客户端停发与状态回调、10.12 |
| FR-041 | Net/LoadProbe | M7 | 256B/512B/1KB × 3 轮多载荷压测、10.13 |
| FR-042 | Net/LoadProbe | M7 | 25ms 间隔 35 客户端稳定性测算、10.14 |
| FR-043 | Net/LocalClient/LoadProbe | M4/M7 | 接收队列、处理线程、单调时钟 pacing、10.15 |
| FR-057 | Net/TcpControlChannel/SDK | M3/M5 | testTcpServerSendToClient、testTcpSdkServerSendTo、sdk_tcp_unicast |
| FR-058~062 | Group/Net/SDK | M3/M5/M6 | testGroupDirectory、testGroupProtocolRoundTrip、sdk_group_managed_chat |
| FR-063~065 | File/Group/SDK | M3/M5/M6 | testFileTransferCodec、testPushFlow、testPullFlow、testRelayDoesNotStoreFiles、sdk_file_transfer |
| FR-066~067 | Group/SDK | M5/M6 | testSuperAdminManagement、authenticateSuperAdmin、deleteAdministrator、listAdministrators |
| FR-068 | File/Web/SDK | M6 | sdk_file_transfer_web、/api/clients、/api/push、/api/pull、/api/tasks、/api/files |
| FR-073 | Load/LoadCodecRegistry/SDK | M3/M5 | testProfileInfo、testAllProfilesRoundTrip、testFieldTypes、testDuplicatesAndLimits、testCorruptionDetection、testSchemaRegistry、编解码器注册/查重/查找/往返与 SDK 默认工厂测试 |
| FR-011/028/029/030 | Acceptance | M4/M7 | TC-A-001~012、D0~D5 |
| FR-004~008 | Transport/Routing | M3 | TC-I-001~011 |
| FR-009~012 | Reliability/Flow | M4 | D2/D3/D4 |
| FR-013~015 | Cloud | M5 | 云集成测试 |
| FR-016~019 | Platform/UI | M6 | 平台 smoke |
| FR-020 | Security | M5/M6 | 签名、ACL、权限测试 |
| FR-021 | Metrics | M2~M8 | 指标断言 |
| FR-011 | Sync | M4/M7 | D0~D5 |

---

# 13. 交付物与完成定义

## 13.1 交付物

| 类别 | 交付物 |
|---|---|
| 文档 | 需求、架构、接口、协议、测试计划 |
| 代码 | core、transports、pal、platforms、app、ui |
| 测试 | 单元测试、集成测试、密度测试脚本、报告 |
| 构建 | CMake、CI、平台构建脚本 |
| 安装包 | EXE/MSIX、DMG/PKG、AppImage/deb/rpm、AAB/APK、HAP/APP |
| 发布 | Release Notes、升级说明、回滚方案 |

## 13.2 完成定义

一个任务完成必须满足：

1. 代码已合入。
2. 需求 ID 已关联。
3. 测试已补充并通过。
4. 代码评审通过。
5. CI 全绿。
6. 文档已同步更新。
7. 对应验收标准通过。
8. 无 P0/P1 缺陷遗留。
9. 涉及协议/同步的任务已跑对应密度测试。
10. 涉及平台的任务已跑安装、权限、升级 smoke test。

---

## 13.3 PostgreSQL 分组数据库后端与迁移

分组存储通过 `GroupDirectory` 抽象接口与 `GroupDatabaseRegistry` 驱动注册表支持多后端：

- 默认驱动仍为 `sqlite`，旧 `databasePath` 与 `GroupDirectory::open(path)` 保持兼容；
- 内置 `postgres`（别名 `postgresql`/`pgsql`/`psql`/`qpsql`），由 `PostgresGroupDirectory` 使用 Qt `QPSQL` 实现；
- 公共逻辑集中在 `QSqlGroupDirectory`，后端通过 `GroupStoreOptions` 选择；
- PostgreSQL 使用线程感知 RAII 连接池（`poolSize`，默认 8），每个线程持有独立 `QSqlDatabase`；
- PostgreSQL 建表/升级位于 `src/group/PostgresSchema.cpp`，分组 ID 与程序类型 ID 分配使用事务级 `pg_advisory_xact_lock`；
- 运行时依赖 Windows 部署包中的 `sqldrivers/qsqlpsql.dll`、`libpq.dll`、`libssl-3-x64.dll`、`libcrypto-3-x64.dll`、`libintl-9.dll`、`libiconv-2.dll`。

本机 PostgreSQL 开发配置见 `config/sharepanel-db.env.example`：主机 `127.0.0.1`、端口 `5432`、数据库 `sharepanel`、用户 `postgres`、SSL 模式 `prefer`、连接池大小 `8`。该文件带口令，不入库；本机使用时复制一份并填入口令（`cp config/sharepanel-db.env.example config/sharepanel-db.env`）。PowerShell 可先加载该文件再启动服务：

```powershell
Get-Content .\config\sharepanel-db.env | ForEach-Object {
  if ($_ -match '^\s*([^#][^=]+)=(.*)$') {
    Set-Item -Path "Env:$($matches[1].Trim())" -Value $matches[2].Trim()
  }
}
```

配置示例：

```bash
# sharepanel-node
SHAREPANEL_DB_PASSWORD=123 \
./sharepanel-node --mode server --db-driver postgres \
  --pg-host 127.0.0.1 --pg-port 5432 --pg-db sharepanel \
  --pg-user postgres --pg-sslmode prefer --pg-pool-size 8

# sharepanel-admin-web
SHAREPANEL_DB_PASSWORD=123 \
SHAREPANEL_ADMIN_DB_DRIVER=postgres \
./sharepanel-admin-web --host 127.0.0.1 --port 19090 \
  --pg-host 127.0.0.1 --pg-port 5432 --pg-db sharepanel \
  --pg-user postgres --pg-sslmode prefer
```

数据库密码不通过命令行传入，按 `SHAREPANEL_DB_PASSWORD`、`SHAREPANEL_PG_PASSWORD`、`PGPASSWORD` 顺序读取；桌面管理端 `sharepanel-admin-ui` 连接区可在 SQLite 与 PostgreSQL 之间切换，`QSettings` 仅保存非敏感连接字段。

SQLite 到 PostgreSQL 迁移使用独立工具 `SharePanelMigrateSqliteToPostgres`：

```bash
# 先试运行（不修改目标）
SHAREPANEL_DB_PASSWORD=123 \
./SharePanelMigrateSqliteToPostgres --source ./sharepanel_web_groups.sqlite3 \
  --pg-host 127.0.0.1 --pg-port 5432 --pg-db sharepanel --pg-user postgres \
  --dry-run

# 正式迁移：自动生成 SQLite 备份，单事务提交并校验行数与内容摘要
SHAREPANEL_DB_PASSWORD=123 \
./SharePanelMigrateSqliteToPostgres --source ./sharepanel_web_groups.sqlite3 \
  --pg-host 127.0.0.1 --pg-port 5432 --pg-db sharepanel --pg-user postgres \
  --create-database
```

迁移顺序为 `program_types` → `groups` → `administrators` → `client_accounts`，原样保留 ID、GUID、密码盐/哈希/迭代次数、属性与创建时间；在线状态 `peers` 不迁移，迁移后全部视为离线。目标已有数据时默认拒绝，需显式 `--overwrite`。可选校验参数 `--verify-super-account/--verify-super-password`（或环境变量 `SHAREPANEL_MIGRATE_VERIFY_SUPER_*`）与 `--verify-client-account/--verify-client-guid/--verify-client-password`。

## 13.4 共享状态与在线会话

在线成员由进程内的 `sc::GroupSharedState` 统一登记，数据库 `peers` 表降级为供管理端查询的在线投影，不再参与消息路由：

- 索引结构：`guid → GroupSessionRecord`、`groupId → 成员集合`、`(transport, connectionId) → guid`，全部访问受互斥锁保护，持锁期间不做 socket 写或数据库访问；
- 单 GUID 采用“最新会话胜出”：同一 GUID 再次鉴权会替换旧会话并递增 `generation`，旧连接会收到 `group.session.replaced` 控制消息；客户端收到后 `GroupClientState::authenticated` 置为 false，并回调 `GroupClientConfig::sessionReplacedHandler`；
- `group.list.req`、`group.send.req`、`group.data.req` 由共享状态解析请求方与目标；共享状态没有记录时回落到数据库投影，跨组投递仍然拒绝；
- TCP 监听新增 `TcpServerChannel::setDisconnectHandler`，客户端断开即释放会话并同步清理数据库投影；
- `GroupServerOptions.sharedState` 可注入隔离的共享状态（TCP/UDP 生效）；不注入时使用进程级默认注册表，同一进程的多种传输共享同一份会话视图。

```cpp
#include "SharePanel/Group/GroupSharedState.h"

// 进程级默认注册表
auto state = sc::groupSharedState();

// 查询在线成员
const std::vector<sc::GroupPeerInfo> peers =
    state->listGroupPeers(groupId, /*excludeGuid=*/{});

// 断连清理
state->removeSessionByConnection(sc::GroupTransport::Tcp, connectionId);
```

> 尚未实现：`AuthExecutor` 异步鉴权（密码哈希仍在事件循环内同步执行）、在线投影异步写入、权限撤销与重新鉴权联动。

### 13.4.1 向独立工程的传播前置条件

本仓库是 `SHarePanelClient` / `SHarePanelServer` 的拆分来源（`SHarePanelClient/tools/split_sdk_sources.py`）。本节的共享状态改动**目前只存在于本仓库**，传播到独立工程前必须先完成：

1. 扩展 `split_sdk_sources.py`：把 `include/SharePanel/Group/GroupSharedState.h` 与 `src/group/GroupSharedState.cpp` 纳入拷贝/改写范围（当前脚本只处理 `src/sdk/*Sdk.cpp`、`src/net/TcpControlChannel.cpp`、`src/net/CloudTransports.cpp`、`src/group/GroupProtocol.cpp` 及对应公共头）；
2. `SHarePanelServer/CMakeLists.txt` 增加 `src/group/GroupSharedState.cpp` 编译项，并把 `GroupServerOptions::sharedState` 透传到 `GroupServerController`；
3. `SHarePanelClient` 侧不需要共享状态，但拆分脚本会把本仓库 `GroupProtocol.h` 的 `#include "SharePanel/Group/GroupSharedState.h"` 写进客户端副本（`split_public_headers()` 只裁掉 `GroupServerController` 类体，不裁 include），必须同步裁剪该 include，否则客户端工程编译失败；
4. 重跑拆分脚本后分别重建服务端与客户端工程，并跑通两边的 `ctest` 与 PostgreSQL 集成测试。

> 在完成上述 4 步之前，**不要**在本仓库重跑拆分脚本：当前上游的 `GroupProtocol.h` / `SharePanelSdk.cpp` 已引用 `GroupSharedState`，而独立工程内没有该文件，重跑会同时打断 `SHarePanelServer` 与 `SHarePanelClient` 的构建。

### 13.4.2 服务端专属文件（拆分脚本不覆盖）

拆分脚本会重新生成 `SHarePanelServer/src/sdk/SharePanelServerSdk.cpp`，因此**只存在于服务端工程**的代码不能放在该文件里，否则重跑脚本就会被覆盖。约定如下：

| 文件 | 内容 |
|---|---|
| `SHarePanelServer/src/sdk/SharePanelServerIntermediate.cpp` | 中间服务器（= 分组服务器）的入口 `startIntermediateServer`、`IntermediateServerHandle`、上下行投递与跨组还原 |
| `SHarePanelServer/src/sdk/SharePanelServerTcpServer.cpp` | 上层服务器的 TCP 入口 `startTcpServer`：注册分组服务器账号、路由跨组流量、向成员下发分组服务器地址与分发令牌 |

拆分脚本已相应调整：服务端变体不再生成 `startTcpServer`（`srv_tcp_factory` 不再拼进服务端文件），`GroupProtocol.*`、`GroupTypes.h` 与共享状态/鉴权执行器按服务端需要同步。

> 教训：任何"只在服务端存在"的能力都必须放在上表的文件里，而不是生成文件里。

### 13.4.3 分组服务器高可用方案的位置

分组服务器（= 中间服务器）的主备切换、浮动地址、租约仲裁与客户端双通道方案，**不在本仓库**：

- 权威设计：`SHarePanelServer/docs/INTERMEDIATE_SERVER_DESIGN.md` 第 11 章（2026-12-20 决定暂缓实施，设计记录保留）；
- 客户端侧契约：`SHarePanelClient/docs/SDK_USAGE.md` 第 6.20 节。

本仓库是这两个工程的拆分来源，只提供它们共用的底层能力（分组存储、共享状态、鉴权执行器）。

# 14. 变更记录

| 版本 | 日期 | 变更内容 |
|---|---|---|
| v1.0 | 2026-11-30 | 建立统一开发文档，纳入 S/C 通讯、云同步、多平台、高密度验收、分层多接口设计 |
| v1.1 | 2026-11-30 | 消息体新增独立 `MessageDestination` 结构（quint32），定义接收范围过滤规则，并同步云信封、接口、测试追踪矩阵 |
| v1.2 | 2026-11-30 | 细化业务载荷内部结构：`PayloadHeader`、TLV Section、压缩/加密/附件规则、`IBusinessPayloadCodec` 接口及测试追踪 |
| v1.3 | 2026-11-30 | 消息体新增 `MessageBodyGuard` 固定校验字节，检测错误字节序和格式错位；更新线格式、CRC 范围、接口和追踪矩阵 |
| v1.4 | 2026-11-30 | 新增 FR-028 服务端消息转发与发送回执：广播给全部客户端（含来源客户端）、服务端时间戳与全局序号替换、最后消息体副本比较、并发序号分配与顺序保证、异常消息处理策略；同步接口对象、测试分层和追踪矩阵 |
| v1.5 | 2026-11-30 | 新增 FR-029 短消息优先权竞争扩展：保存优先权等级、Bid/Result 格式、最小间隔、服务端裁决、令牌与窗口、冲突处理和边界规则；将 `PriorityCompetition` 记入扩展模块类，并同步接口对象、测试分层和追踪矩阵 |
| v1.6 | 2026-11-30 | 新增 FR-030 多客户端高密消息最小间隔约束方案：保存并发场景、密度与间隔公式、排队/限速/调度/超限策略、公平份额、边界情况、验证方式和 `IntervalScheduler` 实现映射；同步测试分层和追踪矩阵 |
| v1.7 | 2026-11-30 | 补充高密度消息必达验收条件：明确 `ACCEPTED` 证据、顺序与去重、最小间隔密度合规、优先权令牌合规、异常注入、验收证据和补充失败判定；同步追踪矩阵 |
| v1.8 | 2026-11-30 | 新增 FR-031 基于硬件参数的客户端 GUID：定义 `IHardwareInfoCollector`、`IClientIdGenerator`、`IClientIdProvider`，实现 Windows 硬件采集、SHA-256 稳定生成、缓存刷新与异常处理；同步扩展模块、接口总览、测试分层和追踪矩阵 |
| v1.9 | 2026-11-30 | 新增 FR-032 1ms 发送间隔最大负荷实测：实现 `SharePanelLoadProbe`，记录测量方法、正确率标准、1KB 载荷实测数据、最大可承受负荷 2 客户端/约 1996 msg/s/约 1.95 MiB/s、成立条件与定时器抖动限制；同步测试分层和追踪矩阵 |
| v1.10 | 2026-11-30 | 新增 FR-033 多线程 pacing 负荷测算：实现 `SharePanelLoadProbeMT`，记录客户端线程化 + 1ms pacing 条件下 2/3/4 客户端实测数据；结论为全客户端必达时最大 2 客户端、约 1782 msg/s，但严格平均 ≤1ms 未验证通过；同步测试分层和追踪矩阵 |
| v1.11 | 2026-11-30 | 新增 FR-034 并完成协议栈代码实现：补齐 ACK/NACK、CloudEnvelope、路由、文件型 outbox/inbox、数据变换、TCP 控制通道及 MQTT/WebSocket/HTTP/Local 云传输；接入 `LocalServer` / `LocalClient`，加入单元测试与构建；补充实现状态、工程边界和硬件 GUID 到协议 ID 的稳定映射 |
| v1.12 | 2026-11-30 | 新增 FR-035 MinGW 编译器支持：使用 MinGW 13.1.0 + Qt 6.12.0 `mingw_64` 建立 `build-mingw` 独立构建，修复头文件缺失、`std::filesystem` 临时 `error_code` 与 WMI GUID 重复定义问题；全量编译与测试通过 |
| v1.13 | 2026-11-30 | 新增 FR-036 MinGW Release 压力测试复测：定位并修复来源去重键冲突、服务端 `messageId` 未全局化和 ACK 风暴；记录 1~20 客户端压力梯度。单线程必达上限 4 客户端，多线程 pacing 必达上限 8 客户端；更新追踪矩阵 |
| v1.14 | 2026-11-30 | 新增 FR-037 15ms 间隔压力测试：记录 1~80 客户端单线程与多线程 pacing 梯度；单线程必达上限 20 客户端、多线程必达上限 35 客户端；同步文档说明与追踪矩阵 |
| v1.15 | 2026-11-30 | 新增 FR-038 服务端发送 I/O shard：实现 1~8 shard、批量共享载荷扇出(支持4-8)，压力工具默认载荷改为 512B 并新增 `--io-shards`；MinGW/MSVC 编译与测试通过；实测 100 客户端 15ms/512B 仍未必达，记录当前边界与后续完整收发分片方向 |
| v1.16 | 2026-11-30 | 新增 FR-039 将有效客户端上限锁定为 35：服务端拒绝第 36 个唯一客户端，压力工具默认 35 且拒绝超限参数；35 客户端 15ms/512B/8 shard 实测 100% 送达；MinGW/MSVC 编译与测试通过 |
| v1.17 | 2026-11-30 | 新增 FR-040 显式连接拒绝：服务端向超限客户端发送 `Error` + `client_limit_reached`，客户端进入拒绝状态、停止发送并支持回调；补充 10.12 协议行为；MinGW/MSVC 编译与测试通过 |
| v1.18 | 2026-11-30 | 新增 FR-041 35 客户端多载荷多轮压力测试：256B/512B/1KB 各 3 轮，单线程与多线程 pacing 对照；明确严格必达建议 256B、512B 为近必达实用上限、1KB 不建议用于 35 客户端 |
| v1.19 | 2026-11-30 | 新增 FR-042 25ms 间隔稳定性测算：35 客户端、256B/512B/1KB 各 3 轮；多线程 pacing 三种载荷均 3/3 轮 100% 送达，平均间隔约 28ms；单线程 256B 稳定、512B 偶发抖动、1KB 不稳定 |
| v1.20 | 2026-11-30 | 新增 FR-043 客户端收发解耦：UDP 回调改为入队，新增处理线程、队列溢出保护、原子连接状态与优先权锁；多线程 pacing 改为单调时钟截止时间，平均间隔改善到约 25.5ms；MinGW/MSVC 编译与测试通过 |
| v1.36 | 2026-12-02 | 新增 FR-057：TCP 服务端按 `clientId` 定向单播；底层增加 `sendToClient`，SDK 增加 `TcpServerHandle::sendTo`；补充单播单测、示例和文档；使用 Qt MinGW 构建与测试验证 |
| v1.37 | 2026-12-12 | 新增 FR-058~062：SQLite3 分组账号数据库、唯一/自动分组 ID、客户端名称与 GUID、成员资料查询、按 GUID 定向发送；覆盖 UDP/TCP/MQTT/WebSocket；补充 group_tests 与 sdk_group_managed_chat 示例；Qt MinGW 构建与测试通过 |
| v1.38 | 2026-12-12 | 新增 FR-063~065：专用文件分块消息/编解码器、push/pull 会话状态机与服务端纯转发边界；支持 95 字节帧头、CRC32C、SHA-256、安全相对路径、断点偏移与取消；补充 file_transfer_tests 与 sdk_file_transfer 示例；Release/Debug MinGW 构建与测试通过 |
| v1.39 | 2026-12-12 | 新增 FR-066~067：独立 `administrators` 表与 `admin/admin` 超级管理员引导账号；密码使用随机盐与迭代哈希存储，管理操作要求超级管理员凭据；支持新增/删除普通管理员、列表、修改超级管理员密码与删除保护；补充 testSuperAdminManagement 与文档 |
| v1.40 | 2026-12-12 | 新增 FR-068：文件传输测试 Web 控制台；提供分组客户端列表、浏览器上传推送、指定目标目录拉取、任务进度/速率/耗时/错误、网关文件列表与下载；补充 sdk_file_transfer_web 示例与文档 |
| v1.41 | 2026-12-12 | 文件传输改为统一 `Data` 消息 Body 承载，移除独立线协议；新增 `FileBlockCodec` 与完整协议层：push/pull、列表 `list_req/entry/list_end`、文件夹同步 `sync_req/sync_plan/progress`、delete/rmdir，支持位图续传、mtime、并行段、扩展错误码，并对齐 `D:/TraeCode/FileServer` v3 与 `fsrelay/1` 语义；Release/Debug 构建与断言测试通过 |
| v1.42 | 2026-12-12 | 明确文件数据面仅支持单播，拒绝多目标/通配符/伪目标并阻止广播帧进入单播状态机；新增 MQTT 按主题发布与按主题分发入口，实现 `MqttFileBroadcast` 分组文件分发、control/data 主题规则、成员/分组过滤与错误事件；补充单播边界和广播分发测试，构建与 CTest 通过 |
| v1.43 | 2026-12-12 | 新增 FR-071：SDK 与 `sharepanel-node` 独立进程覆盖 Windows、Android、Linux x86-64、Linux arm64；SDK 导出仅依赖 Core/Network/WebSockets/Sql，非 Windows 使用 Qt 跨平台硬件采集器；独立进程支持 server/client/broadcast-send/broadcast-receive 四种模式与统一退出信号；补充四平台构建矩阵 |
| v1.44 | 2026-12-12 | 新增 FR-072 常驻内存守护程序方案：多目标进程配置、异常检测与退避重启、隔离熔断、生命周期状态机、本地 IPC 管理命令、JSONL 轮转日志、资源阈值控制、四平台开机自启映射与分阶段实现/验收标准 |
| v1.45 | 2026-12-13 | 新增 FR-073 与 5.12 数据负荷与编解码器章节：定义 `LoadBlock` / `LoadField` / `LoadProfile` / `LoadSchema` 结构与 `ILoadDataCodec` 抽象接口，新增编解码器注册工厂、SDK 别名与默认工厂；同步接口总览、Core 接口声明、测试追踪矩阵，并修正 FR-063 帧头字节数为 128 |
| v1.46 | 2026-12-13 | 实现 FR-022：业务载荷 sections 支持 LZ4 block 与 Zstd frame 压缩，内置精简第三方源码并关闭 Zstd 汇编路径；补齐 `logicalLength`/`wireLength`/`contentCrc`/`PayloadCompressed` 语义、未知算法与损坏数据拒绝、默认与自定义载荷编解码器往返测试；SDK 暴露 `PayloadCompression` 别名，`sdk_payload_codec` 示例演示 Zstd |
| v1.47 | 2026-12-13 | 分组管理不再要求账号和密码：`createGroup` 传空时自动生成 `grp-<uuid>` 内部标识与随机密码，Web 管理端只维护显示名和可选分组 ID；补充无凭据创建、客户端账号 authenticate 与 SDK 路径测试 |
| v1.48 | 2026-12-19 | 新增 PostgreSQL 分组后端与数据库抽象：`GroupStoreOptions`/`GroupDatabaseRegistry`、`QSqlGroupDirectory`、`SqliteGroupDirectory`、`PostgresGroupDirectory`、线程感知连接池与 `PostgresSchema`；节点/管理端 Web/桌面管理端接入 PostgreSQL 配置；新增 SQLite→PostgreSQL 迁移工具（备份、dry-run、单事务、行数与摘要校验、可选鉴权校验）；核心测试与 PostgreSQL 集成测试通过 |
| v1.49 | 2026-12-20 | 补齐 `verifyClientCredentials` 在 SQLite 与 PostgreSQL 两条路径上的断言覆盖（分组/显示名解析、错误密码与未知 GUID 拒绝），该接口为迁移工具迁移后鉴权校验所依赖；同步 `docs/UPGRADE_PLAN.md` 阶段 0~2 实施状态与验证记录 |
| v1.50 | 2026-12-20 | 升级方案阶段 3（共享状态与核心运行时）第一步：新增 `sc::GroupSharedState` 线程安全在线会话注册表（guid → 会话、groupId → 成员索引、传输连接索引、单 GUID 最新会话胜出、分组权限版本号）；`GroupServerController` 的 `group.list.req`/`group.send.req`/`group.data.req` 改由共享状态解析请求方与目标，数据库 `peers` 表降级为在线投影；鉴权成功即注册会话，旧会话被顶替时向旧连接下发 `group.session.replaced`，客户端收到后置 `authenticated=false` 并回调 `GroupClientConfig::sessionReplacedHandler`；`TcpServerChannel` 新增 `setDisconnectHandler`，客户端断开即释放会话并清理数据库投影；`GroupServerOptions.sharedState` 支持注入隔离的共享状态（TCP/UDP 生效，MQTT/WebSocket 仍用进程级默认）；新增 `tests/test_core/group_shared_state_tests.cpp` 覆盖注册、顶替、断连清理、并发访问、顶替通知与 TCP 端到端会话释放 |
| v1.51 | 2026-12-20 | 订正本文头部版本与 §13 章节重号（13.3 PostgreSQL / 13.4 共享状态），并标注分级服务器两级架构的权威设计在 `SHarePanelServer/docs/INTERMEDIATE_SERVER_DESIGN.md`（已实施 G0~G3），本仓库为其拆分来源 |
| v1.52 | 2026-12-20 | 阶段 3 收尾：新增 `sc::GroupAuthExecutor`（有界线程池执行分组凭据校验，密码派生移出网络事件循环）；`GroupServerController` 支持延迟响应回调（`GroupResponseSink`），SDK 的 TCP/UDP 组监听器通过 `GroupServerOptions::authExecutorThreads` 启用并把延迟应答投递回网络线程；`sharepanel-node` 启动参数改为严格解析（显式给出的非法端口/分组号直接报错，不再静默回落默认值）；`tests/test_core/group_auth_executor_tests.cpp` 覆盖执行器成功/失败/队列拒绝/并发与控制器异步、同步两条鉴权路径 |
| v1.53 | 2026-12-20 | 补 §13.4.3 指引：分组服务器主备高可用与客户端双通道方案记录在 `SHarePanelServer/docs/INTERMEDIATE_SERVER_DESIGN.md` 第 11 章与 `SHarePanelClient/docs/SDK_USAGE.md` 第 6.20 节，本仓库只提供共用的底层能力 |
