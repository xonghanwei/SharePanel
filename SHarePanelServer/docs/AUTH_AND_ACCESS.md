# SharePanel 认证与访问机制技术说明

## 1. 结论先行

SharePanel 与 `fileserver` 在访问准入上的核心区别是：

> **本项目必须先通过账号和密码鉴权才可访问；`fileserver` 不需要账号和密码即可访问。**

这里的“账号和密码”指分组统一账号与密码。它是 SharePanel 的系统级准入凭据，不是某一个人的独立登录账号：

- 任何 SDK 客户端要进入分组服务器，都必须用分组账号密码完成鉴权；
- Web 控制台背后的网关进程也必须以该分组账号密码登录分组后，才能提供文件浏览、上传、下载、推送和拉取能力；
- 没有有效分组凭据，客户端无法出现在成员列表，也无法收发文件；
- `fileserver` 的访问入口默认不要求账号密码，这是两者最本质的区别。

因此，SharePanel 的设计是**凭据准入型系统**，`fileserver` 是**默认免账号密码访问型系统**。当前实现中，Web 页面还增加了一层独立的浏览器登录：访问页面和所有 HTTP 接口前必须输入分组 Web 登录密码并建立会话。系统级结论仍成立：SharePanel 的全部能力都建立在网关已通过分组账号密码鉴权之上，浏览器登录只是额外的 HTTP 边界防护。

---

## 2. 分组统一账号 / 密码鉴权

### 2.1 设计模型

分组是本项目的核心管理边界。一个分组由以下要素定义：

- `account`：分组账号，例如 `admin1`
- `password`：分组密码，例如 `secret`
- `groupId`：服务端分配的唯一分组编号
- `displayName`：分组显示名称
- 成员：以 `guid` 为身份的各个客户端节点

分组账号不是“个人用户账号”，而是**整个分组共享的接入凭据**。同组所有客户端使用相同账号密码接入，之后通过各自的 `guid` 区分身份。

服务端存储的是密码派生结果而不是明文密码。`GroupDirectory::authenticate()` 会按账号查询启用中的分组，取出 `password_salt`、`password_hash` 和 `iterations`，用相同参数派生待校验值，再通过常量时间比较完成验证：

```text
客户端: account + password + guid + name
        │
        ▼
服务端: SELECT group_id, password_salt, password_hash, iterations
        WHERE group_account = ? AND enabled = 1
        │
        ├─ derivePassword(password, salt, iterations)
        ├─ constantTimeEquals(expected, actual)
        └─ 成功 → 登记 peer(guid, groupId, transport, ...)
```

对应实现：

- `src/group/GroupDirectory.cpp`：`GroupDirectory::authenticate()`
- `src/group/GroupProtocol.cpp`：`GroupServerController::handle()` 处理 `group.auth.req`
- `src/group/GroupProtocol.cpp`：`GroupClientController::buildAuthRequest()`

### 2.2 鉴权流程

一次典型 TCP 客户端接入流程如下：

1. 应用配置 `TcpClientOptions`，填入：

   ```cpp
   options.groupClient.account = "admin1";
   options.groupClient.password = "secret";
   options.groupClient.guid = "guid-alice";
   options.groupClient.name = "Alice";
   ```

2. `SharePanelSdk::connectTcpClient()` 建立 TCP 连接后，调用 `buildAuthRequest()` 发送 `group.auth.req`。

3. 服务端校验账号、密码、GUID 和名称；校验通过后，把该连接登记为在线成员，并写入它的 `groupId` 与传输路由信息。

4. 服务端检测同组显示名冲突后返回 `group.auth.resp`，携带 `ok`、`groupId`、`guid`、`name` 和实际生效的 `alias`。无冲突时 `alias == name`；重名时服务端分配 `name (2)`、`name (3)` 等唯一别名，客户端列表与 Web 页面优先显示 `alias`。

5. 客户端收到成功响应后设置 `state_.authenticated = true`。

6. 此后客户端才能发送业务消息、拉取在线成员列表、执行单播或广播文件传输。未鉴权时，`sendToGroupClient()`、`sendToGroupClientData()` 等接口会直接返回 `AuthenticationFailed`。

Web 示例同样遵循这一流程。`examples/sdk/sdk_file_transfer_web.cpp` 从环境变量读取分组凭据：

```text
SHAREPANEL_WEB_GROUP          默认 admin1
SHAREPANEL_WEB_GROUP_PASSWORD  默认 secret
```

然后用 `ensureGroup()` 确保分组存在，再让 `guid-web-console` 和 `guid-web-peer` 两个客户端以同一分组账号密码登录。也就是说，Web 控制台不是绕过鉴权的旁路入口，而是一个**已经通过账号密码鉴权的分组客户端**。

