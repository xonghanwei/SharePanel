# SyncState 状态聚合变更总结（2026-12-02）

## 1. 变更范围

将播放器/房间/素材/灯光状态统一收敛到唯一根对象 `syncplayer::model::SyncState`，
共 19 个分片；对象本身只做数据记录与 JSON 编解码，业务组装全部放在上层。

- 分支：`feature/multiplatform-media`
- 提交：`d4d7533` — `feat(state): 新增 SyncState 聚合根与 v1 状态接口`
- 规模：59 个文件，+6202 / −152

## 2. 关键实现

### 2.1 模型库（model）

- `SyncState.h`：根对象 + 19 个分片，全部为纯数据 DTO。
- 每个分片提供 `toJson()` / `toJsonBody()` / `fromJson()`，输出全量字段。
- `SyncStateJson.cpp`：统一 Qt JSON 编解码、分片信封、未知字段忽略、未知枚举告警回落。
- `SyncStateGolden.cpp` + `model/tests/golden/*`：20 份 golden 基线，逐字节比对并做往返校验。

### 2.2 服务端

- `server/core/SyncStateMapper.*`：`ServerViewData` + 会话 + 素材库 + 灯光库/关联表 → `SyncState`。
- `ServerCore` 新增只读接口：
  - `GET /api/v1/state`
  - `GET /api/v1/rooms/{roomId}`
  - `GET /api/v1/materials`
  - `GET /api/v1/lighting`
  - 兼容 `/api/v1/state/...` 别名；其他路径保持 404。
- 回滚开关 `SYNC_PLAYER_STATE_JSON`：默认开启；`0/false/off/no` 时恢复旧路径（接口 404、UI 读旧视图）。

### 2.3 客户端

- `QtMultimediaPlayerRuntime::snapshot()`：生成 `source="client"` 的聚合快照，
  `rooms` 只填本端房间，包含素材、灯光缓存、时间轴、音频、就绪与传输状态。

### 2.4 UI

- 服务端会话表：在线状态、音量、静音列改从 `SyncState.rooms[].players[]` 取值。
- Android 状态文本：改读 `rooms[0]` 的 `timeline` 与 `players[0]`；开关关闭时恢复旧格式。

## 3. 验证结果

| 项目 | 结果 |
| --- | --- |
| Windows 全量构建 | 通过 |
| `sp_model_smoke` | `ok` |
| `sp_model_golden` | `ok (20 files)` + 往返校验 |
| `/api/v1/state`（默认） | 200，`part=syncState`，revision 递增 |
| `/api/v1/state`（`SYNC_PLAYER_STATE_JSON=0`） | 404（旧行为） |
| Android 目标 / APK | 构建成功 |
| 真机安装启动（AVFGNU1409401131） | 成功，无 FATAL |
| Android 全量 native 构建 | `sp_lighting_ui` 缺 Android 版 ArtNet/FFmpeg 头文件，属既有环境问题，不影响客户端目标 |

## 4. 发布状态

- 已提交，未推送 `origin`。
- 未纳入提交：`e2e-rk3576/run-*`、`materials/`、`reports/*.md`、`.trae/` 等运行产物与临时文件。
