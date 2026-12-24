# Spec：Follow 动态轮间（动态优先 + 固定兜底）

> 状态：待用户批准后执行。
> 目标：把轮间间隔从「固定配置」改为「动态优先」——以主播端本轮 Prepare→Ready 实际加载耗时为基准，额外加 1s 缓冲；固定配置仅在无测量或异常时兜底。
> 纪律：外科手术式改动；不改协议、不改客户端、不改固定配置默认值；只动 Follow 路径，Sync-Lock 保持原行为。

## 1. 口径（用户已明确）

1. 动态轮间 = 主播 `Ready` 时刻 − 本轮 `Prepare` 下发时刻 + 1s。
2. 动态值优先：一旦测得，即可短于固定配置；固定配置只在「无测量」或「加载超时异常」时作为兜底。
3. 自动播放同样使用动态轮间；自动模式固定 1s 仅作兜底。
4. 主播仍在加载（未 Ready 且加载超时未到）时，起播门不得判失败、不得踢人、不得解散房间。
5. 加载超时（沿用 `followLoadAckTimeoutUs_`，现网 3s）后仍无 Ready，保留原兜底：踢主播并解散。
6. 不做协议升版、不改客户端行为。
7. 固定兜底统一走配置项 `followInterRoundWindowSec`（约定默认 10s）；自动播放不再硬编码 1s，与手动模式共用该配置。

## 2. 常量

文件：`server/include/syncplayer/servercatalog/RoomContracts.h`

- 在 `kAutoPlayInterRoundWindowUs` 旁新增：
  ```cpp
  // Follow 动态轮间缓冲：主播本轮加载完成后再等 1s。
  inline constexpr protocol::MonoUs kDynamicInterRoundBufferUs = 1'000'000;
  ```

## 3. 房间管家：测量与查询

文件：`server/include/syncplayer/servercatalog/ServerRoomManager.h`

- 成员变量（放在 `followHostLoadDeadlineUs_` 附近）：
  ```cpp
  // 动态轮间测量：本轮 Prepare 发给主播的时刻、主播 Ready 时刻；0=未测量。
  protocol::MonoUs followHostPrepareSentUs_ = 0;
  protocol::MonoUs followHostReadyUs_ = 0;
  ```
- 新增公开接口（放在 `noteFollowLoaded` 附近）：
  ```cpp
  // 本轮 Prepare 已下发：重置动态测量起点，并武装主播加载超时。
  void noteFollowPrepareSent(protocol::MonoUs nowMonoUs);
  // 动态起播截止：主播 Ready + 1s；无有效测量返回 0（调用方回退固定配置）。
  protocol::MonoUs followDynamicStartDeadlineUs() const noexcept;
  // 主播本轮加载未就绪且加载超时未到：起播门不得判失败。
  bool followHostLoadPending(protocol::MonoUs nowMonoUs) const noexcept;
  ```

文件：`server/src/servercatalog/ServerRoomManager.cpp`

1. 实现 `noteFollowPrepareSent`（放在 `armFollowLoadDeadline` 之后）：
   - `if (!followMode_) return;`
   - `followHostPrepareSentUs_ = nowMonoUs; followHostReadyUs_ = 0;`
   - 调用 `armFollowLoadDeadline(protocol::Role::Host, protocol::kNullGuid, nowMonoUs);`
     （Host 分支忽略 sessionId；保证随后 `Ready` 的 `loadPending` 为真，从而记录 Ready。）
2. 修改 `noteFollowLoaded` 的 Host 分支：
   - 记录 `followHostReadyUs_ = transport::steadyNowMonoUs();`
   - 保留 `followHostLoadDeadlineUs_ = 0;`
   - 新增诊断：`diagnose("inter-round-load room=" + roomId + " loadUs=" + (ready-sent) + " intervalUs=" + (ready-sent+kDynamicInterRoundBufferUs))`，仅在 `followHostPrepareSentUs_ != 0 && ready >= sent` 时输出。
3. 实现 `followDynamicStartDeadlineUs`：
   ```cpp
   if (!followMode_) return 0;
   if (followHostPrepareSentUs_ == 0 || followHostReadyUs_ < followHostPrepareSentUs_) return 0;
   return followHostReadyUs_ + kDynamicInterRoundBufferUs;
   ```
4. 实现 `followHostLoadPending`：
   ```cpp
   return followMode_ && followHostLoadDeadlineUs_ != 0 && nowMonoUs < followHostLoadDeadlineUs_;
   ```
5. 复位：主播离开分支（约 315-325 行）与房间转空分支（约 348-361 行）各追加
   `followHostPrepareSentUs_ = 0; followHostReadyUs_ = 0;`

## 4. 编排层：起播门改造

文件：`server/src/servercatalog/ServerRoomCatalog.cpp`

### 4.1 `beginRound`（约 1260-1280 行，Follow 分支）

- 在确认 `armHostAck(...)` 成功、逐人下发 Prepare 之前，调用：
  ```cpp
  manager->noteFollowPrepareSent(now);
  ```
- 放在 `if (armHostAck(roomId, outbound, false)) { ... }` 块内、发送循环之前；`armHostAck` 失败（主播断线）时不重置测量。

### 4.2 起播门（约 1938-1955 行）

改为「动态优先 + 固定兜底 + 加载中不踢人」：

