# SharePanel Supervisor

通用进程守护进程：按 JSON 配置拉起、监控并恢复**任意多个**子进程。它不解析被守护进程的业务载荷，只管理进程生命周期。

> 生产定位：守护进程是**守护服务器程序**，仅托管 7 台服务器（接入服务器、网关管理服务器、音视频管理服务器、表演服务器、分组通讯转接服务器、文件服务器、日志服务器）；主播/分播播放器是客户端、不在服务器主机上运行，桌面 UI 也不列入守护进程配置。示例配置见 `examples/sharepanel-production.json`。

它同时承担**进程外看门狗**的角色——通过健康探针发现「进程还活着但已经不服务」的卡死状态，并按策略终止重启。这是 systemd `WatchdogSec` 的跨平台等价物（见 `SHarePanelServer/docs/INTERMEDIATE_SERVER_DESIGN.md` 第 12 章）。

实现只依赖 Qt6 Core 与 Qt6 Network（本地控制 socket 需要 Network）；任务托盘 UI 额外依赖 Qt6 Gui / Widgets。

## 能力

| 能力 | 说明 |
|---|---|
| **Web 控制台** | 守护进程内嵌 HTTP 页面，列出全部托管进程的中文名称、进程名、Web 地址、在线状态、状态、健康、PID、启动时间/运行时长、重启次数、命令，支持单进程启动、优雅退出、强杀、重启、UI 显隐；不显示日志，日志统一在日志服务器 19630 查询 |
| **任务托盘 UI** | `sharepanel-supervisor-ui`：系统托盘图标 + 主窗口显示与 Web 一致的进程列表（含 Web 地址、在线状态、启动时间/运行时长），支持启动/优雅退出/强杀/重启、UI 显隐、打开 Web 控制台；不显示日志，关闭界面不会停止守护进程 |
| 多进程 | 一份配置管理任意多个子进程，各自独立的重启策略、健康探针与日志 |
| 配置文件驱动 | JSON 配置；命令行只用于快速启动与覆盖 |
| 重启策略 | 指数退避 + 窗口内最大重启次数，超过后进入隔离态，避免无限崩溃循环 |
| **健康探针** | `tcp` / `http` / `exec` / `file` 四种；连续失败达阈值后按 `kill`（终止并重启）或 `report`（只记录）处置 |
| 子进程输出 | 标准输出与标准错误各自落文件，超过 1 MB 自动轮转 |
| 环境变量 | 每个子进程可单独设置 |
| 控制 socket | 按进程名的 `start` / `stop` / `shutdown` / `kill` / `restart`，全局 `ui-show` / `ui-hide`、`status` / `list` / `reload` |
| 优雅退出 | 带 token 的本机通讯指令让服务器自行收尾退出（超时回退 `terminate -> kill`），`kill` 通道保留；守护进程自身停止时也不留孤儿进程 |
| **UI 显隐指令** | 通过同一控制通道下发 `ui.visibility`，统一显示/隐藏各服务器桌面 UI 子进程，Web 与托盘 UI 均可操作；重启后自动补发期望状态 |
| 配置热重载 | `reload` 重新读取配置文件，增删进程 |

## 为什么需要健康探针

进程**退出**时，内核会发 RST，客户端与调用方立刻能感知。而进程**卡死**（事件循环阻塞、死锁）时：内核照常收发，TCP 连接「看起来是好的」，端口仍在 `listen`，客户端重连会被内核接受却收不到任何响应——**退出码永远报告不了这个故障**。

健康探针是唯一能发现它的手段：探针从外部发起一次实际的服务确认（TCP 连接 / HTTP 请求 / 执行命令 / 检查文件新鲜度），失败即判定卡死。

## 配置格式

```json
{
  "socket": "sharepanel-supervisor",
  "log": "logs",
  "web": { "host": "127.0.0.1", "port": 19620, "enabled": true },
  "defaults": {
    "restart": { "enabled": true, "delayMs": 1000, "maxDelayMs": 30000,
                 "maxRestarts": 5, "windowMs": 60000 }
  },
  "processes": [
    {
      "name": "group-server-1001",
      "command": "C:/opt/sharepanel/bin/sharepanel-group-server.exe",
      "args": ["--group-id", "1001", "--client-port", "19101"],
      "workingDirectory": "C:/opt/sharepanel",
      "env": { "SHAREPANEL_GROUP_ID": "1001" },
      "autostart": true,
      "stdout": "group-1001.out.log",
      "stderr": "group-1001.err.log",
      "health": {
        "type": "tcp",
        "target": "127.0.0.1:19101",
        "intervalMs": 5000,
        "timeoutMs": 2000,
        "failureThreshold": 3,
        "action": "kill"
      }
    }
  ]
}
```

### 字段说明

