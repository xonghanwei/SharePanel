# FileServer Web 控制台与桌面 UI 设计

## 12. Web 控制台与桌面 UI 设计

### 12.1 总体架构

| 层 | 组件 | 说明 |
|---|---|---|
| Web 控制台 | `fileserver/src/webui.h` + `fileserver/src/httpserver.cpp` | 已内嵌于 `FileServer.exe`，默认 `--http-port 9601`（生产 19606），单文件 HTML/CSS/JS，无外部依赖 |
| 桌面 UI | `fileserver-ui/main.cpp`（`FileServerUI.exe`） | 新增 Qt Widgets 桌面端，与 Web 同时运行、共用同一 HTTP API |
| 数据面 | `FileServer` 协议服务（默认 9600 / 生产 19605） | SDK `FileTransferService` 文件传输、节点发现、种子、云服务、分发 |

Web 与桌面 UI 均不直连本地文件系统，统一通过 `http://<host>:<port>/api/*` 访问文件服务，因此两侧显示同一份节点、目录、传输与日志数据，操作实时同步。

### 12.2 Web 控制台（已有，复用）

- 顶部：本机 SN（只读）、节点名称编辑、任务计数、日志开关、刷新、时钟。
- 左栏：终端节点树（含拉取目录/文件、勾选批量拉取）、种子节点（跨网段）、云服务器连接（TCP/MQTT）、文件分发。
- 右栏：根目录选择与管理、上传文件、新建文件夹、返回上级、面包屑、文件表（下载/预览/重命名/删除/推送）、批量传输对话框、上传与传输进度。
- 底部：运行日志面板（级别筛选、搜索、导出）与传输任务抽屉。

主要 API：`/api/state`、`/api/nodes`、`/api/tree?path=&root=`、`/api/peer/tree?peerId=&path=`、`/api/transfers`、`/api/logs?since=&limit=`、`/api/cloud`、`/api/dist`、`/upload?dir=&name=&root=`、`/download?path=&root=`、`/raw`、`/api/fs/mkdir|delete|rename`、`/api/roots/*`、`/api/node/name`、`/api/transfer`、`/api/cloud/*`、`/api/dist/*`。

### 12.3 桌面 UI（新增）

- 工程：`fileserver-ui/fileserver-ui.pro`，Qt6 Widgets + Network，产物 `bin/FileServerUI.exe`，不修改 `fileserver.pro` 的 headless 桌面服务端定位。
- 启动：
  ```bash
  FileServerUI.exe --host 127.0.0.1 --port 9601
  # 生产：
  FileServerUI.exe --host 192.168.1.13 --port 19606
  # 无界面自检：
  FileServerUI.exe --host 127.0.0.1 --port 9601 --self-test-ms 2500
  ```
- 布局与 Web 对齐：顶部标题/SN(只读)/节点名称/任务/刷新；左侧终端节点、种子、云服务器状态、文件分发、运行日志；右侧根目录选择、上传文件、新建文件夹、返回上级、自动刷新、路径面包屑、文件表（下载/重命名/删除/推送）。
- 操作全部经现有 HTTP API 完成，沿用服务端路径校验（`store-dir` 内相对路径、拒绝 `..` 与绝对路径）。

### 12.4 验证

| 场景 | 结果 |
|---|---|
| 生产 Web `http://192.168.1.13:19606/` | 200，67KB 页面，节点/目录/上传/日志面板齐全 |
| `FileServerUI.exe --host 192.168.1.13 --port 19606 --self-test-ms 3000` | `UI_READY requests=14 nodes=1 entries=0`，与 Web 同时可用 |
| 本地实启 FileServer（19695/19696，临时 store-dir 含 `hello.txt`） | Web `/api/tree` 与桌面 UI 均读到 `hello.txt`（`UI_READY ... entries=1`） |
