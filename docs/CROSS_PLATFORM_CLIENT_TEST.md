# 跨平台客户端连接测试记录（Windows / RK3576 / Android）

## 1. 服务端与目标环境

- 中心服务器：`192.168.1.13`（上层服务器 `19600`、管理 Web `18080`、网关分组服务器 `19601`、播放器分组服务器 `19604`）
- 分组 `1001`（网关域）与 `1002`（播放域）均已完成上联注册与分发表绑定。

| 平台 | 地址 / 标识 | 当前状态 | 客户端账号 |
|---|---|---|---|
| Linux 服务器本机 | `192.168.1.13` | 在线，42/42 回归 + 主工程 CTest 1/1 通过 | 7 个 systemd 服务 |
| Windows 局域网 | `192.168.1.2` | 在线，客户端实测通过 | `smoke-client`、`player-gs-term` |
| RK3576 (aarch64) | `192.168.1.29` / `192.168.150.253`，`root/123456` | **在线，客户端实测通过** | `rk3576-client / rk3576-secret / guid-rk3576-client`（1001，已入库） |
| Android 平板 (arm64-v8a) | ADB `AVFGNU1409401131`（荣耀 AGM3-W09HN，Android 10） | **ADB 已授权、APK 安装成功；WiFi 未连接局域网，AN-02~AN-04 待联网** | `android-client / android-secret / guid-android-client`（1001） |

## 2. 本机与 Windows 局域网测试结果

| 用例 | 测试项 | 结果 | 证据 |
|---|---|---|---|
| L-01 | `192.168.1.13` 根目录主工程全量编译 | PASS | Qt6/g++13，`cmake --build build-linux -j6` 0 error，产出 27 个可执行程序（`sharepanel-node`、`sdk_*`、`SharePanelCoreTests` 等） |
| L-02 | 主工程 CTest | PASS | `SharePanelCoreTests` 1/1（修正 `group_shared_state_tests.cpp` 并发测试连接 ID 冲突后稳定通过） |
| L-03 | 服务器本机 42 项全模块回归 | PASS | `docs/SERVER_REGRESSION_RESULTS_LOCAL.md`，42/42 |
| N-01 | Windows 客户端连接 1001 网关域 | PASS | `sharepanel-node.exe --mode client --host 192.168.1.13 --tcp-port 19600`，`netstat` ESTABLISHED `192.168.1.2 -> 192.168.1.13:19600`，`peers.last_seen_us` 更新 |
| N-02 | Windows 客户端连接 1002 播放域 | PASS | `player-gs-term`，ESTABLISHED，`peers.last_seen_us` 更新 |
| N-03 | Windows 局域网 42 项全模块回归 | PASS | `docs/SERVER_REGRESSION_RESULTS_LAN.md`，42/42 |

> 备注：Windows 客户端本地 `C:/Users/50853/AppData/Roaming/SharePanel/sharepanel-node/web-client-config.json`
> 原指向已离线的 RK3576 `192.168.1.29:19080` 并覆盖 `--host`，已备份为 `.bak-rk3576` 后改指 `192.168.1.13:18080`。

## 3. RK3576 跨平台测试表（设备上线后执行）

| 用例 | 测试项 | 操作步骤 | 预期结果 | 当前状态 |
|---|---|---|---|---|
| RK-01 | 源码同步与原生编译 | `python tests/e2e/rk3576_client_setup.py --rk-host 192.168.1.29 --rk-password 123456` | 989 个源码文件同步至 `/root/sharepanel-client-13`，`sharepanel-node` 原生 arm64 编译成功（Qt6 6.2.4 / g++11） | **PASS** |
| RK-02 | 客户端连接上层服务器 | 脚本写 `web-client-config.json` 并启动客户端 | TCP ESTABLISHED `192.168.1.29:50394 -> 192.168.1.13:19600`；日志 `group auth guid=guid-rk3576-client ok=true groupId=1001`、`group client list requested result=Ok` | **PASS** |
| RK-03 | 分组分配与加入 | 检查 `group.auth.req` 与 `group.join.req` | `1001` → `192.168.1.13:19601`、`gateway-gs-token`；`group.join.req` 返回 `ok=true`、`roleId=3`、`primary=false` | **PASS** |
| RK-04 | 文件/业务互通 | 与 Windows/Android 客户端互传测试文件 | 需客户端加入 19601 成员面；旧 `sharepanel-node --mode client` 仅走上层 `group.list.req`（`peers=0`），不支持新分组服务器文件数据面 | **N/A（旧客户端模式限制）** |

## 4. Android 平板跨平台测试表（设备上线后执行）