| 字段 | 必填 | 说明 |
|---|---|---|
| `socket` | 否 | 本地控制 socket 名，默认 `sharepanel-supervisor` |
| `web.host` | 否 | Web 控制台监听地址，默认 `127.0.0.1`；生产单机可设 `0.0.0.0` 并配合私网白名单 |
| `web.port` | 否 | Web 控制台端口，默认 `19620`；`0` 或 `web.enabled=false` 关闭 |
| `web.enabled` | 否 | 是否启用 Web 控制台，默认 `true` |
| `log` | 否 | **日志目录**；每个进程的事件日志为 `<目录>/<进程名>.jsonl` |
| `baseDirectory` | 否 | 相对路径的基准目录，默认是配置文件所在目录 |
| `defaults.restart` | 否 | 默认重启策略，各进程可覆盖 |
| `processes[].name` | ✅ | 进程名，唯一（控制指令与 API 均使用此名） |
| `processes[].displayName` | 否 | 中文显示名称，供 Web/托盘 UI 与 `/api/state` 展示；为空时回退到 `name` |
| `processes[].webUrl` | 否 | 该进程自带 Web 控制台的完整 URL；Web/托盘 UI 表格展示为可点击链接，无 Web 接口时留空 |
| `processes[].command` | ✅ | 可执行文件路径 |
| `processes[].args` | 否 | 参数数组 |
| `processes[].workingDirectory` | 否 | 工作目录 |
| `processes[].env` | 否 | 环境变量，叠加在系统环境之上 |
| `processes[].autostart` | 否 | 守护进程启动时是否拉起，默认 true |
| `processes[].stdout` / `stderr` | 否 | 子进程输出文件；相对 `log` 目录 |
| `processes[].restart` | 否 | 该进程的重启策略 |
| `processes[].health.type` | 否 | `none`（默认）/ `tcp` / `http` / `exec` / `file` |
| `processes[].health.target` | 探针必填 | `tcp` 为 `host:port`；`http` 为 URL；`exec` 为命令行；`file` 为路径 |
| `processes[].health.intervalMs` | 否 | 探针间隔，默认 5000 |
| `processes[].health.timeoutMs` | 否 | 探针超时，默认 2000 |
| `processes[].health.failureThreshold` | 否 | 连续失败多少次后处置，默认 3 |
| `processes[].health.action` | 否 | `kill`（默认，终止并重启）/ `report`（只记录） |
| `processes[].health.maxAgeMs` | 否 | 仅 `file` 探针：文件内容的最大年龄 |

## 构建

```powershell
cmake -S d:\CodeBudd\SHarePanelSupervisor -B d:\CodeBudd\SHarePanelSupervisor\build `
      -G "MinGW Makefiles" -DCMAKE_BUILD_TYPE=Release `
      -DCMAKE_PREFIX_PATH=C:/Qt/6.12.0/mingw_64 `
      -DCMAKE_CXX_COMPILER=C:/Qt/Tools/mingw1310_64/bin/g++.exe
cmake --build d:\CodeBudd\SHarePanelSupervisor\build -j 4
cmake --install d:\CodeBudd\SHarePanelSupervisor\build `
      --prefix d:\CodeBudd\SHarePanelSupervisor\dist
```

## 使用

```powershell
$env:PATH = "C:\Qt\6.12.0\mingw_64\bin;$env:PATH"

# 以配置文件启动（配置文件查找顺序：--config → 应用数据目录 → 当前目录 → /etc）
d:\CodeBudd\SHarePanelSupervisor\build\sharepanel-supervisor.exe daemon --config d:\conf\sharepanel-supervisor.json

# 快速启动：单个进程，命令行直接指定（不需要配置文件）
d:\CodeBudd\SHarePanelSupervisor\build\sharepanel-supervisor.exe daemon `
  --target d:\CodeBudd\SHarePanelServer\dist\g2\bin\sharepanel-node.exe `
  --target-args "--mode server --tcp-port 19562" `
  --work-dir d:\CodeBudd\SHarePanelServer\dist\g2\bin
```

### 控制命令

```powershell
$exe = "d:\CodeBudd\SHarePanelSupervisor\build\sharepanel-supervisor.exe"
$exe status                      # 全部进程的状态
$exe list                        # 进程名列表
$exe restart group-server-1001   # 重启指定进程
$exe shutdown group-server-1001  # 发送优雅退出指令，服务器自行收尾退出
$exe kill group-server-1001      # 强制结束（退出指令超时兜底）
$exe stop group-server-1001      # 停止指定进程（同 shutdown）
$exe start group-server-1001     # 启动指定进程
$exe ui-hide                     # 隐藏所有支持 UI 显隐的进程界面
$exe ui-show                     # 显示所有支持 UI 显隐的进程界面
$exe ui-hide av-management-ui    # 隐藏指定进程的界面
$exe ui-show av-management-ui    # 显示指定进程的界面
$exe reload                      # 重新加载配置文件
$exe stop                        # 停止全部进程并退出
```

控制命令只需要 socket 名，`--socket <name>` 或通过 `--config` 取得。

### Web 控制台与任务托盘 UI

```powershell
# 守护进程启动时按配置开启 Web；也可用命令行覆盖
$exe daemon --config d:\conf\sharepanel-supervisor.json --web-host 0.0.0.0 --web-port 19620
# --web-port 0 关闭 Web 控制台

