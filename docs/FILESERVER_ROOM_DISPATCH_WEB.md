# 文件服务器房间分发 Web 页面设计方案

日期：2026-12-24
约束：**文件服务器现有 C++ 代码与既有 Web 页面保持不变**；新增页面为独立静态文件，不新增进程、不改协议、不改 systemd 托管清单。

## 1. 访问入口与部署方式

| 项 | 值 |
|---|---|
| 页面源码 | `SHarePanelFileServer/fileserver/web/room-dispatch.html` |
| 远程部署路径 | `/home/xong/spgs-data/files/.web/room-dispatch.html` |
| 旧 Qt Web 入口 | `http://192.168.1.13:19606/raw?root=0&path=.web/room-dispatch.html` |
| Drogon 并行入口 | `http://192.168.1.13:19638/raw?root=0&path=.web/room-dispatch.html` |

原理：文件服务器现有 `GET /raw?root=0&path=<相对路径>` 以 `inline` 方式返回 `store-dir` 下文件，并按后缀设置 `text/html; charset=utf-8`（`root=0` 走内联 MIME 分支；省略 `root` 会走附件下载分支）。将页面放在隐藏目录 `.web/`（文件列表自动跳过隐藏项），即可零 C++ 改动提供新页面；旧栈与 P4 Drogon 栈共用同一 dispatcher，两个入口一致。

## 2. 页面结构（三栏 + 顶部状态条 + 底部任务记录）

```
┌────────────────────────────────────────────────────────────────────────────┐
│ 标题 / 服务连接状态(FS·AV·WS) / 房间选择 / 刷新 / 服务地址配置 / 数据流说明   │
├───────────────┬──────────────────────────────────┬─────────────────────────┤
│ 左栏           │ 中栏                              │ 右栏                     │
│ 在线终端       │ 房间文件库（按房间号隔离）          │ 分发控制台               │
│               │                                  │                         │
│ 房间摘要       │ 来源切换：                         │ 已选文件(可移除)         │
│ 主播/分播列表  │  A. 文件服务器房间目录(默认)        │ 已选终端(可移除)         │
│ 角色/状态/帧   │  B. 音视频房间媒体目录              │ 推送按钮 + 进度          │
│ 复选框多选     │ 音频 / 视频 / 灯光 分类 Tab         │ 一键初始化房间目录        │
│ 全选/仅主播/   │ 文件列表 · 大小 · 勾选              │ 文件服务器节点状态        │
│ 仅分播         │ 上传本地 / 下载 / 刷新 / 删除       │ 任务与事件日志           │
└───────────────┴──────────────────────────────────┴─────────────────────────┘
```

## 3. 模块交互关系与数据流向

### 3.1 终端状态流（左栏，按房间号分组 + 身份融合）

```
主播 / 分播客户端 ──注册/心跳──▶ 接入服务器 (18080 · 19636)
   │                              │ GET /api/clients（免登录 + CORS）
   │ 状态上报 / 心跳 / 视频帧      │ 提供 IP / MAC / 账号 / 名称 / 连接时间 / 在线时长
   ▼                              ▼
音视频管理服务器 (19610 控制面 · 19611 WS)      ──按 GUID 关联──┐
   │ GET /api/rooms, GET /api/players, GET /api/frame            │
   │ WS /ws/monitor -> monitor.tick                              │
   ▼                                                            ▼
新 Web 页面左栏：按房间号分组展示所有房间的主播/分播
   · 房间标题：房间号 / 分组号 / 在线数（点击房间组头可切换当前房间）
   · 终端卡片：名称、ID(GUID)、账号、IP、MAC、连接时间、在线时长、角色/状态、实时画面
   · 非主播/分播的其他接入客户端单列展示
```
- `/api/players` 提供房间号、GUID、名称、账号、主播/分播与播放状态；`/api/clients` 提供 IP、MAC、GUID、账号、名称、连接时间、在线时长；页面按 `guid` 关联两处数据，任一来源缺失时以 `-` 占位，不阻断显示。
- 房间切换会重置「已选终端」，并驱动中栏文件目录与右栏推送目标同步切换；非当前房间的终端复选框禁用，避免跨房间误推。
- WS 收到 `monitor.tick` 后增量刷新房间/终端/媒体状态；断线 3 秒自动重连；页面每 5 秒轮询一次接入服务器以更新在线时长。

### 3.2 文件服务器房间目录流（中栏 A，默认）

```
浏览器本地文件
   │ POST /upload?dir=room-<roomId>-<groupId>/<音频|视频|灯光>&name=<file>
   ▼
文件服务器 store-dir (/home/xong/spgs-data/files)
   │ GET /api/tree?root=0&path=room-<roomId>-<groupId>/<分类>
   │ GET /download?path=... / POST /api/fs/mkdir / POST /api/fs/delete
   ▼
新 Web 页面中栏（仅显示当前房间 + 当前分类的文件）
```
- 目录命名与音视频管理服务器 `mediaRoot` 保持一致：`room-<roomId>-<groupId>/{音频,视频,灯光}`。
- 「一键初始化房间目录」调用 `POST /api/fs/mkdir`（`root` 取 `/api/state.roots[0].index`）创建房间与三类子目录。
- 上传前自动确保目标目录存在；支持大文件分片续传（`offset`/`total`、409 续传协商）与上传进度条。
- 下载走 `GET /download?path=<相对路径>`，保留 `Content-Disposition` 文件名。