已用最新公共代码（NDK 27 arm64-v8a）重编 `libsharepanel-node_arm64-v8a.so`，
`AndroidManifest.xml` 的 `android.app.arguments` 已改为：
`--mode client --host 192.168.1.13 --tcp-port 19600 --group-id 1001 --guid guid-android-client --name AndroidTablet --client-account android-client --client-password android-secret --group-account admin1 --group-password secret --incoming-dir .../incoming --outgoing-dir .../outgoing --web-proxy-port 0`

签名 APK：`build-android-arm64-ndk27/apps/sharepanel-node/android-build/android-client-192168113.apk`（47.2 MB，debug keystore 签名）。

| 用例 | 测试项 | 操作步骤 | 预期结果 | 当前状态 |
|---|---|---|---|---|
| AN-01 | 安装客户端 | `adb devices` 确认 `AVFGNU1409401131`，`adb install -r -d -g android-client-192168113.apk`（需先唤醒平板并解锁，荣耀定制安装器在息屏时会报 `ADB block reject because activity go paused`） | 安装成功，无 `libc++_shared.so` 符号错误 | **PASS**（`Success`，`lastUpdateTime=2026-12-23 19:48:33`） |
| AN-02 | 客户端连接上层服务器 | `adb shell pm clear org.qtproject.example.sharepanel_node` 清除旧配置，再 `adb shell am start -n org.qtproject.example.sharepanel_node/org.qtproject.qt.android.bindings.QtActivity` | TCP 连接 `192.168.1.13:19600`，`peers` 出现 `guid-android-client` | **PASS**（平板 wlan0=`192.168.1.8/24`，`ss` 显示 `192.168.1.8:38678 -> 192.168.1.13:19600 ESTAB`，`peers` 中 `guid-android-client online=1 group_id=1001 tcp_connection_id=778`） |
| AN-03 | 分组分配与加入 | 检查平板 logcat 鉴权与 19601 分配/加入应答 | `1001` → `192.168.1.13:19601`、`gateway-gs-token` | **PASS**（平板 logcat：`group auth guid= guid-android-client ok= true groupId= 1001`、`group client list requested result= Ok groupId= 1001`；`group.auth.resp` 返回 `groupServerHost=192.168.1.13, groupServerPort=19601, dispatchToken=gateway-gs-token`；以 `guid-android-client` + 该令牌向 `19601` 发 `group.join.req` 返回 `ok=true, roleId=3`）。注：当前 APK 为 headless `--mode client`，自身只连 19600 拉取 peer 列表，不主动连接 19601 成员面 |
| AN-04 | 文件/业务互通 | 与 Windows/RK3576 客户端互传测试文件 | 文件到达 `incoming` 且内容一致 | **N/A（旧 headless 客户端模式限制，同 RK-04）**：`sharepanel-node --mode client` 未接入 19601 成员面/文件数据面，`--incoming-dir` 仅用于 `broadcast-receive`（MQTT）模式；协议链路本身已由 42/42 全模块回归覆盖 |

## 5. 设备上线后的快捷命令

```bash
# RK3576 部署 + 编译 + 启动客户端（Windows 侧执行）
cd /d/CodeBudd/SHarePanel
python tests/e2e/rk3576_client_setup.py --rk-host 192.168.1.29 --rk-password 123456

# Android 平板安装（先唤醒解锁屏幕，荣耀定制安装器息屏会拒绝 ADB 安装）
adb shell input keyevent KEYCODE_WAKEUP
adb shell input keyevent 82
adb install -r -d -g build-android-arm64-ndk27/apps/sharepanel-node/android-build/android-client-192168113.apk

# 清除可能指向旧服务器的 web-client-config.json 并启动 headless 客户端
adb shell pm clear org.qtproject.example.sharepanel_node
adb shell am start -n org.qtproject.example.sharepanel_node/org.qtproject.qt.android.bindings.QtActivity

# 查看服务端在线会话
ssh xong@192.168.1.13 "PGPASSWORD=123 psql -h 127.0.0.1 -U postgres -d sharepanel -c 'select group_id,account,guid,last_seen_us from peers order by group_id,account;'"
```

## 6. RK3576 四角色全量重新编译（后续测试准备）

环境：`RK3576 6.1.118 aarch64 / Ubuntu 22.04.5`，`Qt6 6.2.4`（Core/Network/Gui/Widgets/Sql/WebSockets），`g++ 11.4`，`cmake 3.22.1`。
源码根目录：`/root/rk3576-build/`（合并仓库 `SHarePanel` 993 文件 + `SHarePanelPlayerGroupServer` 122 文件 + `SHarePanelGroupServer` 4 文件），
服务端 SDK 安装前缀 `/root/rk3576-build/prefix`。