### 2.3 为什么采用分组统一账号密码

这种设计的主要优势是**把权限边界与管理边界对齐为一个“分组”**：

| 优势 | 说明 |
|---|---|
| 管理简单 | 新增设备时只需配置同一组账号密码和一个唯一 `guid`，不需要为每台设备单独建用户。 |
| 组间隔离天然成立 | 服务端按 `groupId` 维护在线成员；`listPeers()`、转发和路由都以同组为边界。不同分组的客户端即使连到同一服务器，也看不到彼此。 |
| 凭据轮换集中 | 修改分组密码只影响该组，无需逐台改每个用户的账号。 |
| 跨传输协议一致 | TCP / UDP / WebSocket / MQTT 使用同一套 `GroupClientConfig`，鉴权语义一致。 |
| 适合无人值守节点 | 嵌入式、Android、Linux arm64 节点可以只保存分组凭据，不依赖交互式登录。 |
| 与文件数据面解耦 | 分组服务器只负责鉴权、发现和转发；文件字节由 `FileTransferService` 走统一 `Data` / `BusinessPayload` 通道，服务器不落盘。 |
| 审计维度清晰 | 服务端分别统计 `authSuccesses`、`authFailures` 以及成员上线信息，问题定位以组为单位。 |

需要强调：当前实现的鉴权控制帧中密码字段以协议字段形式传输，项目本身不额外提供传输加密。因此生产部署应放在可信内网，或通过 TLS / VPN / 安全隧道承载；这一点与“统一账号密码带来的管理便利”是两个独立问题。

---

## 3. 与 FileServer 的核心区别

### 3.1 一句话区别

| 项目 | 访问准入 |
|---|---|
| **SharePanel 本项目** | **账号和密码才可访问**。客户端必须用分组账号密码鉴权成功，才被登记为组成员并获得文件访问能力。 |
| **FileServer** | **不需要账号和密码即可访问**。其 Web 控制台和节点资源默认按免鉴权方式接入；虽然它提供可选 `--auth-key`，但默认访问不要求账号密码。 |

这就是两者的核心差异：SharePanel 把“能否访问”绑定在分组凭据上；FileServer 默认开放访问。

### 3.2 SharePanel 的访问模型

SharePanel Web 控制台是一个**已鉴权 HTTP 网关 + 浏览器页面**的组合：

```text
浏览器
  │  HTTP
  ▼
sdk_file_transfer_web（必须以 admin1/secret 登录分组）
  │  TCP 分组协议
  ▼
分组服务器（校验账号密码、维护 groupId）
  │
  ▼
其他已鉴权客户端
```

浏览器访问 Web 控制台时还必须单独登录。`GET /` 返回静态页面，但所有 `/api/*`、`/upload`、`/raw`、`/download` 等接口都要求有效会话；未登录访问返回 401，页面脚本收到 401 后跳转到 `/login`。登录凭据复用网关配置中的分组 Web 登录密码，成功时下发 `HttpOnly`、`SameSite=Lax` 的 `sp_session` Cookie，有效期 12 小时。

这层浏览器登录不替代系统级分组鉴权：

- Web 网关进程启动时仍然必须使用分组账号密码完成鉴权；
- 鉴权失败时，网关无法注册为组成员，也无法获取在线客户端列表；
- 所有跨客户端推送、拉取都依赖网关持有的有效分组凭据；
- 没有分组凭据的客户端根本不会出现在成员列表，也不具备收发文件的前置条件；
- 即使拿到浏览器会话，用户仍只能操作网关已加入的那个分组，无法越过服务端分组隔离。

因此，账号密码既是 SharePanel 的**系统准入条件**，也是浏览器访问 HTTP 控制台的**独立门禁**。

网络监听上，`examples/sdk/sdk_file_transfer_web.cpp` 默认绑定 `0.0.0.0:19080`，可通过 `SHAREPANEL_WEB_HOST` 改为 `127.0.0.1` 仅本机调试。默认监听全网卡是为了让局域网设备直接使用 Web 控制台，而不是把页面局限为本机调试工具。

### 3.3 对照表

