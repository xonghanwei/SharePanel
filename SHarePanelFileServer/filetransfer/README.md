# FileTransferTool 使用说明

兼具服务端与客户端能力的无 UI 命令行文件传输工具：**每个实例都在指定端口监听**，同时可以主动 **send（推送）** 或 **pull（拉取）** 文件。所有行为均由命令行参数驱动，不使用图形界面。

完整的需求、架构、协议与错误码定义见 [文件传输工具开发文档](../docs/文件传输工具开发文档.md)。

## 1. 特性

- 双角色：启动即监听（`--listen-port`），有 `--op` 时同时作为发起方；发起方始终是 TCP 客户端（send / pull 都是主动连接目标）
- `send`：把本地文件推送到目标终端，按 `--dest` 保存到目标终端的 `--store-dir` 下
- `pull`：向目标终端请求文件，保存到本地 `--dest`
- SHA-256 完整性校验，校验通过后才把临时文件 `.part` 原子改名为最终文件
- 断点续传：中断后重跑同一命令，按 `<目标文件>.part` 大小继续
- 流式读取 + 写入背压（2 MiB 水位），不把整文件载入内存
- 幂等：目标文件已存在且哈希一致时直接返回 `ok(skipped=true)`
- 路径安全：默认只允许目标终端 `store-dir` 内的相对路径，拒绝绝对路径与 `..` 越界
- 跨平台：Qt 5.15 / core + network，Windows / Linux / macOS 均可构建

## 2. 构建

### Windows（MinGW，本仓库使用的工具链）

```powershell
mkdir build-ftool
cd build-ftool
C:\Qt\5.15.2\mingw81_64\bin\qmake.exe ..\filetransfer\filetransfer.pro -o Makefile
C:\Qt\Tools\mingw810_64\bin\mingw32-make.exe -j8
```

产物：`bin\FileTransferTool.exe`。

### Linux / macOS

```bash
mkdir -p build-ftool && cd build-ftool
qmake ../filetransfer/filetransfer.pro
make -j8
```

### 运行依赖

程序依赖 `Qt5Core.dll`、`Qt5Network.dll`。两种方式任选：

1. 把 Qt 的 `bin` 目录加入 `PATH`（本仓库其它 Qt 程序的运行方式）；
2. 或使用 `windeployqt` 复制依赖：

```powershell
C:\Qt\5.15.2\mingw81_64\bin\windeployqt.exe bin\FileTransferTool.exe
```

## 3. 命令行参数

| 参数 | 取值 | 默认 | 说明 |
|---|---|---|---|
| `--listen-port <port>` | 0~65535 | `9600` | 本实例监听端口；`0` 表示不监听 |
| `--listen-address <addr>` | IP/地址 | `0.0.0.0` | 监听绑定地址（`127.0.0.1` 仅限本机） |
| `--op <mode>` | `send`/`pull` | 无 | 操作类型；缺省为“仅监听” |
| `--host <host>` | IP/主机名 | 无 | 目标终端地址（send/pull 必填） |
| `--port <port>` | 1~65535 | `9600` | 目标终端监听端口 |
| `--source <path>` | 文件路径 | 无 | send：本地源文件（必填） |
| `--remote <path>` | 相对路径 | 无 | pull：目标终端上的文件（相对其 `store-dir`，必填） |
| `--dest <path>` | 路径 | 见说明 | send：远端保存相对路径（默认源文件名）；pull：本地保存路径（默认远端文件名） |
| `--store-dir <dir>` | 目录 | 当前目录 | 本实例对外/接收文件的根目录 |
| `--no-resume` | 开关 | 关闭 | 禁用断点续传，忽略已有 `.part` 从头传输 |
| `--overwrite` | 开关 | 关闭 | 允许覆盖已存在的最终文件（发起方或接收方均可放开） |
| `--allow-any-path` | 开关 | 关闭 | **接收端**放开路径限制，允许远端使用绝对路径 |
| `--timeout <sec>` | 1~3600 | `30` | 连接超时与传输空闲超时 |
| `--chunk <bytes>` | 1024~4194304 | `65536` | 数据帧负载大小 |
| `--verbose` | 开关 | 关闭 | 输出协议级调试日志（stderr） |
| `-v, --version` | 开关 | — | 打印版本后退出 |
| `-h, --help` | 开关 | — | 打印帮助后退出 |

约束：

- `--op send` 必须给 `--host` 与 `--source`；
- `--op pull` 必须给 `--host` 与 `--remote`；
- `--listen-port 0` 且无 `--op` 时没有可执行任务，直接报错退出（退出码 1）。

## 4. 快速开始（同一台机器两个实例）

准备一个文件，例如 `.\demo.mp4`。

**实例 A：在 9701 端口监听，接收目录为 `share-a`**

```powershell
.\bin\FileTransferTool.exe --listen-port 9701 --store-dir .\share-a
```

**实例 B：把 `demo.mp4` 推送给 A**

```powershell
.\bin\FileTransferTool.exe --listen-port 0 --op send --host 127.0.0.1 --port 9701 `
    --source .\demo.mp4 --dest demo.mp4
