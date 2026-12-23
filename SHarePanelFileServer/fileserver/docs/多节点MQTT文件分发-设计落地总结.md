# 多节点 MQTT 文件分发：设计落地总结

| 项目 | 内容 |
|---|---|
| 文档性质 | 技术开发文档第 15 章（多节点文件分发）设计与实现的阶段性总结 |
| 日期 | 2026-12-12 |
| 关联文档 | `云端中转文件推送拉取服务-技术开发文档.md` 第 14/15 章、`跨网段与多端联调总结.md` |
| 状态 | 第 15.15 节全部落地项已完成并验证 |

---

## 1. 一句话定位

在自研 MQTT 3.1.1 状态通道（第 14 章）之上实现**小文件批量分发**：单个节点向集群内所有在线节点
分发文件，可靠性由应用层保证（位图 + CRC + NACK + ACK，不依赖 broker 的 QoS2/离线队列）；
超过单文件阈值的任务**自动分流到云端暂存**（`CloudSpool` 上传 + 接收端巡检拉回），不占用 MQTT 通道。

## 2. 核心设计决策回顾

| 决策 | 内容 | 章节 |
|---|---|---|
| 分片大小 | 默认 128 KiB；由单包上限推导（10% 余量 + 4 KiB 对齐），随 `--cloud-mqtt-max-payload` 联动 | 15.2 |
| 主题规范 | 7 类主题（announce/control/chunk/progress/nack/ack/summary），`taskId` 为 32 位十六进制，双端按主题自路由 | 15.3–15.4 |
| 分片报文 | 二进制头 21 字节（magic `FD1` + fid/index/offset/crc32），offset 与 index 互相校验，重复包幂等丢弃 | 15.4 |
| QoS 分级 | announce/control/nack/ack 用 QoS1，chunk/progress 用 QoS0——关键信令可靠、大流量不加倍 | 15.10 |
| 三层校验 | 单包 CRC32 → 定位（offset/index/size）→ 全文件 SHA-256；提交用原子 rename，不产生半文件 | 15.7 |
| 状态机 | 发起端 12 态（Prepare→…→Done/Partial/Failed/Canceled），转换表 + 终态判定，非法流转拒绝 | 15.6 |
| 扇出成本 | MQTT 是逐订阅者单播，N 目标 × 总流量放大 N 倍 → 只适合小文件，大文件分流（阈值默认 32 MiB） | 15.1/15.11 |

## 3. 交付模块清单

| 模块 | 文件 | 职责要点 |
|---|---|---|
| 分片 | `src/distchunk.*` | 分片大小推导、切片读取、分片报文编解码、SHA-256、缺片区间压缩 |
| 任务 | `src/disttask.*` | 清单生成/校验、12 态状态机、发送窗口（默认 32 片）、重传退避（2/4/8 s、≤3 轮）、`task.json` 检查点 |
| 接收 | `src/distreceiver.*` | `.part` + 位图落盘、重复包过滤、NACK 负载生成、SHA-256 提交、路径沙箱 |
| 网络 | `src/distmanager.*` | 双端同体状态机驱动：announce/finish 栅栏、窗口调度、NACK/重报补发、ack 收集、断点续跑、静默 NACK、大文件分流 |
| 底座 | `src/cloudmqttclient.*`（扩展） | `subscribeFilter`（扩展订阅，重连自动重发）、`messageReceived` 信号、按条 QoS 重载 |
| 底座 | `src/cloudlink.*`（扩展） | `mqttClient()` / `spool()` 访问器，供分发层绑定 |

## 4. 关键机制速查

### 4.1 可靠传输闭环

```
announce(QoS1) → join 窗口 3 s（ready==0 时重播清单，≤3 次）
→ control{start} → chunk 流式发送（QoS0，窗口 32，每 tick 释放 1 名额对齐限流节奏）
→ control{finish}（QoS1 栅栏）→ 接收端有洞即 NACK → 发起端定点补发 → 新 finish 栅栏 → …
→ 位图满 → SHA-256 → 原子提交 → ack(QoS1) → 发起端收齐即收尾（否则等 COLLECT 10 s）
```

