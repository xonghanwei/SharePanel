# 守护进程 Web 控制台与任务托盘 UI 验证结果

- 工程：`D:/CodeBudd/SHarePanelSupervisor`
- 目标主机：`192.168.1.13`（单机部署）
- 执行时间：`2026-12-24 11:46`
- 端到端测试：Windows **8/8 PASS**、Linux **8/8 PASS**
- 全模块回归：**44/44 PASS**（`docs/SERVER_REGRESSION_RESULTS_SUPERVISOR_WEB.md`）

## 1. 实现内容

### 1.1 守护进程内嵌 Web 控制台

新增 `src/webconsole.h/.cpp`、`src/webconsole_html.h`：

| 路由 | 说明 |
|---|---|
| `GET /` | 「SharePanel 守护进程控制台」页面：汇总卡片、进程表、每进程启动/退出/重启按钮、日志面板、2 秒自动刷新 |
| `GET /api/state` | `processCount`、`runningCount`、`processes[]`（name/state/health/pid/restarts/lastExitCode/probeType/autostart/command/arguments/stdout/stderr/startedAtMs）、`socketName`、`logDirectory`、`web` |
| `GET /api/logs?name=<进程名>&limit=<N>` | 合并 `<name>.out.log`、`<name>.err.log`、`<name>.jsonl` 尾部日志，上限 500 行；进程名白名单校验防止路径穿越 |
| `POST /api/process/start` | `{"name":"..."}` 启动指定进程 |
| `POST /api/process/stop` | `{"name":"..."}` 退出指定进程（不触发自动重启） |
| `POST /api/process/restart` | `{"name":"..."}` 重启指定进程 |
| `POST /api/reload` | 重新加载配置文件 |
| `GET /api/health` | 探针存活 |

安全约束：仅允许本机与 RFC1918 私网地址访问（含 IPv4-mapped IPv6 还原）；只能操作配置中声明的进程名，不提供任意命令执行入口；失败请求返回 HTTP 400 + `ok=false`。

### 1.2 任务托盘 UI

新增目标 `sharepanel-supervisor-ui`（`apps/supervisor-ui/main.cpp`，Qt6 Widgets + Network）：

- `QSystemTrayIcon` 托盘图标（绿/黄/红三态）、提示气泡显示 `运行中 X/Y，异常 N`、右键菜单（打开控制台 / 刷新 / 摘要 / 退出托盘界面）。
- 主窗口与 Web 控制台共用同一套 HTTP API：进程表（进程名/状态/健康/PID/重启次数/退出码/探针/自启动/命令）、每行「启动 / 退出 / 重启」按钮、日志面板、自动刷新开关、「打开 Web 控制台」「重载配置」。
- `--host`、`--port`、`--interval-ms`、`--minimize`、`--self-test-ms`；自检输出 `UI_READY host=... processes=... running=... tray=yes|no`。
- 关闭托盘界面只退出 UI，不影响守护进程及其托管服务；无系统托盘宿主时自动保持主窗口可见，避免窗口隐藏后无法找回。

### 1.3 管理器与配置增强

- `SupervisorConfig` 新增 `web.host / web.port / web.enabled`，CLI 支持 `--web-host / --web-port`（`--web-port 0` 关闭）。
- `SupervisorManager::start()` 为**所有**配置进程创建 `ProcessSupervisor`，仅 `autostart=true` 的进程自动拉起；`autostart=false` 的进程现可在 Web/UI 中列举并按需启动。
- `ControlServer::listen()` 自动识别并清理失效的本地 socket 文件（按 Qt 规则解析相对名到 `/tmp`），避免异常退出后重启报 `Address in use`。

## 2. 隔离端到端测试（SW-01 ~ SW-08）

| 用例 | 测试项 | Windows | Linux |
|---|---|---|---|
| SW-01 | Web 控制台页面 `/` 含标题与操作入口 | PASS | PASS |
| SW-02 | `/api/state` 枚举含 `autostart=false` 进程 | PASS | PASS |
| SW-03 | `/api/logs` 读取 stdout 与事件 jsonl | PASS | PASS |
| SW-04 | `POST /api/process/start` 启动手动进程并验证输出 | PASS | PASS |
| SW-05 | `POST /api/process/stop` 退出进程且不自动重启 | PASS | PASS |
| SW-06 | `POST /api/process/restart` 重启并确认 PID 更新 | PASS | PASS |
| SW-07 | 非法进程名与路径穿越拒绝（HTTP 400） | PASS | PASS |
| SW-08 | 托盘 UI 自检 `UI_READY ... processes=2` | PASS (`tray=yes`) | PASS (`tray=no`, offscreen) |

测试脚本：`tests/e2e/supervisor_web_ui_e2e.py`。

## 3. 生产部署

- 配置：`/home/xong/SHarePanelSupervisor/config/sharepanel-supervisor.json` 新增 `"web": {"host": "0.0.0.0", "port": 19620, "enabled": true}`。
- UFW 放行 `19620/tcp` 给 `192.168.1.0/24`。
- `sharepanel-supervisor.service` 保持 active，10 个托管进程均 running，8 个带探针服务 healthy。
- 从 Windows 访问 `http://192.168.1.13:19620/` 返回页面；`/api/state` 返回 `processCount=10, runningCount=10`；`/api/logs?name=access-server&limit=3` 返回 stdout/err/jsonl 日志。
- Linux 桌面托盘 UI 由用户级服务 `sharepanel-supervisor-ui.service`（`~/.config/systemd/user/`）拉起，`xprop` 确认窗口 `SharePanel 守护进程 · 任务托盘控制台`（PID 220049）已显示。
- 回归新增 `CM-10` 校验守护进程 Web `19620` 状态与日志接口，44/44 PASS。

## 4. 平台说明

- **Windows**：系统托盘可用（`tray=yes`），`--minimize` 可最小化到托盘。
- **Linux / GNOME Wayland + XWayland**：当前桌面无 AppIndicator/Legacy Tray 宿主，`QSystemTrayIcon::isSystemTrayAvailable()` 返回 `false`（`tray=no`）；UI 自动保持主窗口可见并提供完整进程管理，Web 控制台 `19620` 同样可用。若桌面安装托盘扩展（如 AppIndicator）后即可自动启用系统托盘。