### 3.3 音视频房间媒体目录流（中栏 B）

```
浏览器本地文件
   │ POST /api/upload?groupId=<gid>&category=<音频|视频|灯光>&path=<file>
   ▼
音视频管理服务器 <mediaRoot>/<分类>/
   │ GET /api/files?groupId=<gid>&category=<分类>
   ▼
新 Web 页面中栏（房间隔离，与播放器推送链路同源）
```
- 该来源直接位于推送链路源头，适合 256MB 以内素材快速上传并推送。
- 提供该来源文件的「下载到本地」：由于音视频管理服务器不提供房间文件下载接口，页面通过「加入文件服务器」按钮把文件以 Blob 形式经 `POST /upload` 存入文件服务器房间目录后下载；或直接先选中后推送。

### 3.4 多终端推送流（右栏）

```
中栏选中文件（可多个）
        │  来源 A（文件服务器房间目录）：
        │    1) GET /download?path=... -> Blob
        │    2) POST /api/upload?groupId=&category=&path=  （写入音视频房间媒体目录）
        │  来源 B（音视频房间媒体目录）：跳过步骤 1~2
        ▼
音视频管理服务器 /api/file-command
   POST {kind:"file.command", op:"push", groupId, category, path, targetGuid}
   （对左栏勾选的每个主播/分播逐一调用）
        ▼
主播（SDK FileTransferService）
        ▼
房间内分播同步副本
```
- 推送目标支持「全选 / 仅主播 / 仅分播 / 自定义勾选」；每个目标独立展示成功/失败原因，互不影响。
- 推送前校验：必须已选择房间、至少一个文件、至少一个在线终端；来源 A 文件若中转上传失败则中止该文件的推送并标明原因。
- 推送完成后触发一次房间/终端/媒体刷新，并显示耗时与成功计数。

## 4. 已用现有 API 清单

| 服务 | 方法 | 路径 | 用途 |
|---|---|---|---|
| 接入服务器 | GET / OPTIONS | `/api/clients` | 免登录查询全部接入客户端的 IP/MAC/ID/账号/连接时间/在线时长；仅在 `adminwebserver.h` 增加 CORS 响应头 |
| 文件服务器 | GET | `/api/state` | 根目录索引、节点名、存储路径 |
| 文件服务器 | GET | `/api/nodes` | 集群节点在线状态 |
| 文件服务器 | GET | `/api/tree?root=&path=` | 房间分类目录文件清单 |
| 文件服务器 | POST | `/api/fs/mkdir` | 初始化房间与音频/视频/灯光目录 |
| 文件服务器 | POST | `/api/fs/delete` | 删除选中文件 |
| 文件服务器 | POST | `/upload?dir=&name=&offset=&total=` | 本地上传（含分片续传） |
| 文件服务器 | GET | `/download?path=` | 下载文件 / 中转推送源 |
| 音视频管理 | GET | `/api/state`、`/api/rooms` | 房间清单与限额 |
| 音视频管理 | GET | `/api/players` | 在线主播/分播与状态 |
| 音视频管理 | GET | `/api/frame?groupId=&guid=` | 终端实时画面缩略图 |
| 音视频管理 | GET | `/api/files?groupId=&category=` | 房间媒体目录文件清单 |
| 音视频管理 | POST | `/api/upload?groupId=&category=&path=` | 上传素材到房间媒体目录 |
| 音视频管理 | POST | `/api/file-command` | 向指定终端推送文件 |
| 音视频管理 | WS | `19611/ws/monitor` | 实时 tick 驱动刷新 |

## 5. 配置项与容错

- 顶部「服务设置」可调整文件服务器地址（默认 `location.origin`）、音视频管理服务器地址（默认 `http://192.168.1.13:19610`）、接入服务器地址（默认 `http://192.168.1.13:18080`）与 WS 端口（默认 `19611`），保存在 `localStorage`，便于局域网其他 PC 直接打开。
- 跨域说明：页面同源访问文件服务器，音视频管理服务器与接入服务器为不同端口，故在**公共分组 Web 基类** `GroupServerWebBase` 与接入服务器 `AdminWebServer` 补充 `Access-Control-Allow-Origin: *` 与 `OPTIONS` 预检响应（旧 Qt Web 与 Drogon 并行端口均生效）；**文件服务器 C++ 代码零改动**。
- 所有请求设置超时与错误提示；连接失败显示状态灯与可重试提示，不影响另一数据源独立使用。
- 房间号、分类、文件名均做转义与路径白名单校验（仅允许房间目录与音频/视频/灯光三类），禁止路径穿越。
- 页面无第三方依赖、无前端构建链，与项目其余 Web 页面技术栈一致。