| 角色 | 目标 / 可执行路径 | 大小 | 校验 |
|---|---|---|---|
| 客户端（兼网关终端） | `SHarePanel/build-arm64/apps/sharepanel-node/sharepanel-node` | 2,493,856 B | arm64 ELF / `ldd` 无缺失 / `--help` OK |
| 主播端（主播放器） | `SHarePanelPlayerGroupServer/build-arm64/sharepanel-player` | 1,831,888 B | arm64 ELF / `ldd` 无缺失 / `--help` OK |
| 分播（同步播放器） | 同上 `sharepanel-player`（按 `--config` / `--guid` 区分主播与分播） | 1,831,888 B | 同上 |
| 网关（分组服务器） | `SHarePanelGroupServer/build-arm64/sharepanel-group-server` | 2,195,888 B | arm64 ELF / `ldd` 无缺失 / `--help` OK |
| 附属（播放器组服 / 管理平台） | `SHarePanelPlayerGroupServer/build-arm64/sharepanel-player-group-server`、`player-management-ui` | 3,475,664 B / 208,824 B | arm64 ELF / `ldd` 无缺失 / `--help` OK |

编译顺序与关键参数：

```bash
# 1) 客户端 SDK + 服务端 SDK（安装到 /root/rk3576-build/prefix）
cmake -S SHarePanel/SHarePanelClient -B SHarePanel/SHarePanelClient/build-arm64 \
  -DCMAKE_BUILD_TYPE=Release -DSHAREPANEL_CLIENT_BUILD_TESTS=OFF -DSHAREPANEL_CLIENT_BUILD_EXAMPLES=OFF
cmake --build SHarePanel/SHarePanelClient/build-arm64 -j4
cmake -S SHarePanel/SHarePanelServer -B SHarePanel/SHarePanelServer/build-arm64 \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/root/rk3576-build/prefix \
  -DSHAREPANEL_SERVER_BUILD_TESTS=OFF -DSHAREPANEL_SERVER_BUILD_EXAMPLES=OFF -DSHAREPANEL_SERVER_BUILD_ADMIN_UI=OFF
cmake --build SHarePanel/SHarePanelServer/build-arm64 -j4 && cmake --install SHarePanel/SHarePanelServer/build-arm64

# 2) 客户端（sharepanel-node）
cmake -S SHarePanel -B SHarePanel/build-arm64 -DCMAKE_BUILD_TYPE=Release \
  -DSHAREPANEL_BUILD_TESTS=OFF -DSHAREPANEL_BUILD_EXAMPLES=OFF -DSHAREPANEL_BUILD_TOOLS=OFF \
  -DSHAREPANEL_BUILD_UI=OFF -DSHAREPANEL_BUILD_ADMIN_UI=OFF
cmake --build SHarePanel/build-arm64 --target sharepanel-node -j4

# 3) 网关分组服务器与主播/分播
export CMAKE_PREFIX_PATH=/root/rk3576-build/prefix
cmake -S SHarePanelGroupServer -B SHarePanelGroupServer/build-arm64 -DCMAKE_BUILD_TYPE=Release
cmake --build SHarePanelGroupServer/build-arm64 -j4
cmake -S SHarePanelPlayerGroupServer -B SHarePanelPlayerGroupServer/build-arm64 -DCMAKE_BUILD_TYPE=Release \
  -DSPGS_CLIENT_SDK_INCLUDE=/root/rk3576-build/SHarePanel/SHarePanelClient/include \
  -DSPGS_CLIENT_SDK_LIB=/root/rk3576-build/SHarePanel/SHarePanelClient/build-arm64/libSharePanelClientSdk.a \
  -DSPGS_BUILD_TESTS=OFF
cmake --build SHarePanelPlayerGroupServer/build-arm64 -j4
```

> 兼容修复：RK3576 自带 `cmake 3.22.1` 不支持 `$<LINK_GROUP:RESCAN,...>`（CMake 3.24+）。
> 已在 `SHarePanelPlayerGroupServer/CMakeLists.txt` 为 `CMAKE_VERSION < 3.24 AND NOT MSVC` 增加
> `-Wl,--start-group ... -Wl,--end-group` 分支；Windows 增量构建与 `192.168.1.13` Linux CMake 配置均已复核无回归。
>
> 注：本次仅完成重编与二进制校验，未替换 RK3576 上仍在运行的旧客户端进程（`/root/sharepanel-client-13/build-arm64/apps/sharepanel-node/sharepanel-node`，PID 36297）；
> 后续联调测试时按需切换到 `/root/rk3576-build/` 下的新二进制。

## 7. RK3576 + 192.168.1.13 三角色联调实测（客户端 / 主播 / 网关）

前置：`192.168.1.13` 的 8 个 systemd 服务全部 `active`，`lightshow-server`（18081）与 `FileServer`（19605/19606）运行中；
5 个管理 HTTP 入口（18080、18081、19606、19610、19710）均返回 200。

