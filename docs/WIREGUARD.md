# WireGuard 远程访问 Web 控制台

本文描述 SharePanel 的 WireGuard 接入方式。目标是让远程终端通过加密隧道访问各客户端的 `19080` Web 页面，而不改动 SharePanel 现有账号/密码/GUID 鉴权和 TCP/Web 协议。

## 拓扑

- 中心节点：RK3576，WireGuard 地址 `10.99.0.1/24`，监听 UDP `51820`。
- 已有 peer：
  - `remote-admin`：`10.99.0.2`，用于远程维护终端。
  - `android-tablet`：`10.99.0.3`，Android 平板客户端。
  - `wsl-client`：`10.99.0.4`，WSL 客户端。
- 各客户端的 Web 控制台仍监听 `19080`，只是通过 WireGuard 地址访问：
  - RK3576 网关：`http://10.99.0.1:19080/`
  - WSL 客户端：`http://10.99.0.4:19080/`（从 WSL/RK3576 可达；从 Windows 需按下文用 `10.99.0.2:19081` 转发）
  - Android 客户端：`http://10.99.0.3:19080/`（需先在平板上启用对应 peer 配置）

## 当前设备状态

- RK3576 内核为 `6.1.118`，未编译 WireGuard 模块，因此中心节点使用 `wireguard-go` userspace 实现，接口为 `wg0`。
- RK3576 已安装 `wireguard-tools` 和 `wireguard-go`，已启用 IPv4 转发。
- WSL2 内核自带 WireGuard 模块，已安装 `wireguard-tools`，`wg0` 已启动。
- 隧道已验证：
  - WSL → RK3576：`http://10.99.0.1:19080/login` 返回 `200`。
  - RK3576 → WSL：`http://10.99.0.4:19080/login` 返回 `200`。

## 管理工具

脚本：`tools/wireguard/manage.py`，依赖 Python `paramiko`。

在仓库根目录执行：

```bash
python tools/wireguard/manage.py init-server
python tools/wireguard/manage.py add-peer <名称> [--endpoint 公网IP:51820]
python tools/wireguard/manage.py show
```

默认通过 SSH 连接 `root@192.168.1.29`，密码来自 `WG_PASSWORD` 环境变量，默认 `123456`。可用 `WG_HOST`、`WG_USER` 覆盖地址和用户。

生成的密钥和客户端配置保存在 `build-wireguard/`，该目录被 `.gitignore` 的 `build-*/` 规则忽略，不应提交。

## 远程终端使用

1. 将 `build-wireguard/remote-admin.conf` 导入 Windows/macOS/Linux/Android 的 WireGuard 客户端。
2. 如果在局域网外使用，把配置中的 `Endpoint = 192.168.1.29:51820` 改为路由器公网 IP 或 DDNS 域名对应的 `公网IP:51820`，并在路由器上放行 UDP `51820`。
3. 连接后按上面的隧道地址访问各客户端 Web 页面。

### Windows 主机访问 WSL 客户端的特殊处理

WSL2 mirrored 网络会把 Windows WireGuard 地址 `10.99.0.2` 识别为 WSL 本机地址，因此 WSL 客户端不会把 `10.99.0.4:19080` 的回包送回隧道。已在 Windows 上配置端口转发：

```
0.0.0.0:19081 -> 127.0.0.1:19080
```

并从 Windows 验证：
- `http://10.99.0.1:19080/login` 返回 `200`（RK3576 网关）
- `http://10.99.0.2:19081/login` 返回 `200`（WSL 客户端页面）

重建该转发的命令：

```powershell
netsh interface portproxy add v4tov4 listenaddress=0.0.0.0 listenport=19081 connectaddress=127.0.0.1 connectport=19080
New-NetFirewallRule -DisplayName 'SharePanel WireGuard Web 19081' -Direction Inbound -Protocol TCP -LocalPort 19081 -Action Allow -Profile Any
```

## Android 客户端

当前 Android APK 尚未内建 WireGuard。两种可选方式：

1. **无需改 APK**：安装官方 WireGuard Android 客户端，导入 `build-wireguard/android-tablet.conf`，然后通过 `http://10.99.0.3:19080/` 访问平板上的 SharePanel 页面。
2. **后续深度集成**：在 APK 内扩展现有无界面 `HeadlessService`，新增 `VpnService` 子类并接入 `wireguard-go`，让用户直接在 SharePanel Web 页面配置 peer。此方案侵入更大，可作为第二阶段。

## 安全边界

- WireGuard 只提供加密网络层；SharePanel 的客户端账号、密码、GUID 鉴权继续保留，不能因为接入 VPN 而取消。
- WireGuard 私钥保存在 `build-wireguard/` 和 RK3576 的 `/etc/wireguard/`，权限为 `0600`，不要提交或对外分发。
- 远程访问完成后，建议仅放行必要 peer 的 `AllowedIPs`，不要使用 `0.0.0.0/0` 全量引流，除非确实需要。