| 维度 | SharePanel 本项目 | FileServer 参考项目 |
|---|---|---|
| 身份模型 | 分组账号 + 密码 + 节点 `guid` | 节点 SN / 名称 / 根目录 / 种子节点 |
| 访问准入 | **必须账号密码鉴权成功才可访问分组资源** | **默认不需要账号密码即可访问** |
| 服务端鉴权 | 客户端发送 `group.auth.req`，服务端校验后分配 `groupId` | 默认免鉴权；可选 `--auth-key` 做 HMAC-SHA256 挑战应答 |
| Web 控制台 | 浏览器需先登录并建立会话；网关自身也必须以分组凭据入组 | 浏览器直接访问节点 Web 控制台，默认无账号密码步骤 |
| 凭据暴露面 | 密码保存在客户端配置 / 环境变量 / 服务端分组数据库，不暴露给浏览器 | 依据其自身配置与部署方式管理 |
| 管理边界 | 以分组为单位，成员列表、转发、文件路由都按 `groupId` 隔离 | 以节点与目录为单位，强调多根目录、种子、发现与分发 |
| 文件数据面 | 单播由分组服务器转发统一 `Data` 帧；广播走 MQTT；服务器不存文件 | 节点间私有 TCP 协议直连，支持 push/pull/sync 与目录镜像 |

一句话概括：

> **FileServer 默认免账号密码访问；SharePanel 必须先通过分组账号密码鉴权，账号密码是访问本项目资源的必要前提。**

---

## 4. Web 上传/下载 与 客户端推送/拉取 的本质区别

这是最容易混淆的一组概念。它们都在同一个页面上出现，但工作层次完全不同。

### 4.1 定义

- **Web 上传（upload）**：浏览器把本地文件通过 HTTP 写到 Web 网关的本地目录。它只涉及“浏览器 ↔ 网关”，不直接涉及分组服务器或其他客户端。
- **Web 下载（download）**：浏览器通过 HTTP 从 Web 网关的接收目录取回文件。它同样只涉及“浏览器 ↔ 网关”。
- **客户端推送（push）**：已鉴权的 SDK 客户端把文件通过分组服务器单播给另一个 GUID，写入对端 `incomingDirectory`。
- **客户端拉取（pull）**：已鉴权的 SDK 客户端向目标 GUID 请求其 `outgoingRoot` 下的文件，经分组服务器回传并写入本机 `incomingDirectory`。

### 4.2 对比表

| 维度 | Web 上传 | Web 下载 | 客户端推送 | 客户端拉取 |
|---|---|---|---|---|
| 操作方向 | 浏览器 → 网关 | 网关 → 浏览器 | 本机客户端 → 目标客户端 | 目标客户端 → 本机客户端 |
| 使用对象 | 浏览器用户 | 浏览器用户 | 已鉴权 SDK 客户端 | 已鉴权 SDK 客户端 |
| 使用协议 | HTTP `/upload` | HTTP `/download` | 分组 TCP/UDP/WebSocket/MQTT 上的统一 `Data` 帧 | 同左 |
| 是否需要账号密码 | 浏览器需登录；网关必须持有效分组凭据 | 浏览器需登录；网关必须持有效分组凭据 | 是，必须 `authenticated == true` | 是，必须 `authenticated == true` |
| 源位置 | 用户电脑上的浏览器文件 | 网关 `incomingDirectory` | 网关本地文件 / SDK 本地文件 | 目标客户端 `outgoingRoot` |
| 目标位置 | 网关 `outgoingDirectory`（或上传临时区） | 用户电脑下载目录 | 目标客户端 `incomingDirectory` | 本机 `incomingDirectory` |
| 经过分组服务器 | 否 | 否 | 是，服务器仅转发不落盘 | 是，服务器仅转发不落盘 |
| 典型目的 | 先把文件放到网关，供后续推送 | 取回已经收到的文件 | 把文件发给某个明确 GUID | 从某个明确 GUID 取文件 |
| 失败影响范围 | 仅网关本地文件 | 仅当前下载 | 单个传输任务 | 单个传输任务 |
| 是否属于文件数据面 | 否，属于 HTTP 管理面 | 否，属于 HTTP 管理面 | 是，属于 SDK 文件数据面 | 是，属于 SDK 文件数据面 |

### 4.3 组合关系

Web 上传/下载是**管理面**，客户端推送/拉取是**数据面**。两者经常串联使用：

```text
场景 A：浏览器上传并推送
  浏览器文件 --Web 上传--> 网关 outgoing
                         --客户端推送--> 目标客户端 incoming

场景 B：从客户端拉取并下载
  目标客户端 outgoing --客户端拉取--> 网关 incoming
                      --Web 下载--> 浏览器下载目录
```

因此：

- Web 页面上的“上传成功”不代表文件已经到了其他客户端，只代表到达网关；
- 只有“推送 completed”才表示分组数据面完成；
- Web 页面上的“下载”只从网关取文件，不会主动去连任何客户端；
- 客户端拉取把文件放进网关 `incomingDirectory` 后，页面才会把它列入可下载文件。

### 4.4 路径边界

Web 层和 SDK 层都只接受**根目录内的相对路径**，绝对路径、`..`、盘符和越界符号链接会被拒绝：