### 4.2 断线恢复（三重路径，互相兜底）

| 路径 | 触发 | 动作 |
|---|---|---|
| 位图重报 | 接收端 MQTT 重连成功且任务未过 TTL | 重报 `progress{receiving, missing}`（QoS1）→ 发起端定点补发（`recoveryResends` 计数） |
| finish 栅栏 | 发起端补发后追加新 `finish`（QoS1） | 接收端收到即重新校验提交，不会"补收完成但无人触发" |
| 静默 NACK | 接收中 5 s 无新分片且位图有洞 | 主动 NACK（`round=0`），上限 12 次后放弃（`silentNacks` 计数） |

另有 `control{replay}` 协议通路：接收端请求 → 发起端重播清单（`announceReplays` 计数）。

### 4.3 断点续跑（发起端进程重启）

- 检查点：`{storeRoot}/.fileserver/dist-task.json`，阶段级粒度（Announce/Streaming/Settle/Collect 各保存一次），终态即删除；
- 恢复：Announce/WaitJoin → 重新等待加入；Streaming → 发送计划标记排空，pump 自动转入 Settle；Settle/Repair/Collect → 直接重发 `finish`，缺片由接收端位图 NACK 驱动；
- 过期（清单 TTL）与源文件缺失 → 放弃恢复并清理检查点；
- 观测字段：`resumed`（本次进程）/ `resumedTotal`（累计恢复次数）。

### 4.4 大文件分流（云端暂存）

- 阈值：`--dist-mqtt-max-file`（1 KiB~1 GiB，默认 33554432 = 32 MiB）；
- 路由：任一文件超限 → 整个任务不走 MQTT 状态机 → 对每个（目标，文件）在线程池执行
  `CloudSpool::uploadFile` → 接收端由既有巡检（`--cloud-spool-drain`）自动拉回并校验；
- 目标集合：状态心跳在线集合（`fsrelay/nodes/+/status`，最近 90 s、不含发起端）或请求显式 `targets`；
- 约束：需要 `--cloud-spool-url`（或等效暂存配置）；暂不支持取消。

## 5. 配置项与观测字段汇总

### 5.1 配置项

| 项 | 位置 | 默认 |
|---|---|---|
| `--cloud-mqtt-max-payload` | 节点 CLI | 65536 |
| `--cloud-mqtt-min-interval` / `--cloud-mqtt-max-queue` | 节点 CLI | 200 ms / 64 条（批量分发建议 5 ms / 512） |
| `--dist-mqtt-max-file` | 节点 CLI | 33554432（32 MiB） |
| `--cloud-spool-drain` | 节点 CLI | 60 s（接收端拉取周期） |
| `--mqtt-max-payload` | 云端 CLI | 65536（**必须与节点一致**） |
| `--cloud-spool-url` 等 | 节点 CLI | 分流必需 |

### 5.2 观测字段（`GET /api/dist`，脱敏无地址）

| 位置 | 字段 |
|---|---|
| 顶层 | `activeRoute`（mqtt/spool/none） |
| sender | taskId/state/files/total/sent/ready/skipped/nacked/retryRounds/window/inflight/acks、`announceReplays`/`recoveryResends`/`nackResends`、`resumed`/`resumedTotal` |
| receiver | active/taskId/received/total/duplicates/corrupt/committed、`reReports`（断线重报）、`silentNacks`（静默 NACK） |
| spool | active/taskId/onlineNodes/items（sn/path/state/objectId/error）/done/failed/total |

### 5.3 Web 入口

| 接口/入口 | 说明 |
|---|---|
| `GET /api/dist` | 双端 + spool 状态 |
| `POST /api/dist/start` | `{"paths":[...],"targets":[...]可选}`；响应含 `route` |
| `POST /api/dist/cancel` | 取消 MQTT 任务（暂存分流任务暂不支持） |
| 网页「文件分发」卡片 | 路径输入、分发/取消按钮、2.5 s 轮询 |

## 6. 验证结果汇总

