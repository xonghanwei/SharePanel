# 跨平台客户端连接测试记录（Windows / RK3576 / Android）

## 1. 服务端与目标环境

- 中心服务器：`192.168.1.13`（上层服务器 `19600`、管理 Web `18080`、网关分组服务器 `19601`、播放器分组服务器 `19604`）
- 分组 `1001`（网关域）与 `1002`（播放域）均已完成上联注册与分发表绑定。

| 平台 | 地址 / 标识 | 当前状态 | 客户端账号 |
|---|---|---|---|
| Linux 服务器本机 | `192.168.1.13` | 在线，42/42 回归 + 主工程 CTest 1/1 通过 | 7 个 systemd 服务 |
| Windows 局域网 | `192.168.1.2` | 在线，客户端实测通过 | `smoke-client`、`player-gs-term` |
| RK3576 (aarch64) | `192.168.1.29` / `192.168.150.253`，`root/123456` | **在线，客户端实测通过** | `rk3576-client / rk3576-secret / guid-rk3576-client`（1001，已入库） |
| Android 平板 (arm64-v8a) | `192.168.150.2`，ADB `AVFGNU1409401131` | **离线（ADB 与 5555 均不通）** | `android-client / android-secret / guid-android-client`（1001） |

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
| AN-01 | 安装客户端 | `adb devices` 确认 `AVFGNU1409401131`，`adb install -r -d android-client-192168113.apk` | 安装成功，无 `libc++_shared.so` 符号错误 | PENDING（设备离线） |
| AN-02 | 客户端连接上层服务器 | 启动 `org.qtproject.example.sharepanel_node` | TCP 连接 `192.168.1.13:19600`，`peers` 出现 `guid-android-client` | PENDING |
| AN-03 | 分组分配与加入 | 检查鉴权响应与 19601 加入 | `1001` → `192.168.1.13:19601`、`gateway-gs-token` | PENDING |
| AN-04 | 文件/业务互通 | 与 Windows/RK3576 客户端互传测试文件 | 文件到达 `incoming` 且内容一致 | PENDING |

## 5. 设备上线后的快捷命令

```bash
# RK3576 部署 + 编译 + 启动客户端（Windows 侧执行）
cd /d/CodeBudd/SHarePanel
python tests/e2e/rk3576_client_setup.py --rk-host 192.168.1.29 --rk-password 123456

# Android 平板安装（USB 连接或 adb connect 192.168.150.2:5555 后）
adb install -r -d build-android-arm64-ndk27/apps/sharepanel-node/android-build/android-client-192168113.apk

# 查看服务端在线会话
ssh xong@192.168.1.13 "PGPASSWORD=123 psql -h 127.0.0.1 -U postgres -d sharepanel -c 'select group_id,account,guid,last_seen_us from peers order by group_id,account;'"
```