- Web 上传根目录：网关 `outgoingDirectory`
- Web 下载根目录：网关 `incomingDirectory`
- 客户端本地文件根目录：`SHAREPANEL_WEB_PEER_ROOT` 指向的统一目录；配置后推送写入与拉取读取都基于该目录
- 客户端推送目标：对端本地文件根目录
- 客户端拉取源：对端本地文件根目录
- 远程目录操作：`/api/peer/fs/mkdir|delete|rmdir|sync` 只接受相对路径，由 `FileTransferService` 在对端根目录内执行

这种路径沙箱把 HTTP 操作限制在网关自身目录内，把跨客户端操作限制在已鉴权的 `guid` 与文件根目录内。

---

## 5. 安全边界总结

1. **账号密码是访问前提**：SharePanel 客户端与 Web 网关都必须通过分组账号密码鉴权；`fileserver` 默认不需要账号密码即可访问。
2. **密码保管在哪里**：客户端配置、环境变量或服务端分组数据库；分组密码同时作为 Web 登录密码使用，但只在登录请求中校验，不出现在 Web 页面响应或配置回显里。
3. **谁决定可见成员**：服务端根据 `groupId` 维护成员列表，客户端只能看到同组在线节点。
4. **谁搬运文件字节**：SDK 文件服务通过统一 `Data` 帧在客户端之间搬运；分组服务器负责转发，不落盘。
5. **Web 网关的职责**：HTTP 协议转换、目录管理、任务状态、进度聚合、文件暂存；它本身是一个已经通过账号密码鉴权的分组客户端。
6. **部署提醒**：Web 网关默认 `SHAREPANEL_WEB_HOST=0.0.0.0`，面向局域网使用；当前已有浏览器登录页与会话 Cookie，但 HTTP 本身仍未内置 TLS。公网场景必须再叠加 HTTPS、VPN 或安全隧道，不要裸映射 HTTP 端口；仅本机调试时显式设置 `SHAREPANEL_WEB_HOST=127.0.0.1`。

### 5.1 Web 网关网络暴露级别

| 场景 | 配置 | 说明 |
|---|---|---|
| 仅本机 | `SHAREPANEL_WEB_HOST=127.0.0.1` | 回环监听，调试用；此时 Web 页面无法替代直接操作本机文件，价值有限。 |
| 局域网（默认） | `SHAREPANEL_WEB_HOST=0.0.0.0` | 监听所有 IPv4 网卡，同网段浏览器通过 `http://<网关IP>:19080/` 使用完整控制台。 |
| 公网 | `0.0.0.0` + HTTPS/认证反向代理/VPN | 不直接暴露裸 HTTP；浏览器必须先通过 Web 登录，公网还需传输层认证与加密。 |

### 5.2 浏览器会话与接口保护

- 公开路由仅包括 `GET /login`、`GET /api/session` 和 `POST /api/login`；其余页面、API、下载、预览、上传都必须携带有效会话。
- `/api/push` 与 `/upload` 在 HTTP 头解析阶段就分流，鉴权检查也前移到该阶段，未登录无法绕过路由拦截直接上传。
- 响应统一带 `Cache-Control: no-store`、`X-Content-Type-Options: nosniff` 和 `Referrer-Policy: no-referrer`。
- 分组信息通过 `GET /api/group` 返回分组显示名、`groupId`、分组账号、网关 GUID、客户端数量，不返回密码。

### 5.3 文件执行安全

SharePanel 只搬运文件字节，不执行收到的文件；源码中不存在 `QProcess`、`system()`、`popen()` 等执行本地文件的调用。作为纵深防御：

- `FileTransferService` 与 `MqttFileBroadcast` 在写入 `.part` 和最终提交文件时清除 owner/group/others 执行位；
- Web 分片上传、续传临时文件和推送临时文件同样清除执行位；
- 可执行文件与脚本后缀（如 `exe`、`bat`、`sh`、`ps1`、`py`、`js`、`jar`、`apk`、`svg`）在 `/raw` 内联预览时改为 `application/octet-stream` + `Content-Disposition: attachment`，并附加 `Content-Security-Policy: sandbox`；
- 下载接口始终使用附件下载并带 `nosniff`。

这些措施保证客户端拿到的是普通数据文件，而不是可被项目自身或浏览器直接执行的内容。

### 5.4 客户端显示名与别名

同一分组内允许多个客户端使用相同原始 `name`，但服务端会在鉴权时按 `group_id` 检测冲突，并为冲突节点分配稳定别名：`name (2)`、`name (3)` …… 直到不与其他成员的 `name` 或 `alias` 冲突。别名通过 `group.auth.resp` 回传客户端，并进入 `group.list.resp` 和 `/api/clients`；Web 节点树优先显示 `alias/originalName`，避免用户无法区分同名终端。GUID 仍是唯一身份标识，别名只影响显示。
