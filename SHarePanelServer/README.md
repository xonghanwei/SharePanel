# SharePanel Server SDK

独立的 SharePanel **服务端** SDK 组件。它与上游 `d:\CodeBudd\SHarePanel` 完全分离：
上游工程未被修改，本目录是从上游拷贝后按“服务端”职责裁剪出来的独立工程。

## 组件内容

| 目录 | 说明 |
| --- | --- |
| `include/SharePanel/SDK/SharePanelServerSdk.h` | 服务端 SDK 门面（仅服务端入口） |
| `include/SharePanel/SDK/SharePanelSdkTypes.h` | 客户端/服务端共用的 `Status` / `Result` / 编解码类型 |
| `src/sdk/SharePanelServerSdk.cpp` | 服务端门面实现（监听器 + 分组管理） |
| `src/group/` | 分组目录实现（SQLite / PostgreSQL）与分组协议 |
| `src/net/`, `src/core/`, `src/forward/` | 服务端协议栈与传输实现 |
| `tests/server_tests/` | 服务端测试套件 |
| `examples/server/` | 服务端快速上手示例 |
| `apps/sharepanel-node/` | 上游 node 的服务端化副本（仅 server 角色） |
| `apps/sharepanel-intermediate/` | 中间服务器：服务单个分组的成员转发与跨组上行 |
| `apps/sharepanel-admin-web/` | 管理端 Web 控制台（超管页面） |
| `apps/sharepanel-admin-ui/` | 管理端桌面 UI（Qt Widgets） |

三个应用都只链接 `SharePanelServerSdk`，源码由上游工程派生而来，
上游 `d:\CodeBudd\SHarePanel` 保持只读、未被修改。

`apps/sharepanel-node` 的派生规则固化在 `tools/derive_server_node.py`：
上游 node 的 `client` / `broadcast-send` / `broadcast-receive` 三个客户端角色
依赖 `connectTcpClient`、`connectMqttClient` 与 `SharePanel/File/*` 模块，
这些只存在于客户端 SDK，因此服务端副本只保留 `server` 角色。
上游 node 仍完整保留全部四种模式。

`apps/sharepanel-intermediate` 是**中间服务器**（不是网关）：它按分组 ID 建立，
由上层服务器创建并下发分组信息，设计见 `docs/INTERMEDIATE_SERVER_DESIGN.md`。
当前已完成 G0/G1/G2 与 G3 的按组转发：组内成员转发、跨组拒绝与跨组上行汇聚
（`group.exchange.publish.req` → 中心 → 成员同步收到 `group.exchange.publish.resp`），
以及上层服务器按消息携带的 `targetGroupId` 把消息转发给对应的分组服务器
（每组唯一），由该分组服务器投递给本组成员。

客户端**无需任何改动**：普通 `group.send.req` / `group.data.req`（只带 `targetGuid`、
不带分组信息）在源分组服务器发现目标不在本组时，由服务端分装成
`group.cross.forward.req` 上行；上层服务器用 `targetGuid` 查库（或命中缓存模板）补出目标组 ID，
转 `group.cross.deliver` 给目标分组服务器，后者拆包还原后投递给本组成员。
源分组服务器立即回 `ok=true`，跨组投递异步完成。

**职责边界**：

| 组件 | 是否鉴权 | 职责 |
|---|---|---|
| 上层服务器（中心 / 管理端） | 账号密码鉴权 | 校验客户端、维护分组与成员、下发「客户端连到哪个分组服务器」与分发令牌 |
| 分组服务器 = 中间服务器（`sharepanel-intermediate`） | 不鉴权 | 接纳被分发的客户端（`group.join.req`）、组内转发、跨组上行汇聚 |

> **分组服务器与中间服务器是同一个组件**，不是两个服务器：一组一进程，
> 由上层服务器创建并下发分组信息。

中间服务器常用命令行参数：

```powershell
sharepanel-intermediate.exe --group-id 1001 --client-port 19100 `
    --db .\sharepanel_groups.sqlite3 `
    --dispatch-token <上层服务器下发的分发令牌> `
    --uplink true --center-host 10.0.0.10 --center-port 19562 `
    --center-account gw1001 --center-guid intermediate-1001 `
    --exchange g1.to.g2.alerts --exchange-type alarm.v1 `
    --exchange-selector all_online --exchange-rate-limit 60
```