# 任务托盘 UI（与 Web 共用同一套 HTTP API）
$ui = "d:\CodeBudd\SHarePanelSupervisor\build\sharepanel-supervisor-ui.exe"
$ui --host 127.0.0.1 --port 19620
$ui --host 192.168.1.13 --port 19620 --minimize   # 启动即最小化为托盘图标
```

Web HTTP API（仅允许本机与 RFC1918 私网地址访问；只能操作配置中声明的进程名）：

| 方法 | 路径 | 说明 |
|---|---|---|
| `GET` | `/` | 守护进程管理页面 |
| `GET` | `/api/state` | 守护进程中文名称 `displayName` 与全部进程状态（含 `displayName` / `shutdownCapable` / `controlChannel` / `uiCapable` / `uiVisible` / `uiApplied`）、启动时间 `startedAtMs`、日志目录、Web 与控制 socket 信息 |
| `GET` | `/api/logs` | **不提供**，返回 404；日志统一由日志服务器 `19630` 查询与按日期筛选 |
| `POST` | `/api/process/start` | `{"name":"..."}` 启动指定进程 |
| `POST` | `/api/process/shutdown` | `{"name":"..."}` 发送优雅退出指令（不触发自动重启） |
| `POST` | `/api/process/stop` | `{"name":"..."}` 退出指定进程（同 shutdown，不触发自动重启） |
| `POST` | `/api/process/kill` | `{"name":"..."}` 强制结束指定进程 |
| `POST` | `/api/process/restart` | `{"name":"..."}` 重启指定进程 |
| `POST` | `/api/ui/visibility` | `{"visible":false}` 全局显隐；`{"name":"av-management-ui","visible":false}` 单进程显隐 |
| `POST` | `/api/reload` | 重新加载配置文件 |

端到端测试：

```powershell
python tests/e2e/supervisor_web_ui_e2e.py --bin build/sharepanel-supervisor.exe --ui-bin build/sharepanel-supervisor-ui.exe
```

`status` 的输出示例：

```json
{"processCount":2,"processes":[
  {"name":"group-server-1001","displayName":"分组通讯转接服务器","state":"running","pid":8123,"startedAtMs":1797751670000,"restarts":0,
   "health":"healthy","healthError":"","healthFailures":0,"lastProbeMs":1797751673081,
   "probeType":"tcp","lastExitCode":0,"lastError":"",
   "shutdownCapable":true,"controlChannel":"registered",
   "uiCapable":false,"uiVisible":true,"uiApplied":false}]}
```

### 优雅退出与 UI 显隐控制通道

守护进程启动子进程时注入本机控制通道环境变量，服务器或独立桌面 UI 子进程可同时连接同一通道：

```text
SHAREPANEL_SUPERVISOR_CHANNEL=127.0.0.1:<port>
SHAREPANEL_SUPERVISOR_PROCESS=<process name>
SHAREPANEL_SUPERVISOR_TOKEN=<random hex token>
```

注册与指令（仅允许 `QHostAddress::LocalHost`，严格校验 `process` 与 `token`）：

```json
{"kind":"register","process":"<name>","token":"<token>","uiCapable":true}
{"kind":"shutdown","process":"<name>","reason":"<text>","token":"<token>"}
{"kind":"shutdown.ack","process":"<name>","token":"<token>"}
{"kind":"ui.visibility","process":"<name>","token":"<token>","visible":false}
{"kind":"ui.visibility.ack","process":"<name>","token":"<token>","visible":false,"applied":true}
```

公共客户端组件 `include/SharePanel/Supervisor/SupervisorControl.h`（header-only）提供 `attach(app, onShutdown, onUiVisibility, uiCapable)`，桌面 UI 传入 `onUiVisibility` 回调即可响应显隐指令；服务器进程重启后守护进程会自动补发期望的显隐状态。

## 事件日志

每个进程一份 JSON Lines，按统一格式（见 `SERVER_NAMING_AND_RUNTIME_SPEC.md` §8）记录 `launch` / `start` / `exit` / `error` / `restart_pending` / `quarantine` / `health_failed` / `health_recovered` / `health_kill` / `stop` / `restart` / `shutdown_command` / `kill` / `ui.visibility`：

```json
{"timestamp":"2026-12-24 14:23:06.421","server":"守护进程","object":"access-server","event":"health_failed","type":"ERROR","message":"failures=1 error=tcp connect to 127.0.0.1:19101 failed: Socket operation timed out","pid":8123,"process":"access-server","state":"running"}
{"timestamp":"2026-12-24 14:23:07.421","server":"守护进程","object":"access-server","event":"health_kill","type":"ERROR","message":"reason=tcp connect to 127.0.0.1:19101 failed: Socket operation timed out","pid":8123,"process":"access-server","state":"unhealthy"}
```

超过 1 MB 自动轮转为 `.jsonl.1`。

## 平台说明

- **Windows**：可用；进程终止用 `TerminateProcess`。
- **Linux**：可用；也可由 systemd 承担看门狗职责（`Type=notify` + `WatchdogSec`），此时把 `action` 设为 `kill` 仍能覆盖 systemd 感知不到的卡死。
- 守护进程本身需要与被守护进程相同的用户权限；健康探针的 `exec` 类型会执行任意命令，仅在可信配置中使用。