| 用例集 | 覆盖点 | 结果 |
|---|---|---|
| `P29UnitTest`（单元） | 分片推导/编解码/CRC 篡改、清单与状态机、窗口与退避、检查点往返、乱序/重复包、缺片区间、哈希失败不覆盖、沙箱与取消 | **168 项全部通过** |
| `p29distflow.py`（主链路） | 1 发起 + 3 接收：多文件分发 done、SHA 一致、取消无残留、越界拒绝、无地址泄漏 | **36/36** |
| `p29recover.py`（断线恢复） | broker 重启位图重报与补发、迟到节点 announce 重播、replay 通路、进程重启断点续跑、静默 NACK | **34/34** |
| `p30spoolroute.py`（大文件分流） | 完整云端：1.5 MB → `route=spool` 全部上传 done、巡检拉回 SHA 一致；100 KB → `route=mqtt` done；在线集合不含发起端；无地址泄漏 | **25/25** |
| 回归 | `P29UnitTest` / `P28UnitTest` / `P28CloudUnitTest` / `p29distflow` / `p29recover` | 全部 0 失败 |

## 7. 已知约束与运维注意事项

1. **云端与节点的 MQTT 单包上限必须一致**：云端 `--mqtt-max-payload` 小于节点分片（约
   `chunkSize + 21 + 主题长度 + 2`）时，分片会被云端按"负荷超限"断开，分发任务静默失败
   （p30 用例暴露，实测确认）。集成环境若用 mosquitto，默认无上限不受影响。
2. **扇出放大**：MQTT 分发的出口流量 ≈ 文件大小 × 目标数；32 MiB 阈值之上的任务应走暂存分流，
   更大的批量场景仍建议复用 TCP 隧道 + 暂存的既有能力。
3. **单任务并发**：MQTT 分发与暂存分流同一节点同时只允许一个活跃任务；重启恢复的任务未完成前
   无法发起新任务（可先取消或等待终态）。
4. **暂存分流的目标解析**：`targets="*"`（默认）依赖状态心跳在线集合，节点刚上线最多需等
   一个心跳周期（`--cloud-mqtt-status-interval`，默认 30 s，最小 5 s）才会出现在目标列表。
5. **接收端拉取依赖 TCP 隧道在线**：暂存巡检在隧道握手完成后运行；纯 MQTT 接入的节点不会
   自动拉取暂存对象。
6. **检查点粒度为阶段级**：分片级进度不落盘；重启恢复后由接收端位图 NACK 补齐差异，代价是
   一次全量缺片核对（对大任务多一轮 finish 栅栏往返）。

## 8. 演进项落地情况（2026-12-12 全部完成）

- ~~接收端进程重启后从磁盘 `.part` 恢复位图~~ **已落地（R1）**：
  位图检查点落盘 `.fileserver/dist-recv/{taskId}.json`（begin 占位、每 32 片、NACK 前），
  重启后扫描 → replay → 位图恢复 → `receiving` 重报续收；观测字段 `receiver.resumedTotal`。
- ~~发送窗口自适应~~ **已落地（R2）**：`DistTask::adjustWindow` 按 NACK 率每 64 样本调整
  （>5% 减半至下限 8、零 NACK 翻倍恢复至上限），决策逻辑有单元测试覆盖。
- ~~暂存分流任务的取消与失败自动重推~~ **已落地（R3）**：逻辑取消（运行中上传自然结束被忽略）+
  失败重推 ≤2 次（30 s 间隔、`attempts` 计数、快照 `spool.canceled`）。
- ~~summary 主题全局汇总报文~~ **已落地（R4）**：`fsdist/v1/summary/{taskId}`（QoS1），
  含 totalNodes/success/failed/skipped/bytes/elapsedMs，端到端已验证。

回归基线更新：`P29UnitTest` 203 项、`p29distflow` 42 项、`p29recover` 42 项、`p30spoolroute` 25 项，
全部 0 失败。当前唯一保留的观测项：控制台中文输出在部分代码页下显示乱码（日志文件 UTF-8 不受影响）。