中心密码优先走环境变量 `SHAREPANEL_INTERMEDIATE_CENTER_PASSWORD`，
分发令牌优先走 `SHAREPANEL_INTERMEDIATE_DISPATCH_TOKEN`；
`--exchange` / `--exchange-type` 可重复。通道未配置时上行请求默认拒绝。

上层服务器启用按组转发时，用 `--group-server-account` 声明哪些中心账号是
分组服务器的上行账号（可重复，每个分组只能有一个分组服务器）：

```powershell
sharepanel-node.exe --mode server --tcp-port 19020 `
    --db .\sharepanel_groups.sqlite3 `
    --group-server-account gw1001 --group-server-account gw1002
```

成员发出的 `group.exchange.publish.req` 必须带 `targetGroupId`（目标组 ID，
不能为 0 或与源组相同）。中心按该 ID 查分组服务器对应表，把消息封装为
`group.exchange.deliver` 发给目标分组服务器；目标组服务器再按本组在线成员
投递。未注册的目标组返回 `target group server is not available`，不泄露分组是否存在。

服务端 SDK **不包含**任何客户端能力：没有 `LocalClient` / `TcpClientChannel` /
`WebSocketCloudTransport` 客户端传输，也没有 `connectTcpClient` 这类入口，
同时不包含文件传输（`FileTransferService` / `MqttFileBroadcast`）等纯客户端模块。

## 构建与测试

SDK 公共接口保持不变，通过 `CMAKE_PREFIX_PATH` 选择 Qt 5.15 或 Qt 6.12
（CMake 自动识别 `Qt5` / `Qt6`，安装后的 CMake 包配置也会自动依赖对应的 Qt 主版本）。

Qt 6.12：

```powershell
cmake -S d:\CodeBudd\SHarePanelServer -B d:\CodeBudd\SHarePanelServer\build-qt6 `
      -G "MinGW Makefiles" -DCMAKE_BUILD_TYPE=Release `
      -DCMAKE_PREFIX_PATH=C:/Qt/6.12.0/mingw_64 `
      -DCMAKE_CXX_COMPILER=C:/Qt/Tools/mingw1310_64/bin/g++.exe
cmake --build d:\CodeBudd\SHarePanelServer\build-qt6 -j 4
$env:PATH = "C:/Qt/Tools/mingw1310_64/bin;C:/Qt/6.12.0/mingw_64/bin;$env:PATH"
ctest --test-dir d:\CodeBudd\SHarePanelServer\build-qt6 --output-on-failure
```

Qt 5.15：

```powershell
cmake -S d:\CodeBudd\SHarePanelServer -B d:\CodeBudd\SHarePanelServer\build-qt5 `
      -G "MinGW Makefiles" -DCMAKE_BUILD_TYPE=Release `
      -DCMAKE_PREFIX_PATH=C:/Qt/5.15.2/mingw81_64 `
      -DCMAKE_CXX_COMPILER=C:/Qt/Tools/mingw1310_64/bin/g++.exe
cmake --build d:\CodeBudd\SHarePanelServer\build-qt5 -j 4
$env:PATH = "C:/Qt/Tools/mingw1310_64/bin;C:/Qt/5.15.2/mingw81_64/bin;$env:PATH"
ctest --test-dir d:\CodeBudd\SHarePanelServer\build-qt5 --output-on-failure
```

> Qt 5.15 的 MinGW 套件自带 GCC 8.1，其 `<filesystem>` 实现有缺陷，而 SDK 公共头文件
> 使用了 `std::filesystem::path`；请使用支持完整 C++17 `<filesystem>` 的编译器
> （如 MinGW 11.2 / 13.1，或 MSVC 2019+）配合 Qt 5.15 构建。
> 运行时 `PATH` 中需先放编译器 bin 再放 Qt bin，确保加载与可执行文件一致的 `libstdc++-6.dll`。

### Linux（以 Ubuntu 24.04 为例）

按目标 Qt 主版本安装开发包（PostgreSQL 支持可另装 `libqt6sql6-psql` / `libqt5sql5-psql`）：

```bash
# Qt 6
sudo apt install cmake g++ qt6-base-dev qt6-websockets-dev libqt6sql6-sqlite
# Qt 5
sudo apt install cmake g++ qtbase5-dev libqt5websockets5-dev libqt5sql5-sqlite
```

Qt 6（使用 Qt 在线安装的 6.12 时，将 `CMAKE_PREFIX_PATH` 指向其安装目录）：