| 用例 | 角色 / 测试项 | 操作 | 结果 / 证据 | 状态 |
|---|---|---|---|---|
| RC-01 | 客户端连接上层服务器 | RK3576 启动新 `sharepanel-node --mode client --host 192.168.1.13 --tcp-port 19600 --group-id 1001 --client-account rk3576-client --client-password rk3576-secret --guid guid-rk3576-client` | `ss` ESTAB `192.168.1.29:35088 -> 192.168.1.13:19600`；日志 `group auth ok=true groupId=1001`、`group client list requested result=Ok`；上层 `peers` 中 `guid-rk3576-client online=1 tcp_connection_id=964` | **PASS** |
| RC-02 | 网关终端分配与成员面加入 | 以 `guid-rk3576-client` 向上层 `19600` 鉴权，持 `gateway-gs-token` 向 `192.168.1.13:19601` 发 `group.join.req` | `group.auth.resp` 返回 `groupServerHost=192.168.1.13, groupServerPort=19601, dispatchToken=gateway-gs-token`；`group.join.resp ok=true roleId=3` | **PASS** |
| RP-01 | 主播上线与分组分配 | 暂停 192.168.1.13 本地 `sharepanel-player-primary.service`，RK3576 启动 `sharepanel-player --config /root/rk3576-build/run/primary/player.json`（`player-primary / player-primary-secret / guid-primary-player`） | 日志 `STATE ready=1 group=1002 primary=1`、`DISPATCH host=192.168.1.13 port=19604 token=player-gs-token`、`FRAME first-frame-sent=1`；ESTAB `192.168.1.29:44486 -> 19600`、`192.168.1.29:34196 -> 19604`；上层 `peers` `guid-primary-player online=1 is_primary=1 tcp:966` | **PASS** |
| RP-02 | 电视墙状态视图与设备地址 | 查询 `19610/api/rooms`、`/api/players` | `deviceAddress=1002/guid-primary-player`、`memberCount=3`、`replicaCount=2`、`frameCount=3`；主播成员 `primary=true hasFrame=true` | **PASS** |
| RP-03 | 播放控制同步事件下发 | 控制口 `19602` 发 `player.command`（`schemaVersion=1, deviceAddress=1002/guid-primary-player, cardId=av.cmd.play, action=play`） | 返回 `group.command.ack ok=true card=av.cmd.play`；RK3576 主播日志 `EVENT seq=0 card=av.cmd.play action=play applied=1 unit=0 avEvent=3 avValue=1` | **PASS** |
| RG-01 | RK3576 网关分组服务器提升注册 | 生产库新建测试分组 `1003`（`rk-gateway / guid-rk-gateway / rk-gateway-secret`、`rk-gw-client / guid-rk-gw-client / rk-gw-client-secret`，`group_servers(1003, rk-gateway, guid-rk-gateway)`）；RK3576 以 SQLite 本地目录启动 `sharepanel-group-server --group-id 1003 --client-port 19601 --dispatch-token rk-gateway-token --uplink true --center-host 192.168.1.13 --center-port 19600 --client-host 192.168.1.29 --management-promotion` | 日志 `group server ready group=1003 clientPort=19601`、`cross group uplink enabled center=192.168.1.13:19600`；RK3576 监听 `19601`；上层 `group_servers` 出现 `1003|rk-gateway|guid-rk-gateway`，`peers` 中 `guid-rk-gateway online=1` 管理端 | **PASS** |
| RG-02 | 1003 终端经 RK3576 网关分配与加入 | 以 `rk-gw-client` 向上层 `19600` 鉴权并按分配结果向 `192.168.1.29:19601` 加入 | `group.auth.resp` 返回 `groupId=1003, groupServerHost=192.168.1.29, groupServerPort=19601, dispatchToken=rk-gateway-token`；`group.join.resp ok=true roleId=3` | **PASS** |

**收尾状态**：测试完成后已恢复 `192.168.1.13` 的 `sharepanel-player-primary.service`（8 个 systemd 服务全部 active，1002 恢复 1 主 + 2 分播在线），
并停止 RK3576 主播测试进程以避免 `guid-primary-player` 重复抢注；RK3576 上保留运行的进程为客户端（PID 27388）与 1003 网关分组服务器（PID 29602）。

> RK3576 主播再次接管 1002 的切换步骤：先 `sudo systemctl stop sharepanel-player-primary.service`（192.168.1.13），
> 再在 RK3576 启动 `/root/rk3576-build/SHarePanelPlayerGroupServer/build-arm64/sharepanel-player --config /root/rk3576-build/run/primary/player.json`；
> 恢复生产侧时反向执行即可。

> 1003 测试分组账号与 RK3576 SQLite 目录 `/root/rk3576-build/run/gateway/groups.sqlite3` 仅用于跨平台网关验证，
> 不参与 1001/1002 的 42 项全模块回归。