```cpp
bool channelOpen = false;
if (config_.followJoinWindowUs > 0 && manager->followJoinWindowOpen(nowMonoUs)) {
    channelOpen = true;
}
// 动态优先：有测量用 Ready+1s；否则回退固定轮间窗口。
protocol::MonoUs interRoundWaitUntil = manager->followDynamicStartDeadlineUs();
if (interRoundWaitUntil == 0) {
    const auto gap = followInterRoundDeadlineUs_.find(roomId);
    if (gap != followInterRoundDeadlineUs_.end()) {
        interRoundWaitUntil = gap->second;
    }
}
if (interRoundWaitUntil != 0 && nowMonoUs < interRoundWaitUntil) {
    channelOpen = true;
}
if (channelOpen) {
    continue;
}
// 主播仍在加载（未 Ready 且 3s 加载超时未到）：不判失败、不踢人，继续等待。
if (manager->followHostLoadPending(nowMonoUs)) {
    continue;
}
const bool hostReady = manager->finalizeFollowStartGate(nowMonoUs);
if (!hostReady) {
    continue;
}
```

### 4.3 起播前的二次轮间检查（约 1974-1979 行）

使用同一套「动态优先 + 固定兜底」口径，避免动态值短于配置时被旧固定窗口二次挡住：

```cpp
if (!synclock) {
    protocol::MonoUs interRoundWaitUntil = manager->followDynamicStartDeadlineUs();
    if (interRoundWaitUntil == 0) {
        const auto gap = followInterRoundDeadlineUs_.find(roomId);
        if (gap != followInterRoundDeadlineUs_.end()) {
            interRoundWaitUntil = gap->second;
        }
    }
    if (interRoundWaitUntil != 0 && nowMonoUs < interRoundWaitUntil) {
        continue;
    }
}
```

### 4.4 起播成功日志（约 1997-1998 行）

- 保留 `followInterRoundDeadlineUs_.erase(roomId);`
- 追加一次诊断（仅 Follow）：
  ```cpp
  diagnose("inter-round-start room=" + std::to_string(roomId) +
           " dynamic=" + std::to_string(manager->followDynamicStartDeadlineUs() != 0));
  ```

## 5. 行为语义

| 场景 | 行为 |
| --- | --- |
| 主播 Ready，动态值早于固定窗口 | 到 `Ready+1s` 即起播（动态优先，可短于配置） |
| 主播 Ready，动态值晚于固定窗口 | 等到 `Ready+1s` 再起播 |
| 主播未 Ready，固定窗口已过，加载未超时 | 继续等待，不踢人不解散 |
| 主播未 Ready，加载超时（3s）已过 | 走原 `finalizeFollowStartGate` 兜底：踢主播、解散 |
| 本轮无测量（如 `followLoadAckTimeoutUs_==0`） | 回退固定轮间窗口 |
| 自动播放 | 同上；固定兜底仍是 1s |
| Sync-Lock | 完全不受影响 |

## 6. 验证方案

### 6.1 构建

- 构建现有目标（以仓库 build 目录实际为准）：`cmake --build build`；确认 `sp_server_catalog` 等目标退出码 0。
- 将产物复制到 `build\deploy\SyncPlayer`（与既有部署一致）。

### 6.2 单元/回归

- 运行 `ctest`（至少 catalog 相关用例），记录通过数与退出码。

### 6.3 全场景运行验证

素材：720p（由现有片源转码）、`2K片源.mp4`、4K（`NEC_1021_4k.mp4` 或 `海底4K3维.mp4`）。

矩阵：
- 网络：直连 / 限速（约 8 Mbps）/ 增加延迟（约 150ms RTT）。
- 模式：manual / auto。
- 规模：1 主播 + 2 分播（网络场景）；另跑 1 次 auto 5 分播全量程。

采集：服务端诊断日志中的 `inter-round-load`、`inter-round-arm`、`inter-round-start`、`prepare`、`finished`，以及是否存在起播门踢人/`reason=no-host` 解散。

判定（每轮）：
1. `实际起播时刻 − Prepare 下发时刻 ≈ loadUs + 1s`（容差按调度拍，记录实测值）。
2. 动态值短于固定配置的轮次，确实提前起播。
3. 无「未 Ready 被踢 / 房间被解散」。
4. 所有分播在起播前 Ready；Playing 位置偏差不劣于基线。
5. 300 轮次内无卡死、无 `followHostLoadPending` 长期挂起。

### 6.4 报告与清理

- 输出 `reports/follow-dynamic-interval-20261201.md`：场景表（分辨率×网络×模式）、每轮 load/动态间隔/固定兜底/实际轮间/是否踢人/偏差，以及可行性、稳定性、体验结论。
- 清理临时素材目录、临时脚本与残留进程。

## 7. 不做（范围外）

- 不改协议字段与版本。
- 不改客户端上报逻辑。
- 不调整 `followLoadAckTimeoutSec` 的默认值；`followInterRoundWindowSec` 保持“配置项约定”，默认 10s。
- 不重构 Follow 其他门控（首窗、播放回执）。

## 8. 风险与已知边界

- Ready 早于 Prepare（缓存命中）时不产生测量，回退固定窗口，属预期。
- 旧轮次迟到的 Ready 可能在极窄窗口内被记为新轮 Ready；沿用现有 `loadPending` 判定，不额外扩围。
- `followLoadAckTimeoutUs_ == 0` 时无动态测量，全部回退固定配置。

## 9. 回退

- 所有改动仅集中在 4 个文件，可按文件级 diff 回退；新增字段/接口删除即可恢复原固定轮间行为。