```bash
cmake -S /path/to/SHarePanelServer -B build-linux-qt6 \
      -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_PREFIX_PATH=/usr/lib/x86_64-linux-gnu/cmake/Qt6
cmake --build build-linux-qt6 -j 4
ctest --test-dir build-linux-qt6 --output-on-failure
```

Qt 5：

```bash
cmake -S /path/to/SHarePanelServer -B build-linux-qt5 \
      -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_PREFIX_PATH=/usr/lib/x86_64-linux-gnu/cmake/Qt5
cmake --build build-linux-qt5 -j 4
ctest --test-dir build-linux-qt5 --output-on-failure
```

无图形显示环境下运行测试或桌面管理端时设置 `QT_QPA_PLATFORM=offscreen`。
Windows 专用的 WMI 硬件采集器与 `wbemuuid` / `ole32` / `oleaut32` 仅在 `WIN32` 下编译链接；
Linux 走 Qt 可移植硬件采集器，看门狗诊断使用 `/proc/self/task`。

产物：`build-qt5/libSharePanelServerSdk.a` 或 `build-qt6/libSharePanelServerSdk.a`
（Linux 下为 `build-linux-qt5/libSharePanelServerSdk.a` / `build-linux-qt6/libSharePanelServerSdk.a`；
静态库，依赖对应 Qt 版本的 Core / Network / WebSockets / Sql；桌面管理端额外依赖 Widgets）。

## 安装与使用

```powershell
cmake --install d:\CodeBudd\SHarePanelServer\build --prefix d:\CodeBudd\SHarePanelServer\dist
```

消费方工程：

```cmake
find_package(SharePanelServer REQUIRED)
target_link_libraries(my_server PRIVATE SharePanel::SharePanelServerSdk)
```

```cpp
#include <QCoreApplication>
#include "SharePanel/SDK/SharePanelServerSdk.h"

using namespace sc::sdk;

// 分组库走 QtSql，调用前必须先创建 QCoreApplication 实例，
// 否则 QSqlDatabase 会在加载驱动插件时段错误。
int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);

    GroupServerOptions groupOptions;
    groupOptions.enabled = true;
    groupOptions.databasePath = "sharepanel_groups.sqlite3";

    GroupAdminHandle admin;
    SharePanelServerSdk::openGroupDatabase(groupOptions, &admin);

    TcpServerOptions tcpOptions;
    tcpOptions.port = 19561;
    TcpServerHandle server;
    SharePanelServerSdk::startTcpServer(tcpOptions, &server);
    return app.exec();
}
```

## 服务端 API 一览

- `SharePanelServerSdk::openGroupDatabase`（SQLite / PostgreSQL 分组库）
- `SharePanelServerSdk::startUdpServer / startTcpServer / startMqttServer / startWebSocketServer`
- `SharePanelServerSdk::startIntermediateServer`（中间服务器，含跨组上行）
- 句柄：`ServerHandle`（UDP）、`TcpServerHandle`、`MqttServerHandle`、`WebSocketServerHandle`、`IntermediateServerHandle`
- 分组管理：`GroupAdminHandle`（超级管理员登录、建组、建客户端账号、程序类型等）
- 负载工具：`makePayload` / `makePayloadDataset` / `encodeMessage` / `decodeMessage`

## PostgreSQL 集成测试

测试默认只跑 SQLite。PostgreSQL 用例是可选的，且**会清空目标库中的 SharePanel 表**，
因此必须指向一个专用测试库：

```powershell
$env:SHAREPANEL_TEST_PG_HOST = "127.0.0.1"
$env:SHAREPANEL_TEST_PG_DATABASE = "sharepanel_test"   # 专用库，切勿指向业务库
$env:SHAREPANEL_TEST_PG_PORT = "5432"
$env:SHAREPANEL_TEST_PG_USER = "postgres"
$env:SHAREPANEL_DB_PASSWORD = "123"
ctest --test-dir d:\CodeBudd\SHarePanelServer\build --output-on-failure
```

未设置 `SHAREPANEL_TEST_PG_HOST` / `SHAREPANEL_TEST_PG_DATABASE` 时该用例直接跳过。

## 重新生成拆分产物

客户端 / 服务端的拆分脚本位于 `d:\CodeBudd\SHarePanelClient\tools\split_sdk_sources.py`，
它只读取上游工程，同时重写两个工程的派生源码与按端裁剪的公共头文件。
