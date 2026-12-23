# SharePanel Client SDK

独立的 SharePanel **客户端** SDK 组件。它与上游 `d:\CodeBudd\SHarePanel` 完全分离：
上游工程未被修改，本目录是从上游拷贝后按“客户端”职责裁剪出来的独立工程。

## 组件内容

| 目录 | 说明 |
| --- | --- |
| `include/SharePanel/SDK/SharePanelClientSdk.h` | 客户端 SDK 门面（仅客户端入口） |
| `include/SharePanel/SDK/SharePanelSdkTypes.h` | 客户端/服务端共用的 `Status` / `Result` / 编解码类型 |
| `src/sdk/SharePanelClientSdk.cpp` | 客户端门面实现（UDP/TCP/MQTT/WebSocket 客户端） |
| `src/net/`, `src/core/`, `src/group/`, `src/file/` | 协议栈与客户端传输实现 |
| `tests/client_tests/` | 客户端测试套件 |
| `examples/client/` | 客户端快速上手示例 |
| `tools/split_sdk_sources.py` | 从上游重新生成客户端/服务端两套源码的拆分脚本 |

客户端 SDK **不包含**任何服务端能力：没有分组数据库（SQLite/PostgreSQL）、没有
`LocalServer`、没有 `TcpServerChannel`、没有 WebSocket 服务端，也没有
`openGroupDatabase` / `startTcpServer` 这类入口。

## 构建与测试

同一套源码与公开接口支持 Qt 5.15 和 Qt 6.12；CMake 根据 `CMAKE_PREFIX_PATH`
自动选择 Qt 主版本（也可用 `-DLS_QT_MAJOR=5` / `6` 显式指定），安装导出的
`SharePanelClientConfig.cmake` 会查找对应的 Qt 版本。

Qt 6.12：

```powershell
cmake -S d:\CodeBudd\SHarePanelClient -B d:\CodeBudd\SHarePanelClient\build `
      -G "MinGW Makefiles" -DCMAKE_BUILD_TYPE=Release `
      -DCMAKE_PREFIX_PATH=C:/Qt/6.12.0/mingw_64 `
      -DCMAKE_CXX_COMPILER=C:/Qt/Tools/mingw1310_64/bin/g++.exe
cmake --build d:\CodeBudd\SHarePanelClient\build -j 4
ctest --test-dir d:\CodeBudd\SHarePanelClient\build --output-on-failure
```

Qt 5.15（需使用 GCC 9 及以上的 MinGW 工具链，Qt 5.15.2 自带的 GCC 8.1
`std::filesystem` 头文件有编译缺陷）：

```powershell
cmake -S d:\CodeBudd\SHarePanelClient -B d:\CodeBudd\SHarePanelClient\build-qt5 `
      -G "MinGW Makefiles" -DCMAKE_BUILD_TYPE=Release `
      -DCMAKE_PREFIX_PATH=C:/Qt/5.15.2/mingw81_64 `
      -DCMAKE_CXX_COMPILER=C:/Qt/Tools/mingw1310_64/bin/g++.exe `
      -DLS_QT_MAJOR=5
cmake --build d:\CodeBudd\SHarePanelClient\build-qt5 -j 4
ctest --test-dir d:\CodeBudd\SHarePanelClient\build-qt5 --output-on-failure
```

产物：`libSharePanelClientSdk.a`（静态库），可分别安装到 `dist-qt6` / `dist-qt5`。

## 安装与使用

```powershell
cmake --install d:\CodeBudd\SHarePanelClient\build --prefix d:\CodeBudd\SHarePanelClient\dist
```

消费方工程：

```cmake
find_package(SharePanelClient REQUIRED)
target_link_libraries(my_app PRIVATE SharePanel::SharePanelClientSdk)
```

```cpp
#include "SharePanel/SDK/SharePanelClientSdk.h"

using namespace sc::sdk;

TcpClientOptions options;
options.host = "127.0.0.1";
options.port = 19561;
options.groupClient.guid = "guid-quickstart";
options.groupClient.account = "quickstart";
options.groupClient.password = "quickstart";

TcpClientHandle client;
if (SharePanelClientSdk::connectTcpClient(options, &client).ok()) {
    client.send(SharePanelClientSdk::makePayload(std::string("hello")));
}
```

## 客户端 API 一览

- `SharePanelClientSdk::connectUdpClient / connectTcpClient / connectMqttClient / connectWebSocketClient`
- 句柄：`ClientHandle`（UDP）、`TcpClientHandle`、`MqttClientHandle`、`WebSocketClientHandle`
- 负载工具：`makePayload` / `makePayloadDataset` / `encodeMessage` / `decodeMessage` / `clientIdFromGuid`
- 发送队列：`ISendQueue` / `SendQueue`（`ClientHandle::sendQueue()`）
- 分组客户端：`GroupClientConfig`（账户 / 密码 / GUID / 名称）与 `groupAuthState()`
- ArtNet 事件编解码器：`SharePanel/Codec/ArtNetEventCodec.h` 中的 `sc::codec::ArtNetEventCodec`（`encode` / `decode`，支持 Modbus TCP/RTU、GenericHex、GenericApiHex、ArtNet 与 Auto 识别）

## 重新生成拆分产物

上游升级后，可重新运行拆分脚本（脚本只读取上游，不写入上游）：

```powershell
cd d:\CodeBudd\SHarePanelClient
python tools/split_sdk_sources.py
```

脚本会重写两个工程的 `src/sdk/*Sdk.cpp`、`src/net/TcpControlChannel.cpp`、
`src/net/CloudTransports.cpp`、`src/group/GroupProtocol.cpp` 以及按端裁剪的公共头文件。