```

A 侧输出 `接收完成：demo.mp4`，B 侧输出 `发送完成：demo.mp4（SHA-256 校验通过）`。

**实例 C：从 A 拉取文件到本地**

```powershell
.\bin\FileTransferTool.exe --listen-port 0 --op pull --host 127.0.0.1 --port 9701 `
    --remote demo.mp4 --dest .\downloaded.mp4
```

如果本机防火墙放行，把 `--host 127.0.0.1` 换成对方的 IP 即可跨机传输；两个实例默认都在 9600 监听，同机演示时请用不同端口（或 `--listen-port 0`）。

## 5. 典型用法

**断点续传（自动）**

1. 传输中断后，接收端保留 `share-a\demo.mp4.part`；
2. 重新执行同一条 send/pull 命令即可，日志会显示 `断点续传：从 x MB 继续发送/接收`；
3. 完成后重新计算 SHA-256，校验通过才 `.part → demo.mp4`。

注意：`.part` 若被外部篡改，最终校验会失败（退出码 5），需删除该 `.part` 后重传。

**覆盖已存在文件**

```powershell
.\bin\FileTransferTool.exe --listen-port 0 --op send --host 192.168.1.10 --port 9600 `
    --source .\demo.mp4 --dest demo.mp4 --overwrite
```

不加 `--overwrite` 时：若远端同名文件哈希一致则跳过（退出码 0）；不一致则返回 `exists`（退出码 3）。

**拉取绝对路径（接收端需放开）**

接收端：

```powershell
.\bin\FileTransferTool.exe --listen-port 9701 --store-dir .\share-a --allow-any-path
```

发起端：

```powershell
.\bin\FileTransferTool.exe --listen-port 0 --op pull --host 127.0.0.1 --port 9701 `
    --remote "D:\data\report.pdf" --dest .\report.pdf
```

**固定本机监听（只接受本机连接）**

```powershell
.\bin\FileTransferTool.exe --listen-port 9701 --listen-address 127.0.0.1 --store-dir .\share-a
```

## 6. 输出与日志

- stdout：状态与进度（`进度 61%  4.3 MB/s  6.4 MB/10.0 MB`，`\r` 覆盖刷新）
- stderr：错误与 `--verbose` 协议调试日志
- 每条状态带 `HH:mm:ss` 时间戳；Windows 控制台自动切换 UTF-8 代码页避免中文乱码

## 7. 退出码

| 退出码 | 含义 |
|---|---|
| `0` | 成功（含目标已存在且哈希一致时的跳过） |
| `1` | 参数错误 / 监听启动失败（端口占用等） |
| `2` | 连接失败或连接超时 |
| `3` | 远端拒绝（`not_found` / `exists` / `bad_request` / `io_error` / `unsupported`） |
| `4` | 本地文件错误（源文件不存在、无法写入等） |
| `5` | 完整性校验失败（SHA-256 不一致） |
| `6` | 操作超时（`--timeout` 秒内无数据交互） |
| `7` | 网络中断（传输过程中连接断开） |

`error.code` 与退出码的对照见开发文档第 5 章。

## 8. 故障排查

| 现象 | 处理 |
|---|---|
| `监听启动失败（端口 x）：The bound address is already in use` | 换 `--listen-port`，或结束占用该端口的进程（`Get-NetTCPConnection -LocalPort x`） |
| `连接目标失败：Connection refused` / `连接超时` | 确认对端已启动、`--host`/`--port` 正确、防火墙放行 |
| `[not_found] 目标文件不存在` | 对端 `--store-dir` 与 `--remote` 的路径不匹配；默认只接受相对其 `store-dir` 的路径 |
| `[exists] 目标文件已存在` | 加 `--overwrite`，或先删除/改名目标文件 |
| `[bad_request] 不允许绝对路径` / `路径越界` | 用相对路径；确需绝对路径时在**接收端**加 `--allow-any-path` |
| `[hash_mismatch]` 或退出码 5 | 删除接收端 `.part` 后重传（可能被外部修改或磁盘异常） |
| 传输中途退出码 7 | 对端关闭/网络抖动；重跑同一命令即从 `.part` 续传 |
| 中文乱码（旧版 cmd） | `chcp 65001` 后重试（程序自身已设置控制台为 UTF-8） |
| 程序无法启动，缺少 `Qt5Core.dll` | 见第 2 节“运行依赖” |

## 9. 协议速览

- TCP 长连接；控制帧为一行 UTF-8 JSON（以 `\n` 结束），数据帧为 JSON 头 + `len` 字节原始负载
- 消息：`req` → `ready` → `data`* → `done` → `ok`，失败为 `error`
- 请求包含 `v`(协议版本)、`op`、`path`、`size`、`sha256`、`offset`、`resume`、`overwrite`
- `ready` 回传服务端决定的续传 `offset` 与文件 `sha256`
- 完整字段与示例见开发文档第 4 章

## 10. 安全提示

协议为明文 TCP，不含鉴权与加密，仅建议在可信局域网或测试环境使用。默认限制只能访问接收端 `--store-dir` 内的相对路径；`--allow-any-path` 会放开该限制，生产环境不建议开启。

多文件批量传输（批量模块 + 测试 UI + 自动化测试）见 [多文件批量传输使用说明](多文件批量传输使用说明.md)。
