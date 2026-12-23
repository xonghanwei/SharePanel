> **本目录说明**
> `d:\CodeBudd\SHarePanelClient` 是从上游 `d:\CodeBudd\SHarePanel` 拆分出的**客户端 SDK** 组件。
> 客户端只保留 `include/SharePanel/SDK/SharePanelClientSdk.h` 暴露的客户端入口，
> 不含分组数据库与服务端监听器；服务端能力位于 `d:\CodeBudd\SHarePanelServer`。
> 下文为上游原始文档，接口名 `SharePanelSdk` 在客户端工程中对应 `SharePanelClientSdk`。

# SHarePanel SDK 使用说明书

| 项目 | 内容 |
|---|---|
| 文档版本 | v1.0 |
| 适用组件 | `SharePanelSdk` |
| SDK 版本 | `1.0.0` |
| 技术基线 | Qt6、C++17、CMake |
| 统一入口 | `SharePanel/SDK/SharePanelSdk.h` |
| 命名空间 | `sc::sdk` |

---

## 1. 组件概述

`SharePanelSdk` 是在现有 `SharePanelCore`、`SharePanelNet` 之上新增的统一门面组件。它不替换底层协议实现，而是收敛构造顺序、生命周期和常用调用方式，便于二次集成。

### 1.1 模块划分

| 层次 | 组件 | 职责 |
|---|---|---|
| SDK 门面层 | `SharePanelSdk`、`ServerHandle`、`ClientHandle`、`TcpServerHandle`、`TcpClientHandle` | 对外暴露统一 API、配置结构、结果类型和句柄 |
| 网络层 | `LocalServer`、`LocalClient`、`TcpServerChannel`、`TcpClientChannel` | UDP 服务端/客户端、TCP 全广播与定向单播通道、准入与拒绝 |
| 核心层 | `ProtocolCodec`、`BusinessPayloadCodec`、`Message`、`MetricsCollector` | 消息编解码、业务载荷封装、指标统计 |
| 文件传输层 | `FileTransferCodec`、`FileTransferService`、`MqttFileBroadcast` | 文件分块帧编解码、TCP 单播 push/pull 状态机、MQTT 分组广播分发、CRC32C/SHA-256 校验与本地文件读写 |
| 支撑层 | `identity`、`flow`、`persistence`、`forward`、`load` | 身份生成、优先级、持久化、转发与负荷编解码 |

### 1.2 对外能力

- 启动/停止 UDP 服务端。
- 创建 UDP 客户端，支持单播、广播、ACK/NACK、优先级和分组。
- 启动/关闭 TCP 服务端全广播通道，并按服务端分配的 `clientId` 定向单播。
- 创建 TCP 客户端，支持显式拒绝状态与原因查询。
- 创建业务载荷、编码/解码完整消息。
- 注入使用者自定义载荷数据集编解码器，支持自定义通讯格式。
- 通过内置发送队列管理重复、延迟和间隔发送。
- 通过 MQTT 客户端/服务端句柄发布、订阅并统计云通道收发密度。
- 通过 WebSocket 客户端/服务端句柄广播发布并验证 35 终端高密度收发。
- 通过 SQLite3 分组账号、唯一/自动分组 ID、客户端 GUID 与名称实现分组鉴权、成员查询和按 GUID 定向发送，覆盖 UDP/TCP/MQTT/WebSocket。
- 通过专用文件分块消息与会话状态机完成 TCP 单播 push/pull；服务端只按 GUID 转发字节，不保存文件。
- 通过 MQTT 主题发布/订阅把同一文件广播给桥接分组内的客户端，复用统一文件消息与校验，Broker 不保存文件。
- 提供 `sharepanel-node` 独立进程，与 SDK 一起支持 Windows、Android、Linux x86-64 和 Linux arm64，可直接作为分组服务、客户端或 MQTT 广播收发节点部署。
- 通过内置超级管理员创建、删除普通管理员账号；密码使用随机盐与迭代哈希存储，管理操作强制权限校验。
- 提供浏览器文件传输测试控制台，可查看分组客户端、选择目标推送/拉取文件，并实时显示进度与速率。
- 读取运行时指标与连接统计。
- 统一返回 `Result`，避免调用方直接处理底层布尔返回值差异。

---

## 2. 安装与引入方式

### 2.1 源码构建

要求：

- CMake 3.20+
- C++17 编译器
- Qt6：`Core`、`Network`

```powershell
cmake -S . -B build -DCMAKE_PREFIX_PATH="C:/Qt/6.12.0/msvc2022_64"
cmake --build build --target SharePanelSdk -j 4 --config Debug
cmake --install build --prefix "D:/sdk/SharePanel" --config Debug
```

单配置生成器（例如 MinGW Makefiles）可省略 `--config`；Visual Studio 等多配置生成器必须让安装配置与实际构建配置一致。

安装后目录结构示例：

```text
D:/sdk/SharePanel/
  include/SharePanel/SDK/SharePanelSdk.h
  include/SharePanel/Net/...
  include/SharePanel/Core/...
  lib/SharePanelCore.lib
  lib/SharePanelNet.lib
  lib/SharePanelSdk.lib
  lib/cmake/SharePanel/SharePanelConfig.cmake
  lib/cmake/SharePanel/SharePanelTargets.cmake
```

### 2.2 在第三方 CMake 项目中引入

```cmake
cmake_minimum_required(VERSION 3.20)
project(MyApp LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)

find_package(Qt6 REQUIRED COMPONENTS Core Network)
find_package(SharePanel REQUIRED)

add_executable(my_app main.cpp)

target_link_libraries(my_app
    PRIVATE
        SharePanel::SharePanelSdk
        Qt6::Core
        Qt6::Network
)
```

配置时指定 SDK 安装前缀：

```powershell
cmake -S . -B out -DCMAKE_PREFIX_PATH="D:/sdk/SharePanel;C:/Qt/6.12.0/msvc2022_64"
cmake --build out
```

### 2.3 引入头文件

```cpp
#include "SharePanel/SDK/SharePanelSdk.h"
```

一般只需要在应用入口包含该头文件。进阶场景可继续包含底层头文件，例如：

```cpp
#include "SharePanel/Core/BusinessPayloadCodec.h"
#include "SharePanel/Net/LocalServer.h"
```

---

## 3. 核心功能说明

### 3.1 UDP 服务端

通过 `SharePanelSdk::startUdpServer()` 创建。底层封装 `LocalServer`：

- 默认 8 个发送 I/O shard；
- 客户端硬上限 35；
- 第 36 个客户端收到 `client_limit_reached` 拒绝；
- 通过 `ServerHandle::setMessageHandler()` 或 `UdpServerOptions::messageHandler` 接收消息。

### 3.2 UDP 客户端

通过 `SharePanelSdk::connectUdpClient()` 创建。底层封装 `LocalClient`：

- 支持 `Unicast`、`Broadcast`、`Multicast`；
- 支持 `AckNack`、`BestEffort`、`Reliable` QoS；
- 支持优先级请求与优先级发送；
- 支持加入/退出分组；
- 默认以 `clientId` 作为接收作用域；
- 收到拒绝后可通过 `ClientHandle::rejectionReason()` 查询原因。

### 3.3 TCP 全广播通道

- 服务端收到任意客户端帧后广播给全部已连接客户端；
- 默认最多 35 个 TCP 客户端；
- 超限连接收到 `client_limit_reached` 控制帧；
- 逐 socket 独立写队列；
- 1ms 定时 flush；
- 慢客户端超过队列阈值时只断开该客户端。

### 3.4 编解码工具

| 接口 | 作用 |
|---|---|
| `SharePanelSdk::makePayload(Bytes)` | 把裸业务字节封装为可发送的业务载荷段 |
| `SharePanelSdk::makePayload(std::string)` | 把字符串封装为业务载荷段 |
| `SharePanelSdk::encodeMessage(Message)` | 将完整消息编码为线路字节 |
| `SharePanelSdk::decodeMessage(Bytes, Message*)` | 将线路字节解码为完整消息 |
| `SharePanelSdk::clientIdFromGuid()` | 从硬件 GUID 派生协议客户端 ID |

### 3.5 指标与统计

UDP 句柄通过 `MetricsSnapshot` 暴露：

- `rxBytes`
- `txBytes`
- `dropped`

TCP 服务端通过 `TcpServerStats` 暴露：

- `clientCount`
- `maxClientCount`
- `rejectedConnections`
- `slowClientDisconnects`
- `pendingWriteBytes`

### 3.6 统一日志出口

二次集成只需要注册一次全局日志出口：

```cpp
sc::sdk::SharePanelSdk::setLogSink(
    [](sc::sdk::LogLevel level,
       const std::string& component,
       const std::string& message) {
        std::cerr << '[' << sc::sdk::logLevelName(level) << "]["
                  << component << "] " << message << std::endl;
    });
```

统一出口会接收：

| 来源 | 日志级别 | component |
|---|---|---|
| UDP 服务端运行日志 | `Info` | `UdpServer` |
| UDP 客户端运行日志 | `Info` | `UdpClient` |
| TCP socket/帧/背压错误 | `Error` | `TcpServer` / `TcpClient` |
| UDP/TCP 连接拒绝 | `Warning` | `UdpClient` / `TcpClient` |
| SDK `Result` 同步失败 | `Error` | 对应句柄或模块 |
| 消息编解码失败 | `Error` | `Codec` |

原有的 `options.logHandler`、`options.errorHandler`、`options.rejectHandler` 仍然有效，并会在统一出口之后继续调用，便于兼容已有集成代码。

建议在创建任何 SDK 句柄之前先调用 `SharePanelSdk::setLogSink()`。

### 3.7 UDP 心跳

SDK 提供客户端心跳与服务端回应：

- 心跳只在无业务数据发送的空闲间隔内触发；
- 可通过 `HeartbeatOptions::enabled` 使能或禁用；
- 可通过 `HeartbeatOptions::intervalMs` 配置发送间隔，默认 15 秒，最小 15 秒；
- 短时演示或联调可调用 `ClientHandle::sendHeartbeatNow()` 手动发送，不受自动间隔等待影响；
- 心跳载荷由使用者通过 `HeartbeatOptions::payload` 自定义；
- 服务端在心跳载荷尾部追加 2 字节后缀后返回，默认后缀为 ASCII `!!`；
- 客户端收到回包后剥离后缀，再通过 `HeartbeatHandler` 返回用户原始载荷。

`HeartbeatOptions::timeoutMultiplier` 用于连接状态识别：连续未收到回包的心跳数达到该倍数时触发 `HeartbeatStatus::Timeout`。

---

## 4. 参数配置项

### 4.1 `UdpServerOptions`

| 字段 | 类型 | 默认值 | 说明 |
|---|---|---:|---|
| `port` | `uint16_t` | `0` | 必填，服务端 UDP 端口 |
| `ioShardCount` | `size_t` | `8` | 发送 shard 数，SDK 会裁剪到 `[1, 8]` |
| `heartbeatReplyEnabled` | `bool` | `true` | 是否回应业务心跳 |
| `heartbeatReplySuffix` | `Bytes` | `!!` | 服务端追加到心跳载荷尾部的 2 字节后缀 |
| `messageHandler` | `ServerMessageHandler` | 空 | 服务端收到消息时回调 |
| `logHandler` | `LogHandler` | 空 | 服务端日志回调 |

### 4.2 `UdpClientOptions`

| 字段 | 类型 | 默认值 | 说明 |
|---|---|---:|---|
| `clientId` | `uint32_t` | `0` | 必填，不能为 0 |
| `scopeIds` | `vector<uint32_t>` | 空 | 接收作用域；为空时自动填 `{clientId}` |
| `host` | `string` | `127.0.0.1` | 服务端地址 |
| `serverPort` | `uint16_t` | `0` | 必填，服务端 UDP 端口 |
| `localPort` | `uint16_t` | `0` | 本地 UDP 端口，0 表示系统分配 |
| `heartbeat` | `HeartbeatOptions` | 禁用 | 心跳配置 |
| `messageHandler` | `ClientMessageHandler` | 空 | 客户端收到消息时回调 |
| `rejectHandler` | `ClientRejectHandler` | 空 | 收到拒绝时回调 |
| `heartbeatHandler` | `HeartbeatHandler` | 空 | 心跳回应或超时回调 |
| `logHandler` | `LogHandler` | 空 | 客户端日志回调 |

### 4.3 `TcpServerOptions`

| 字段 | 类型 | 默认值 | 说明 |
|---|---|---:|---|
| `port` | `uint16_t` | `0` | 必填，TCP 监听端口 |
| `maxClientCount` | `size_t` | `35` | 最大连接数，最大不能超过 35 |
| `maxFrameBytes` | `quint32` | 16MB | 单帧最大字节数 |
| `maxPendingFramesPerClient` | `size_t` | `16384` | 单客户端写队列帧数上限 |
| `maxPendingBytesPerClient` | `size_t` | 64MB | 单客户端写队列字节上限 |
| `dataHandler` | `TcpDataHandler` | 空 | 收到客户端帧时回调 |
| `errorHandler` | `TcpErrorHandler` | 空 | 通道错误回调 |

### 4.4 `TcpClientOptions`

| 字段 | 类型 | 默认值 | 说明 |
|---|---|---:|---|
| `host` | `string` | `127.0.0.1` | TCP 服务端地址 |
| `port` | `uint16_t` | `0` | 必填，TCP 服务端端口 |
| `maxFrameBytes` | `quint32` | 16MB | 单帧最大字节数 |
| `dataHandler` | `TcpDataHandler` | 空 | 收到广播帧时回调 |
| `errorHandler` | `TcpErrorHandler` | 空 | socket 错误回调 |
| `rejectHandler` | `TcpRejectHandler` | 空 | 收到 `client_limit_reached` 时回调 |

### 4.5 `HeartbeatOptions`

| 字段 | 类型 | 默认值 | 说明 |
|---|---|---:|---|
| `enabled` | `bool` | `false` | 是否启用心跳 |
| `intervalMs` | `uint32_t` | `15000` | 无业务数据时的心跳间隔，最小 15000ms |
| `timeoutMultiplier` | `uint32_t` | `3` | 连续未回应心跳数达到该值时触发超时 |
| `payload` | `Bytes` | 空 | 使用者自定义心跳载荷 |
| `replySuffix` | `Bytes` | `!!` | 期望服务端追加的 2 字节后缀 |

---

## 5. 返回值说明

### 5.1 `Result`

```cpp
struct Result {
    Status status;
    std::string message;
    bool ok() const;
};
```

`ok() == true` 表示调用成功；否则应同时检查 `status` 与 `message`。

### 5.2 `Status`

| 状态 | 含义 | 常见原因 |
|---|---|---|
| `Ok` | 成功 | 调用完成 |
| `InvalidArgument` | 参数错误 | 端口为 0、空输出句柄、clientId 为 0 |
| `NotStarted` | 句柄为空或未启动 | 对空句柄调用业务方法 |
| `AlreadyStarted` | 已启动 | 预留状态，当前 SDK 工厂不直接返回 |
| `ConnectFailed` | 连接失败 | UDP/TCP 客户端无法连接服务端 |
| `ConnectionRejected` | 连接被拒绝 | 预留状态；实际拒绝通过拒绝回调和句柄状态暴露 |
| `SendFailed` | 发送失败 | 底层 `send()` 返回 false |
| `InternalError` | 内部错误 | 服务端启动失败等 |

`statusName(Status)` 可把状态转换为稳定英文字符串。

---

## 6. 典型场景与完整示例

所有示例均可在仓库中直接构建：

```text
examples/sdk/sdk_udp_unicast.cpp
examples/sdk/sdk_udp_broadcast.cpp
examples/sdk/sdk_tcp_fanout.cpp
examples/sdk/sdk_tcp_unicast.cpp
examples/sdk/sdk_tcp_limit.cpp
```

示例目标名：

```text
sdk_udp_unicast
sdk_udp_broadcast
sdk_tcp_fanout
sdk_tcp_unicast
sdk_tcp_limit
```

### 6.1 基础用法：UDP 单播

源码：

```cpp
#include <iostream>
#include <string>

#include <QCoreApplication>
#include <QTimer>

#include "SharePanel/SDK/SharePanelSdk.h"

namespace {

std::string textOf(const sc::Bytes& bytes) {
    return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

} // namespace

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    using namespace sc::sdk;

    ServerHandle server;
    auto serverResult = SharePanelSdk::startUdpServer({19001, 8}, &server);
    if (!serverResult.ok()) {
        std::cerr << "start server failed: " << statusName(serverResult.status)
                  << " " << serverResult.message << std::endl;
        return 1;
    }
    std::cout << "server started, port=19001, maxClients="
              << server.maxClientCount() << std::endl;

    UdpClientOptions aliceOptions;
    aliceOptions.clientId = 10;
    aliceOptions.serverPort = 19001;

    UdpClientOptions bobOptions;
    bobOptions.clientId = 11;
    bobOptions.serverPort = 19001;
    bobOptions.messageHandler = [](const sc::Message& message) {
        if (!message.businessPayload.sections.empty()) {
            std::cout << "client 11 received: "
                      << textOf(message.businessPayload.sections.front().value)
                      << std::endl;
        }
    };

    ClientHandle alice;
    ClientHandle bob;
    auto aliceResult = SharePanelSdk::connectUdpClient(aliceOptions, &alice);
    auto bobResult = SharePanelSdk::connectUdpClient(bobOptions, &bob);
    if (!aliceResult.ok() || !bobResult.ok()) {
        std::cerr << "client connect failed" << std::endl;
        return 2;
    }

    QTimer::singleShot(300, [&]() {
        auto payload = SharePanelSdk::makePayload(std::string("hello from alice"));
        auto result = alice.publish(payload,
                                    sc::DeliveryMode::Unicast,
                                    11,
                                    0,
                                    11,
                                    sc::QosLevel::AckNack,
                                    4);
        std::cout << "publish result=" << statusName(result.status) << std::endl;
    });

    QTimer::singleShot(1200, [&]() {
        std::cout << "server clients=" << server.clientCount() << std::endl;
        bob.disconnect();
        alice.disconnect();
        server.stop();
        app.quit();
    });

    return app.exec();
}
```

预期输出：

```text
server started, port=19001, maxClients=35
publish result=Ok
client 11 received: hello from alice
server clients=2
```

效果说明：client 10 向 client 11 发送单播消息，client 11 收到并打印载荷。

### 6.2 进阶用法：UDP 广播与协议编解码

源码：

```cpp
#include <iostream>
#include <string>

#include <QCoreApplication>
#include <QTimer>

#include "SharePanel/Core/BusinessPayloadCodec.h"
#include "SharePanel/SDK/SharePanelSdk.h"

namespace {

std::string textOf(const sc::Bytes& bytes) {
    return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

} // namespace

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    using namespace sc::sdk;

    sc::Message sample;
    sample.header.senderId = 1;
    sample.header.targetId = 0;
    sample.header.delivery = static_cast<std::uint8_t>(sc::DeliveryMode::Broadcast);
    sample.header.seq = 1;
    sample.header.messageId = 100;
    sample.header.timestampUs = 123456;
    sample.destination.destinationId = 0;
    sample.businessPayload = sc::BusinessPayloadCodec::makeSimple(
        SharePanelSdk::makePayload(std::string("encoded message")));

    const auto wire = SharePanelSdk::encodeMessage(sample);
    sc::Message decoded;
    std::string decodeError;
    if (!SharePanelSdk::decodeMessage(wire, &decoded, &decodeError)) {
        std::cerr << "decode failed: " << decodeError << std::endl;
        return 1;
    }
    std::cout << "codec roundtrip sender=" << decoded.header.senderId
              << " body="
              << textOf(decoded.businessPayload.sections.front().value)
              << std::endl;

    ServerHandle server;
    auto serverResult = SharePanelSdk::startUdpServer({19002, 8}, &server);
    if (!serverResult.ok()) {
        std::cerr << "start server failed" << std::endl;
        return 2;
    }

    auto makeClientOptions = [](std::uint32_t id) {
        UdpClientOptions options;
        options.clientId = id;
        options.serverPort = 19002;
        options.messageHandler = [id](const sc::Message& message) {
            if (!message.businessPayload.sections.empty()) {
                std::cout << "client " << id << " broadcast payload="
                          << textOf(message.businessPayload.sections.front().value)
                          << std::endl;
            }
        };
        return options;
    };

    ClientHandle sender;
    ClientHandle receiverA;
    ClientHandle receiverB;
    auto r1 = SharePanelSdk::connectUdpClient(makeClientOptions(20), &sender);
    auto r2 = SharePanelSdk::connectUdpClient(makeClientOptions(21), &receiverA);
    auto r3 = SharePanelSdk::connectUdpClient(makeClientOptions(22), &receiverB);
    if (!r1.ok() || !r2.ok() || !r3.ok()) {
        std::cerr << "client connect failed" << std::endl;
        return 3;
    }

    QTimer::singleShot(300, [&]() {
        auto payload = SharePanelSdk::makePayload(std::string("broadcast hello"));
        auto result = sender.publish(payload,
                                     sc::DeliveryMode::Broadcast,
                                     0,
                                     0,
                                     0,
                                     sc::QosLevel::AckNack,
                                     4);
        std::cout << "broadcast result=" << statusName(result.status) << std::endl;
    });

    QTimer::singleShot(1200, [&]() {
        receiverB.disconnect();
        receiverA.disconnect();
        sender.disconnect();
        server.stop();
        app.quit();
    });

    return app.exec();
}
```

预期输出（客户端打印顺序可能不同）：

```text
codec roundtrip sender=1 body=encoded message
broadcast result=Ok
client 22 broadcast payload=broadcast hello
client 20 broadcast payload=broadcast hello
client 21 broadcast payload=broadcast hello
```

效果说明：演示完整消息编码/解码往返，以及一个客户端广播后多个客户端同时接收。

### 6.3 进阶用法：TCP 服务端全广播

源码：

```cpp
#include <iostream>
#include <string>

#include <QCoreApplication>
#include <QTimer>

#include "SharePanel/SDK/SharePanelSdk.h"

namespace {

std::string textOf(const sc::Bytes& bytes) {
    return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

} // namespace

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    using namespace sc::sdk;

    TcpServerHandle server;
    TcpServerOptions serverOptions;
    serverOptions.port = 19003;
    serverOptions.maxClientCount = 35;
    serverOptions.dataHandler = [&server](std::uint64_t clientId,
                                          const sc::Bytes& payload) {
        std::cout << "server received from client " << clientId << ": "
                  << textOf(payload) << std::endl;
        server.broadcast(payload);
    };

    auto serverResult = SharePanelSdk::startTcpServer(serverOptions, &server);
    if (!serverResult.ok()) {
        std::cerr << "start tcp server failed" << std::endl;
        return 1;
    }
    std::cout << "tcp server started, maxClients="
              << server.stats().maxClientCount << std::endl;

    TcpClientOptions aliceOptions;
    aliceOptions.port = 19003;

    TcpClientOptions bobOptions;
    bobOptions.port = 19003;
    bobOptions.dataHandler = [](std::uint64_t, const sc::Bytes& payload) {
        std::cout << "bob received: " << textOf(payload) << std::endl;
    };

    TcpClientHandle alice;
    TcpClientHandle bob;
    auto r1 = SharePanelSdk::connectTcpClient(aliceOptions, &alice);
    auto r2 = SharePanelSdk::connectTcpClient(bobOptions, &bob);
    if (!r1.ok() || !r2.ok()) {
        std::cerr << "tcp client connect failed" << std::endl;
        return 2;
    }

    QTimer::singleShot(300, [&]() {
        auto payload = SharePanelSdk::makePayload(std::string("hello tcp fanout"));
        auto result = alice.send(payload);
        std::cout << "tcp send result=" << statusName(result.status) << std::endl;
    });

    QTimer::singleShot(1200, [&]() {
        std::cout << "tcp server clients=" << server.stats().clientCount
                  << " rejected=" << server.stats().rejectedConnections
                  << " slowDisconnects="
                  << server.stats().slowClientDisconnects << std::endl;
        bob.close();
        alice.close();
        server.close();
        app.quit();
    });

    return app.exec();
}
```

预期输出：

```text
tcp server started, maxClients=35
tcp send result=Ok
server received from client 1: hello tcp fanout
bob received: hello tcp fanout
tcp server clients=2 rejected=0 slowDisconnects=0
```

效果说明：TCP 服务端收到 client 1 的帧后广播给所有连接，client 2 收到相同载荷。

### 6.3.1 TCP 服务端定向单播

服务端 `TcpDataHandler` 收到的 `clientId` 是该连接在服务端内的唯一编号，可用于定向回包：

```cpp
serverOptions.dataHandler = [&server](std::uint64_t clientId,
                                      const sc::Bytes& payload) {
    auto result = server.sendTo(clientId, payload);
    if (!result.ok()) {
        std::cerr << "sendTo failed: " << result.message << std::endl;
    }
};
```

底层接口为 `TcpServerChannel::sendToClient(quint64 clientId, const QByteArray& bytes)`；SDK 接口为 `TcpServerHandle::sendTo(std::uint64_t clientId, const Bytes& payload)`。目标连接不存在时返回 `Status::InvalidArgument`，不会投递给其他客户端。

可运行示例：

```text
examples/sdk/sdk_tcp_unicast.cpp
sdk_tcp_unicast
```

预期输出只出现来源客户端回包：

```text
server received from client 1: hello tcp unicast
server sendTo result=Ok
alice received: hello tcp unicast
```

### 6.4 进阶用法：TCP 客户端上限与显式拒绝

源码：

```cpp
#include <iostream>

#include <QCoreApplication>
#include <QTimer>

#include "SharePanel/SDK/SharePanelSdk.h"

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    using namespace sc::sdk;

    TcpServerHandle server;
    TcpServerOptions options;
    options.port = 19004;
    options.maxClientCount = 2;
    auto serverResult = SharePanelSdk::startTcpServer(options, &server);
    if (!serverResult.ok()) {
        std::cerr << "start tcp server failed" << std::endl;
        return 1;
    }

    TcpClientOptions clientOptions;
    clientOptions.port = 19004;

    bool rejected = false;
    std::string rejectReason;
    clientOptions.rejectHandler = [&](const std::string& reason) {
        rejected = true;
        rejectReason = reason;
        std::cout << "third client rejected: " << reason << std::endl;
    };

    TcpClientHandle client1;
    TcpClientHandle client2;
    TcpClientHandle client3;
    SharePanelSdk::connectTcpClient(clientOptions, &client1);
    SharePanelSdk::connectTcpClient(clientOptions, &client2);
    SharePanelSdk::connectTcpClient(clientOptions, &client3);

    QTimer::singleShot(800, [&]() {
        const auto stats = server.stats();
        std::cout << "server clients=" << stats.clientCount
                  << " rejectedConnections=" << stats.rejectedConnections
                  << std::endl;
        std::cout << "client3 connectionRejected="
                  << (client3.connectionRejected() ? "true" : "false")
                  << " reason=" << client3.rejectionReason() << std::endl;
        if (!rejected) {
            std::cout << "reject callback not observed yet" << std::endl;
        }
        client3.close();
        client2.close();
        client1.close();
        server.close();
        app.quit();
    });

    return app.exec();
}
```

预期输出：

```text
third client rejected: client_limit_reached
server clients=2 rejectedConnections=1
client3 connectionRejected=true reason=client_limit_reached
```

效果说明：演示 SDK 把服务端最大连接数下调到 2 时，第 3 个客户端收到显式拒绝，已有连接不受影响。

### 6.5 进阶用法：统一日志出口

源码：

```cpp
#include <iostream>

#include <QCoreApplication>
#include <QTimer>

#include "SharePanel/SDK/SharePanelSdk.h"

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    using namespace sc::sdk;

    SharePanelSdk::setLogSink(
        [](LogLevel level, const std::string& component,
           const std::string& message) {
            std::cout << '[' << logLevelName(level) << "][" << component
                      << "] " << message << std::endl;
        });

    TcpServerHandle server;
    TcpServerOptions options;
    options.port = 19005;
    options.maxClientCount = 1;
    auto serverResult = SharePanelSdk::startTcpServer(options, &server);
    if (!serverResult.ok()) {
        return 1;
    }

    TcpClientOptions clientOptions;
    clientOptions.port = 19005;

    TcpClientHandle client1;
    TcpClientHandle client2;
    SharePanelSdk::connectTcpClient(clientOptions, &client1);
    SharePanelSdk::connectTcpClient(clientOptions, &client2);

    QTimer::singleShot(800, [&]() {
        const auto stats = server.stats();
        std::cout << "summary clients=" << stats.clientCount
                  << " rejected=" << stats.rejectedConnections << std::endl;
        client2.close();
        client1.close();
        server.close();
        app.quit();
    });

    return app.exec();
}
```

预期输出：

```text
[ERROR][TcpServer] client_limit_reached
[WARN][TcpClient] connection rejected: client_limit_reached
summary clients=1 rejected=1
```

效果说明：二次集成代码只注册一个 `setLogSink()` 回调，即可收到服务端拒绝错误和客户端拒绝告警。

### 6.6 进阶用法：心跳保活与连接识别

源码：

```cpp
#include <iostream>
#include <string>

#include <QCoreApplication>
#include <QTimer>

#include "SharePanel/SDK/SharePanelSdk.h"

namespace {

std::string textOf(const sc::Bytes& bytes) {
    return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

} // namespace

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    using namespace sc::sdk;

    UdpServerOptions serverOptions;
    serverOptions.port = 19006;
    serverOptions.heartbeatReplyEnabled = true;
    serverOptions.heartbeatReplySuffix = sc::Bytes{'!', '!'};

    ServerHandle server;
    auto serverResult = SharePanelSdk::startUdpServer(serverOptions, &server);
    if (!serverResult.ok()) {
        std::cerr << "start server failed" << std::endl;
        return 1;
    }

    UdpClientOptions options;
    options.clientId = 90;
    options.serverPort = 19006;
    options.heartbeat.enabled = true;
    options.heartbeat.intervalMs = 15000;
    options.heartbeat.timeoutMultiplier = 3;
    options.heartbeat.payload = SharePanelSdk::makePayload(std::string("ping"));
    options.heartbeat.replySuffix = sc::Bytes{'!', '!'};
    options.heartbeatHandler = [](HeartbeatStatus status,
                                  const sc::Bytes& payload,
                                  std::uint64_t rttUs,
                                  std::uint32_t missed) {
        if (status == HeartbeatStatus::Reply) {
            std::cout << "heartbeat reply payload=" << textOf(payload)
                      << " rttUs=" << rttUs << " missed=" << missed << std::endl;
        } else {
            std::cout << "heartbeat timeout missed=" << missed << std::endl;
        }
    };

    ClientHandle client;
    auto clientResult = SharePanelSdk::connectUdpClient(options, &client);
    if (!clientResult.ok()) {
        std::cerr << "client connect failed" << std::endl;
        return 2;
    }

    QTimer manualHeartbeatTimer;
    manualHeartbeatTimer.setTimerType(Qt::PreciseTimer);
    QObject::connect(&manualHeartbeatTimer, &QTimer::timeout,
                     [&]() { client.sendHeartbeatNow(); });
    manualHeartbeatTimer.start(200);

    QTimer::singleShot(1000, [&]() {
        const auto state = client.heartbeatState();
        std::cout << "heartbeat enabled=" << (state.enabled ? "true" : "false")
                  << " alive=" << (state.alive ? "true" : "false")
                  << " missed=" << state.missed << std::endl;
        client.disconnect();
        server.stop();
        app.quit();
    });

    return app.exec();
}
```

预期输出：

```text
heartbeat reply payload=ping rttUs=2096 missed=0
heartbeat reply payload=ping rttUs=2341 missed=0
heartbeat reply payload=ping rttUs=1480 missed=0
heartbeat reply payload=ping rttUs=2696 missed=0
heartbeat enabled=true alive=true missed=0
```

效果说明：自动心跳间隔采用 15 秒默认值；示例为了在 1 秒内展示效果，使用 `sendHeartbeatNow()` 每 200ms 手动触发。服务端在 `ping` 载荷后追加 `!!` 返回；客户端剥离后缀后回调用户原始载荷并刷新连接状态。

### 6.7 进阶用法：载荷数据集编解码器

载荷数据集编解码器用于**业务负荷数据集**，与 UDP/TCP 协议帧无关。SDK 通过 `IBusinessPayloadCodec` 定义接口，通过 `BusinessPayloadCodec` 提供默认 TLV + CRC32C 实现；二次集成可以实现自己的编解码器，把 `BusinessPayload` 编码成任意私有格式。

SDK 命名空间提供以下别名，避免使用者直接依赖底层命名空间：

| SDK 类型 | 底层类型 | 用途 |
|---|---|---|
| `PayloadDataset` | `sc::BusinessPayload` | 载荷数据集：头部 + 多个段 |
| `PayloadDatasetSection` | `sc::PayloadSection` | 单个段：tag、flags、value |
| `PayloadDatasetHeader` | `sc::PayloadHeader` | 数据集头部 |
| `PayloadDatasetCodec` | `sc::IBusinessPayloadCodec` | 使用者实现的编解码接口 |
| `DefaultPayloadDatasetCodec` | `sc::BusinessPayloadCodec` | SDK 默认实现 |
| `PayloadCompression` | `sc::PayloadCompression` | 载荷压缩算法：`None` / `Lz4` / `Zstd` |

接口包含四个方法：

| 方法 | 说明 |
|---|---|
| `encode(payload)` | 把完整 `PayloadDataset` 编码为线路字节 |
| `decode(wirePayload)` | 把线路字节解码为 `PayloadDataset` |
| `encodeSections(payload)` | 只编码段序列，便于自定义头部封装 |
| `decodeSections(sectionsWire)` | 只解码段序列，便于复用默认段格式 |

自定义编解码器通过 options 注入，服务端和客户端必须使用兼容的实现：

```cpp
#include <algorithm>
#include <memory>

#include "SharePanel/SDK/SharePanelSdk.h"

class PrefixPayloadCodec final : public sc::sdk::PayloadDatasetCodec {
public:
    sc::Result<sc::Bytes> encode(
        const sc::sdk::PayloadDataset& payload) const override {
        auto encoded = delegate_.encode(payload);
        if (!encoded.ok()) {
            return {encoded.error, {}};
        }
        sc::Bytes out{'S', 'P', 'C', '1'};
        out.insert(out.end(), encoded.value.begin(), encoded.value.end());
        return {sc::ErrorCode::Ok, std::move(out)};
    }

    sc::Result<sc::sdk::PayloadDataset> decode(
        const sc::Bytes& wirePayload) const override {
        const sc::Bytes magic{'S', 'P', 'C', '1'};
        if (wirePayload.size() < magic.size() ||
            !std::equal(magic.begin(), magic.end(), wirePayload.begin())) {
            return {sc::ErrorCode::InvalidPayload, {}};
        }
        const sc::Bytes inner(wirePayload.begin() + magic.size(),
                              wirePayload.end());
        return delegate_.decode(inner);
    }

    sc::Result<sc::Bytes> encodeSections(
        const sc::sdk::PayloadDataset& payload) const override {
        return delegate_.encodeSections(payload);
    }

    sc::Result<sc::sdk::PayloadDataset> decodeSections(
        const sc::Bytes& sectionsWire) const override {
        return delegate_.decodeSections(sectionsWire);
    }

private:
    sc::sdk::DefaultPayloadDatasetCodec delegate_;
};
```

注入并发送完整数据集：

```cpp
auto codec = std::make_shared<PrefixPayloadCodec>();

sc::sdk::UdpServerOptions serverOptions;
serverOptions.port = 19007;
serverOptions.payloadCodec = codec;
serverOptions.messageHandler = [](const sc::Message& message,
                                  const std::string&,
                                  std::uint16_t) {
    const auto& sections = message.businessPayload.sections;
    const auto body = std::find_if(
        sections.begin(), sections.end(),
        [](const sc::sdk::PayloadDatasetSection& section) {
            return section.header.tag ==
                   static_cast<std::uint16_t>(sc::PayloadSectionTag::Body);
        });
    if (body != sections.end()) {
        std::cout << "body=" << textOf(body->value) << std::endl;
    }
};

sc::sdk::ServerHandle server;
auto serverResult = sc::sdk::SharePanelSdk::startUdpServer(serverOptions,
                                                           &server);

sc::sdk::UdpClientOptions clientOptions;
clientOptions.clientId = 91;
clientOptions.serverPort = serverOptions.port;
clientOptions.payloadCodec = codec;

sc::sdk::ClientHandle client;
auto clientResult = sc::sdk::SharePanelSdk::connectUdpClient(clientOptions,
                                                             &client);

auto dataset = sc::sdk::SharePanelSdk::makePayloadDataset(
    std::string("custom wire format"), sc::PayloadEncoding::Raw);
dataset.header.compression =
    static_cast<std::uint8_t>(sc::sdk::PayloadCompression::Zstd);
client.publish(dataset);
```

要点：

- 未注入 `payloadCodec` 时，SDK 自动使用 `DefaultPayloadDatasetCodec`，行为与之前一致。
- 默认编解码器按 `dataset.header.compression` 支持 `None` / `Lz4` / `Zstd`；自定义编解码器若要复用压缩与 CRC 语义，应调用 `delegate_.encode()` / `delegate_.decode()`，而不是只处理 `encodeSections()` / `decodeSections()`。
- `publish(const Bytes&)` 仍可用，SDK 会把字节包装成 `Body` 段；需要自定义多个段时使用 `publish(const PayloadDataset&)`。
- 使用者实现的 `encode()` / `decode()` 必须互逆，并且能处理 SDK 控制消息产生的 `Body`、`Meta` 段。
- 完整可运行示例见 `examples/sdk/sdk_payload_codec.cpp`。

### 6.8 进阶用法：发送队列

发送队列由 SDK 内部管理重复、延迟和间隔发送。使用者只需把消息和策略交给队列，不需要自己创建定时器、线程或 `sleep()` 循环。

每个 UDP 客户端句柄自带一个运行中的队列实例：

```cpp
ISendQueue* queue = client.sendQueue();
```

`ISendQueue` 是接口，`SendQueue` 是 SDK 提供的默认实现。队列按 FIFO 串行处理任务。

| 类型 | 字段 / 方法 | 说明 |
|---|---|---|
| `SendQueueOptions` | `count` | 发送次数；`0` 表示持续发送直到 `cancel()` 或 `clear()` |
|  | `intervalMs` | 相邻两次发送的间隔 |
|  | `delayMs` | 首帧发送前的延迟 |
| `SendQueueRequest` | `delivery`、`targetId`、`groupId`、`destinationId`、`qos`、`priority` | 与 `publish()` 一致的发送参数 |
| `SendQueueStats` | `enqueued`、`sent`、`failed`、`cancelled`、`pending`、`state` | 队列统计 |
| `ISendQueue` | `enqueue(...)` | 入队，返回任务 ID；`0` 表示失败 |
|  | `cancel(id)` | 取消尚未完成的指定任务 |
|  | `pause()` / `resume()` | 暂停/恢复调度 |
|  | `stop()` / `start()` | 停止/启动调度线程 |
|  | `clear()` | 清空所有未完成任务 |

每 3 秒发送一次，共 100 次：

```cpp
SendQueueOptions options;
options.count = 100;
options.intervalMs = 3000;
options.delayMs = 0;

SendQueueRequest request;
request.delivery = sc::DeliveryMode::Broadcast;
request.qos = sc::QosLevel::AckNack;

const std::uint64_t taskId =
    client.sendQueue()->enqueue(std::string("hello"), options, request);
if (taskId == 0) {
    std::cerr << "enqueue failed" << std::endl;
}
```

`enqueue()` 支持三种载荷重载：`Bytes`、`std::string`、`PayloadDataset`。需要自定义多段数据集时使用 `PayloadDataset` 重载。

行为约定：

1. 队列在 `ClientHandle` 创建后自动启动；使用者可直接 `enqueue()`。
2. 队列消息按业务数据发送，会抑制心跳空闲计时，符合“无业务数据时才心跳”的规则。
3. `disconnect()` 会停止并清空队列，避免断线后继续投递。
4. `pause()` 只暂停调度，不删除任务；`clear()` 才删除任务。
5. 任务完成后自动出队；`stats().pending` 表示尚未完成的任务数。
6. 完整可运行示例见 `examples/sdk/sdk_send_queue.cpp`。

### 6.9 进阶用法：TCP 心跳保活

TCP 通道也提供 SDK 层心跳，不再只限于 UDP。TCP 心跳使用独立控制帧，不会进入业务 `dataHandler`。

| 方向 | 帧格式 |
|---|---|
| 客户端请求 | `SHBQ` + 使用者自定义 payload |
| 服务端回应 | `SHBP` + 原始 payload + 2 字节后缀 |

默认后缀为 `!!`。客户端收到回包后校验并剥离后缀，再通过回调返回原始 payload。

配置项：

- 服务端：`TcpServerOptions::heartbeatReplyEnabled`、`TcpServerOptions::heartbeatReplySuffix`
- 客户端：`TcpClientOptions::heartbeat`、`TcpClientOptions::heartbeatHandler`
- 句柄：
  - `TcpServerHandle::setHeartbeatReplyEnabled()` / `heartbeatReplyEnabled()`
  - `TcpServerHandle::setHeartbeatReplySuffix()` / `heartbeatReplySuffix()`
  - `TcpClientHandle::setHeartbeatOptions()` / `heartbeatOptions()`
  - `TcpClientHandle::setHeartbeatHandler()`
  - `TcpClientHandle::sendHeartbeatNow()`
  - `TcpClientHandle::heartbeatState()`

`HeartbeatOptions`、`HeartbeatHandler`、`HeartbeatState` 与 UDP 共用，默认和最小间隔同样是 15000ms。

```cpp
sc::sdk::TcpServerOptions serverOptions;
serverOptions.port = 19009;
serverOptions.heartbeatReplyEnabled = true;
serverOptions.heartbeatReplySuffix = sc::Bytes{'!', '!'};

sc::sdk::TcpServerHandle server;
auto serverResult = sc::sdk::SharePanelSdk::startTcpServer(serverOptions,
                                                           &server);

sc::sdk::TcpClientOptions clientOptions;
clientOptions.host = "127.0.0.1";
clientOptions.port = serverOptions.port;
clientOptions.heartbeat.enabled = true;
clientOptions.heartbeat.intervalMs = 15000;
clientOptions.heartbeat.payload =
    sc::sdk::SharePanelSdk::makePayload(std::string("tcp-ping"));
clientOptions.heartbeat.replySuffix = sc::Bytes{'!', '!'};
clientOptions.heartbeatHandler =
    [](sc::sdk::HeartbeatStatus status, const sc::Bytes& payload,
       std::uint64_t rttUs, std::uint32_t missed) {
        if (status == sc::sdk::HeartbeatStatus::Reply) {
            // 使用原始 payload 和 rttUs 更新连接状态
        }
    };

sc::sdk::TcpClientHandle client;
auto clientResult = sc::sdk::SharePanelSdk::connectTcpClient(clientOptions,
                                                             &client);
client.sendHeartbeatNow();
```

行为约定：

1. 自动心跳只在业务空闲时触发；业务 `send()` 会刷新空闲计时。
2. 心跳帧由服务端识别并回包，不会触发使用者的 `TcpDataHandler`。
3. `sendHeartbeatNow()` 用于立即探测，适合短时演示或主动检查。
4. 回包后缀不匹配时回调不会触发，心跳状态不会刷新。
5. `TcpClientHandle::close()` 会停止心跳定时器。
6. 完整可运行示例见 `examples/sdk/sdk_tcp_heartbeat.cpp`。

### 6.10 进阶用法：MQTT 客户端与服务端

SDK 现在把 MQTT 作为云通道协议接入UDP/TCP之外的能力，复用现有 `ICloudTransport` + `CloudEnvelope` 设计：

- `MqttCloudTransport` 负责 broker TCP/TLS 连接、MQTT 3.1.1 报文和订阅分发。
- `CloudEnvelope` 负责 SDK 内部消息封装、版本和 CRC 校验。
- `MqttHandle` 负责连接、订阅、发布、回调、统计和生命周期。
- 使用者只面对 `MqttClientHandle` / `MqttServerHandle`，不需要手写 MQTT 报文。

> `MqttClientHandle` 和 `MqttServerHandle` 是同一实现 `MqttHandle` 的别名。MQTT 是 broker 中转的发布/订阅模型，客户端和服务端的主要差异是业务角色和 clientId，控制面能力相同。

配置结构：

| 字段 | 说明 |
|---|---|
| `brokerUri` | broker 地址，默认 `tcp://127.0.0.1:1883` |
| `clientId` | MQTT clientId；为空时由底层使用默认 ID |
| `topic` | 发布主题，同时作为默认订阅主题 |
| `subscribeTopic` | 订阅主题；为空时使用 `topic` |
| `timeoutMs` | 连接超时 |
| `enableTls` | 是否使用 TLS |
| `qos` | 发布 QoS：`0` 或 `1`，默认 `0` |
| `maxInFlight` | QoS1 最大在途 PUBACK 数量，默认 64 |
| `maxQueuedPublishes` | 窗口满时最多排队的消息数，默认 4096 |
| `ackTimeoutMs` | PUBACK 超时和首次重投间隔，默认 1000ms |
| `persistDirectory` | QoS1 outbox 目录；为空时使用 `sharepanel_mqtt_outbox` |

创建 QoS1 服务端订阅端和客户端发布端：

```cpp
using namespace sc::sdk;

MqttServerOptions serverOptions;
serverOptions.brokerUri = "tcp://127.0.0.1:1883";
serverOptions.clientId = "my-server";
serverOptions.topic = "sharepanel/demo";
serverOptions.qos = 1;
serverOptions.maxInFlight = 64;
serverOptions.ackTimeoutMs = 1000;
serverOptions.persistDirectory = "mqtt-outbox-server";

MqttServerHandle server;
auto serverResult = SharePanelSdk::startMqttServer(serverOptions, &server);
server.setDataHandler([](const sc::Bytes& payload) {
    // 收到经 CloudEnvelope 解包后的业务 payload
});

MqttClientOptions clientOptions;
clientOptions.brokerUri = "tcp://127.0.0.1:1883";
clientOptions.clientId = "my-client";
clientOptions.topic = "sharepanel/demo";
clientOptions.qos = 1;
clientOptions.maxInFlight = 64;
clientOptions.maxQueuedPublishes = 4096;
clientOptions.ackTimeoutMs = 1000;
clientOptions.persistDirectory = "mqtt-outbox-client";

MqttClientHandle client;
auto clientResult = SharePanelSdk::connectMqttClient(clientOptions, &client);
auto result = client.publish(std::string("hello mqtt"));
if (result.status == Status::Busy) {
    // in-flight 窗口和背压队列都满，稍后重试
}
```

句柄接口：

- `setDataHandler()`
- `publish(const Bytes&)` / `publish(const std::string&)`
- `stats()`
- `healthy()`
- `close()`
- `raw()`

`MqttStats` 提供 `published`、`publishBytes`、`received`、`receiveBytes`、`decodeFailures`、`accepted`、`acked`、`retransmitted`、`rateLimited`、`persisted`、`queued`、`inFlight`、`healthy` 和 `latencyMs`。

行为约定：

1. 发布统一使用 `topic`，不再把 `envelopeId` 当作 MQTT topic。
2. 订阅默认使用 `subscribeTopic`；为空时使用 `topic`。
3. 收到的 MQTT 帧先经 `CloudEnvelope` 解码，再交给使用者的 `dataHandler`；按 `envelopeId` 去重，避免 QoS1 重投重复回调。
4. QoS0 为 fire-and-forget，写 socket 成功即返回。
5. QoS1 为每个发布分配 packetId，等待 PUBACK；超时后以 DUP 标志重投，退避上限 30 秒。
6. QoS1 消息先写入文件 outbox；收到 PUBACK 后删除。断线重连会自动恢复未确认消息。
7. QoS1 采用 in-flight 窗口 + 有界等待队列背压；两者都满时 `publish()` 返回 `Status::Busy`，底层错误码为 `RateLimited`。
8. `close()` 会断开 MQTT 连接并停止 ACK 重试；磁盘 outbox 保留。

密度测试工具：

```powershell
$env:PATH = "C:\Qt\6.12.0\mingw_64\bin;C:\Qt\Tools\mingw1310_64\bin;$env:PATH"
.\build-mingw\SharePanelLoadProbeMqtt.exe --qos 1 --count 500 --interval-ms 5 --payload-bytes 256 --drain-ms 5000 --max-in-flight 64 --ack-timeout-ms 1000
.\build-mingw\SharePanelLoadProbeMqtt.exe --qos 1 --count 50 --interval-ms 0 --payload-bytes 64 --drain-ms 5000 --max-in-flight 1 --max-queued 2 --ack-timeout-ms 200
```

本机 Mosquitto `127.0.0.1:1883` 上的 QoS1 实测结果：

| 场景 | 数量 | payload | 结果 | ACK | 送达率 | 平均时延 |
|---|---:|---:|---|---:|---:|---:|
| 5ms 间隔，窗口 64 | 500 | 256B | 500/500，0 丢失 | 500 | 100% | 约 1.57ms |
| 突发发送 | 5000 | 256B | 5000/5000，0 丢失 | 5000 | 100% | 约 49ms |
| 背压测试，窗口 1/队列 2 | 50 | 64B | 3 接受、47 拒绝 | 3 | 接受消息 100% | 约 2.15ms |

无 PUBACK 故障注入结果：1 条 QoS1 消息在 2 秒内重投 3 次，outbox 仍保留 1 条记录；重连后可继续重投。

结论：MQTT 接入符合当前设计，走的是既有云传输抽象与信封模型；QoS1 下已具备 ACK、in-flight 窗口、持久化重投和背压，满足必达型设计的基本条件。仍需 QoS2、持久会话和共享订阅时，可继续在当前分层上扩展。

### 6.11 进阶用法：WebSocket 客户端与服务端

WebSocket 通道复用 `CloudEnvelope` 和 `ICloudTransport` 抽象，SDK 提供独立的客户端/服务端句柄。服务端基于 `QWebSocketServer`，因此 CMake 需要链接 `Qt6::WebSockets`。

配置结构：

| 字段 | 说明 |
|---|---|
| `url` | WebSocket 地址，默认 `ws://127.0.0.1:19010` |
| `topic` | 发布主题 |
| `subscribeTopic` | 订阅主题，为空时使用 `topic` |
| `timeoutMs` | 客户端握手超时 |
| `maxClients` | 服务端最大接入终端数，默认 35 |
| `maxFrameBytes` | 单帧最大字节数 |

创建服务端和客户端：

```cpp
using namespace sc::sdk;

WebSocketServerOptions serverOptions;
serverOptions.url = "ws://127.0.0.1:19010";
serverOptions.topic = "sharepanel/demo";
serverOptions.maxClients = 35;

WebSocketServerHandle server;
auto serverResult = SharePanelSdk::startWebSocketServer(serverOptions, &server);
server.setDataHandler([](const sc::Bytes& payload) {
    // 服务端收到的业务 payload
});

WebSocketClientOptions clientOptions;
clientOptions.url = "ws://127.0.0.1:19010";
clientOptions.topic = "sharepanel/demo";
clientOptions.subscribeTopic = "sharepanel/demo";

WebSocketClientHandle client;
auto clientResult = SharePanelSdk::connectWebSocketClient(clientOptions,
                                                           &client);
client.setDataHandler([](const sc::Bytes& payload) {
    // 收到其他终端或自身广播的消息
});
client.publish(std::string("hello websocket"));
```

句柄接口：

- `setDataHandler()`
- `publish(const Bytes&)` / `publish(const std::string&)`
- `stats()`
- `healthy()`
- `clientCount()`，仅服务端有效
- `close()`

行为约定：

1. 客户端发布统一使用 `topic`，不把 `envelopeId` 当作主题。
2. 服务端接收消息后向所有已连接终端广播原始云信封帧。
3. SDK 按 `CloudEnvelope::envelopeId` 去重，服务端和客户端都只回调一次业务层。
4. `stats()` 提供发布、接收、接入终端数、拒绝数、健康状态和时延。
5. 服务端 `maxClients` 控制终端数量，超过时拒绝新连接并计入 `rejected`。

密度测试工具：

```powershell
$env:PATH = "C:\Qt\6.12.0\mingw_64\bin;C:\Qt\Tools\mingw1310_64\bin;$env:PATH"
.\build-mingw\SharePanelLoadProbeWebSocket.exe --clients 35 --count 20 --interval-ms 25 --payload-bytes 256 --drain-ms 5000
```

本机实测：

| 指标 | 结果 |
|---|---:|
| 终端数量 | 35 |
| 每终端发送次数 | 20 |
| 配置间隔 | 25ms |
| 实测平均间隔 | 25ms |
| 总发送 | 700 |
| 服务端接收 | 700 |
| 每终端接收 | 700 |
| 总接收 | 24500 |
| 送达率 | 100% |
| 服务端拒绝连接 | 0 |
| 解码失败 | 0 |

结论：WebSocket 接入符合当前设计，35 个终端数量和 25ms 平均发送间隔均满足；服务端广播模式下总接收量为 `发送量 × 终端数`。测试工具采用绝对 deadline 调度，抵消单轮广播耗时带来的节拍漂移。

### 6.12 分组账号、成员资料与按 GUID 定向发送

分组功能使用 SQLite3 存储管理账号、分组 ID、客户端 GUID 和名称。一个管理账号对应一个分组 ID，ID 必须唯一；创建分组时传入 `groupId = 0` 可自动分配从 1001 开始的最小可用 ID。客户端名称不要求分组内唯一，GUID 才是客户端唯一标识。

首次打开数据库时会自动创建超级管理员 `admin`（初始密码 `admin`）。创建或删除普通管理员账号必须提供该超级管理员凭据；无凭据的旧接口仍可编译，但会返回 `PermissionDenied`。

#### 6.12.1 创建管理账号与分组

```cpp
using namespace sc::sdk;

GroupServerOptions groupOptions;
groupOptions.enabled = true;
groupOptions.databasePath = "sharepanel_groups.sqlite3";

GroupAdminHandle admin;
auto result = SharePanelSdk::openGroupDatabase(groupOptions, &admin);

GroupInfo group;
result = admin.createGroup("admin", "admin", "admin1", "secret",
                           "Demo Group", 0, &group);
// group.groupId 为自动分配的唯一 ID，例如 1001
```

#### 6.12.2 服务端启用分组

UDP/TCP 服务端在 options 中设置 `groupServer`；MQTT/WebSocket 的 server options 同样支持 `groupServer`：

```cpp
TcpServerOptions options;
options.port = 19020;
options.groupServer = groupOptions;

TcpServerHandle server;
SharePanelSdk::startTcpServer(options, &server);
```

#### 6.12.3 客户端鉴权、成员资料与定向发送

客户端在 options 中配置 `groupClient`，连接时自动发送鉴权请求：

```cpp
TcpClientOptions options;
options.port = 19020;
options.groupClient.account = "admin1";
options.groupClient.password = "secret";
options.groupClient.guid = "guid-alice";
options.groupClient.name = "Alice";

options.groupClient.authHandler =
    [](bool ok, std::uint32_t groupId, const std::string& error) {};
options.groupClient.peerListHandler =
    [](const std::vector<GroupPeerInfo>& peers, const std::string&) {};
options.groupClient.messageHandler =
    [](const std::string& senderGuid, const sc::Bytes& payload) {};
```

鉴权成功后：

```cpp
client.requestGroupClients();
client.sendToGroupClient("guid-bob", payload);
```

`ClientHandle`、`TcpClientHandle`、`MqttHandle`、`WebSocketHandle` 都提供以下接口：

- `requestGroupClients()`
- `sendToGroupClient(targetGuid, payload)`
- `groupAuthState()`

服务端只向同一分组内在线客户端分发消息；跨分组目标返回失败，不会投递。

#### 6.12.4 可运行示例

```text
examples/sdk/sdk_group_managed_chat.cpp
sdk_group_managed_chat
```

实测输出示例：

```text
group created: account=admin1 id=1001
bob auth ok=1 group=1001 error=
alice auth ok=1 group=1001 error=
send to bob result=Ok
bob received from guid-alice: hello group
alice peer list size=1
admin listed clients=2 result=Ok
```

---

## 6.13 服务端纯转发文件推送与拉取

文件传输功能复用分组 GUID 定向发送通道，不引入新的存储服务。TCP 上每条文件传输消息都是统一的核心 `Data` 消息：GUID 路由与文件传输控制字段放在 `BusinessPayload.Meta` 段，文件块放在 `BusinessPayload.Body` 段；服务端只读取 Meta 中的 GUID 路由并转发完整消息，不解析文件传输语义；源文件、`.part` 临时文件和最终文件均只出现在通信端本地。

### 6.13.1 消息结构与校验

包含头文件：

```cpp
#include "SharePanel/File/FileBlockCodec.h"
#include "SharePanel/File/FileTransferProtocol.h"
#include "SharePanel/File/FileTransferService.h"
```

文件传输消息由 `FileTransferCodec` 映射到统一 `Message`，不定义独立传输线协议：

1. Meta 段的 `application` 只包含 `app = filetransfer`、`kind = file.message` 与 GUID 路由字段。
2. 协议层对齐 `D:/TraeCode/FileServer` 的本地 v3 协议：`req{op=send/pull/list/delete/rmdir}`、`entry/list_end`、`ready/data/done/ok/error/cancel`，以及 `send-dir/pull-dir/sync` 的 `sync_req/sync_plan/progress`；云端 `fsrelay/1` 的握手与通道控制保留在核心控制面。
3. `FileBlockCodec` 负责文件级元信息、文件列表条目、同步计划条目与数据块结构的序列化：文件头包含标识、版本、操作、协议版本、总长度、总块数、块大小、校验方式、位图、mtime、并行段、整文件 SHA-256、路径与错误；块描述包含索引、偏移、长度与 32 字节校验值。
4. `FileBlockCodec` 的序列化结果写入 Body 段；列表、删除、目录与同步消息携带空块区，只使用文件头、列表/同步条目与位图段。
5. `MessageType` 为 `Req/Ready/Data/Done/Ok/Error/Cancel/ListReq/ListEntry/ListEnd/SyncReq/SyncPlan/Progress/Delete/Rmdir`；`FileOperation` 与 `TransferFlag` 组合表达 send/pull/list/delete/rmdir/send-dir/pull-dir/sync 及 resume/recursive/hash/mtime/dry-run/overwrite/parallel。
6. 数据块默认 64KiB，单块上限 1MiB；按固定 `chunkSize` 切分，最后一块可更短；块边界、顺序与完整性由块描述、头 CRC、位图和逐块校验共同保证。
7. `transferId` 用 32 个十六进制字符表示，贯穿一次会话的所有消息。

### 6.13.2 会话 API

```cpp
namespace sc::filetransfer {

struct FileTransferOptions {
    std::string selfGuid;
    std::filesystem::path incomingDirectory = "sharepanel_incoming";
    std::filesystem::path outgoingRoot = ".";
    std::uint32_t chunkSize = kDefaultChunkBytes;  // 64KiB
    bool overwrite = true;
    bool resume = true;
};

using FileTransferSendHandler =
    std::function<sdk::Result(const std::string& peerGuid, const Bytes& frame)>;
using FileTransferEventHandler =
    std::function<void(const FileTransferEvent& event)>;

class FileTransferService {
public:
    FileTransferService(const FileTransferOptions& options,
                        FileTransferSendHandler sendHandler);

    sdk::Result pushFile(const std::string& targetGuid,
                         const std::filesystem::path& sourcePath,
                         const std::string& remotePath,
                         std::string* transferId = nullptr);
    sdk::Result pullFile(const std::string& ownerGuid,
                         const std::string& remotePath,
                         const std::filesystem::path& destinationPath,
                         std::string* transferId = nullptr);
    sdk::Result cancel(const std::string& transferId,
                       const std::string& reason = {});

    bool handleFrame(const std::string& senderGuid,
                     const Bytes& frame,
                     std::string* error = nullptr);
    void setEventHandler(FileTransferEventHandler handler);
    FileTransferStats stats() const;
    std::size_t activeTransferCount() const;
};

} // namespace sc::filetransfer
```

`sendHandler` 在 TCP 客户端直接绑定到 `TcpClientHandle::send()`：文件传输字段与 GUID 路由已在 `FileTransferCodec::encode()` 生成的统一 `Data` 消息中。`handleFrame()` 绑定到分组客户端的 `GroupClientConfig::dataMessageHandler`，用于接收完整消息线；普通 JSON 业务仍使用 `messageHandler`。两侧必须使用同一个 GUID 身份体系，并等待 `groupAuthState().authenticated == true` 后再发起传输。

### 6.13.3 最小接入代码

```cpp
auto fileService = std::make_shared<sc::filetransfer::FileTransferService>(
    options, [&client](const std::string&, const sc::Bytes& wire) {
        return client.send(wire);
    });

options.groupClient.dataMessageHandler =
    [fileService](const std::string& sender, const sc::Bytes& wire) {
        std::string error;
        fileService->handleFrame(sender, wire, &error);
    };
```

推送文件：

```cpp
std::string id;
auto result = fileService->pushFile("guid-bob", "C:/files/a.bin",
                                    "incoming/a.bin", &id);
```

拉取文件：

```cpp
std::string id;
auto result = fileService->pullFile("guid-alice", "shared/a.bin",
                                    "C:/downloads/a.bin", &id);
```

### 6.13.4 路径与事件约定

1. `remotePath` 只接受安全相对路径；绝对路径、盘符和 `..` 会被拒绝。
2. push 的 `remotePath` 是接收端 `incomingDirectory` 下的目标相对路径。
3. pull 的 `remotePath` 是文件持有端 `outgoingRoot` 下的源相对路径；`destinationPath` 是请求端本地路径。
4. `FileTransferEvent` 覆盖 `Started/Progress/Completed/Failed/Cancelled`，其中包含事务 ID、对端 GUID、方向、进度与错误信息。
5. 校验失败、IO 失败、序号/偏移不连续或收到 `cancel` 时会话立即结束；接收端的 `.part` 文件可在启用 `resume` 时用于续传。

### 6.13.5 可运行示例

```text
examples/sdk/sdk_file_transfer.cpp
sdk_file_transfer
```

示例使用 TCP 服务端 + 分组 GUID 定向通道，Alice 向 Bob 推送一个文件，Bob 再从 Alice 拉取一个文件。实测输出：

```text
push started=Ok id=...
pull started=Ok id=...
file transfer example push=ok pull=ok
server stored files=0
```

---

## 6.14 超级管理员与管理员账号管理

### 6.14.1 引导账号与安全存储

`openGroupDatabase()` 首次打开数据库时自动创建超级管理员：

```text
用户名：admin
初始密码：admin
```

数据库不保存明文密码，只保存 16 字节随机盐、迭代 SHA-256 摘要和迭代次数；校验使用常量时间比较。已存在的超级管理员不会被覆盖，建议部署后立即调用 `changeSuperAdminPassword()` 修改初始密码。

### 6.14.2 管理 API

```cpp
Result authenticateSuperAdmin(const std::string& account,
                              const std::string& password);
Result createGroup(const std::string& superAdminAccount,
                   const std::string& superAdminPassword,
                   const std::string& account,
                   const std::string& password,
                   const std::string& displayName = {},
                   std::uint32_t groupId = 0,
                   GroupInfo* out = nullptr);
Result deleteAdministrator(const std::string& superAdminAccount,
                           const std::string& superAdminPassword,
                           const std::string& account);
Result listAdministrators(const std::string& superAdminAccount,
                          const std::string& superAdminPassword,
                          std::vector<AdministratorInfo>* out);
Result changeSuperAdminPassword(const std::string& account,
                                const std::string& currentPassword,
                                const std::string& newPassword);
```

错误状态：

- `PermissionDenied`：超级管理员凭据错误、账号被禁用或权限不足。
- `AlreadyExists`：管理员账号或分组账号已存在。
- `InvalidArgument`：账号/密码为空、使用保留账号 `admin`、删除超级管理员。
- `DatabaseError`：数据库事务或 SQL 执行失败。

### 6.14.3 示例

```cpp
using namespace sc::sdk;

GroupAdminHandle admin;
auto result = SharePanelSdk::openGroupDatabase(groupOptions, &admin);
assert(result.ok());

result = admin.authenticateSuperAdmin("admin", "admin");
assert(result.ok());

GroupInfo group;
result = admin.createGroup("admin", "admin", "admin1", "secret",
                           "Demo Group", 0, &group);
assert(result.ok());

std::vector<AdministratorInfo> administrators;
result = admin.listAdministrators("admin", "admin", &administrators);
assert(result.ok());

result = admin.deleteAdministrator("admin", "admin", "admin1");
assert(result.ok());

result = admin.changeSuperAdminPassword("admin", "admin", "new-password");
assert(result.ok());
```

### 6.14.4 权限约束

1. 只有超级管理员可以新增或删除普通管理员账号。
2. 超级管理员账号 `admin` 保留，不能作为普通管理员创建，也不能删除。
3. 删除普通管理员会同时删除其分组记录，分组下的在线成员由外键级联清理。
4. `createGroup(...)` 的 `account` / `password` 可传空；此时生成 `grp-<uuid>` 内部标识与随机密码，仅供数据库关联，不用于客户端登录。Web 控制台的分组管理只需填写显示名和可选分组 ID。

---

## 6.15 文件传输测试 Web 控制台

### 6.15.1 启动

目标名与页面文件：

```text
examples/sdk/sdk_file_transfer_web.cpp
examples/sdk/web/file_transfer_console.html
sdk_file_transfer_web
```

构建后运行：

```powershell
$env:PATH = "C:\Qt\6.12.0\mingw_64\bin;C:\Qt\Tools\mingw1310_64\bin;" + $env:PATH
.\build-mingw\examples\sdk\sdk_file_transfer_web.exe
```

默认监听 `0.0.0.0:19080`：本机可打开 `http://127.0.0.1:19080/`，局域网设备使用 `http://<网关局域网IP>:19080/`。启动日志会列出本机和已检测到的局域网访问地址。示例进程同时启动：

- 分组数据库：`sharepanel_web_groups.sqlite3`
- TCP 分组端口：`19030`
- Web 端口：`19080`
- 网关 GUID：`guid-web-console`
- 内置演示对端 GUID：`guid-web-peer`

可通过环境变量修改端口、分组账号、GUID 和目录，常用变量如下：

| 变量 | 默认值 | 说明 |
|---|---|---|
| `SHAREPANEL_WEB_CONFIG` | `<当前目录>/sharepanel_web_config.json` | Web 设置面板持久化的配置文件；文件存在时其值优先于环境变量 |
| `SHAREPANEL_WEB_HOST` | `0.0.0.0` | HTTP 监听地址；设为 `127.0.0.1` 时仅允许本机访问 |
| `SHAREPANEL_WEB_HTTP_PORT` | `19080` | 浏览器访问端口 |
| `SHAREPANEL_WEB_TCP_PORT` | `19030` | 分组 TCP 端口 |
| `SHAREPANEL_WEB_GROUP` | `admin1` | 普通管理员/分组账号 |
| `SHAREPANEL_WEB_GROUP_PASSWORD` | `secret` | 分组密码 |
| `SHAREPANEL_WEB_PEER_ROOT` | `rootfile` | 客户端统一本地文件根目录；启动时若不存在会自动创建。设置后覆盖演示对端 incoming/outgoing，推送写入与拉取读取都基于该目录 |
| `SHAREPANEL_WEB_INCOMING` | `web-incoming` | 网关接收与下载根目录 |

所有启动/服务端配置项通过环境变量或 `SHAREPANEL_WEB_CONFIG` 指向的 JSON 文件维护，包括监听地址、端口、GUID、分组、目录、心跳、帧上限与分片大小。密码只写不回显，启动期参数需重启进程后生效。

> 分组数据面仍以账号密码鉴权为前提，但浏览器到网关的 HTTP 目前没有独立登录页和 TLS。默认监听全网卡是为了局域网访问；公网场景请放在 HTTPS + 认证反向代理、VPN 或安全隧道之后，不要直接把 `19080` 端口映射到公网。

### 6.15.2 页面操作

1. 顶部只显示当前分组客户端数量和在线数量，不展示网关 GUID、账号或目录。
2. 左侧“分组客户端”按在线客户端列出；每个客户端使用统一的本地文件根目录，点击节点即可逐级展开文件树。
3. 在节点树中可新建目录、删除文件或目录，并把浏览器本地文件上传到当前客户端目录。
4. 在客户端目录中选择文件，点击“下载/拉取”把文件取回并在“已接收文件”中下载；点击“推送”可经网关中转推送到“目标客户端”。
5. 对目录可执行“拉取文件夹”或“同步文件夹”，递归复制该目录下所有文件到本地；推送单文件使用文件行的“推送”按钮。
6. “已接收文件”列表提供下载和继续推送；任务抽屉实时显示字节数、百分比、速率、耗时、状态与错误文本。
7. 右上角“设置”打开配置面板，保存后需重启进程；公网部署必须叠加 HTTPS/认证反向代理或 VPN。

### 6.15.3 路径语义

| 字段 | 解析基准 |
|---|---|
| 客户端文件根目录 | `SHAREPANEL_WEB_PEER_ROOT` 指向的统一目录；未配置时仍按 `incomingDirectory`/`outgoingRoot` 分离语义 |
| 推送保存路径 | 目标客户端统一根目录内的相对路径 |
| 拉取源路径 | 目标客户端统一根目录内的相对路径 |
| 网关保存路径 | Web 网关 `incomingDirectory` |

所有路径必须是相对路径，禁止绝对路径、盘符与 `..` 穿越。错误目标或离线目标返回 `PermissionDenied`/HTTP 403；非法路径返回 HTTP 400。

### 6.15.4 HTTP API

| 方法 | 路径 | 说明 |
|---|---|---|
| GET | `/api/config` | 获取当前配置、字段 schema 与敏感字段状态 |
| POST | `/api/config` | 按白名单保存配置到 JSON 文件，密码留空表示不修改 |
| GET | `/api/clients` | 获取分组客户端列表 |
| GET | `/api/peer/tree?guid=&path=&root=` | 异步读取在线客户端 `outgoing`/`incoming` 目录树，返回 `entries[{name,dir,size,mtime}]` |
| POST | `/api/peer/fs/mkdir` | JSON：`guid`、`root`、`path`，在客户端根目录新建目录 |
| POST | `/api/peer/fs/delete` | JSON：`guid`、`root`、`path`，删除客户端文件 |
| POST | `/api/peer/fs/rmdir` | JSON：`guid`、`root`、`path`，递归删除客户端目录 |
| POST | `/api/peer/fs/sync` | JSON：`guid`、`items[{sourcePath,targetPath,action}]`，在客户端根目录执行同步计划（copy/delete/rmdir/skip） |
| POST | `/api/push-local` | JSON：`targetGuid`、`root`、`path`、`remotePath`，从网关目录推送 |
| POST | `/api/pull` | JSON：`targetGuid`、`sourcePath`、`localName` |
| GET | `/api/tasks` | 任务列表与实时进度 |
| GET | `/api/files` | 网关已接收文件列表 |
| GET | `/api/tree?root=&path=` | 网关本地 `incoming`/`outgoing` 目录树 |
| GET | `/api/preview` / `/raw` | 预览或内联读取网关文件 |
| GET | `/api/download?id=` | 按任务下载 |
| GET | `/api/file?name=` | 按网关相对路径下载 |
| POST | `/api/cancel?id=` | 取消任务 |
| GET | `/api/logs` | 增量运行日志 |

### 6.15.5 实测输出

```text
open http://127.0.0.1:19080/
clients=2 online=1: guid-web-peer
peer/tree guid-web-peer root=outgoing entries=1: sample.txt
push=completed 44/44 -> guid-web-peer/received/from-web.bin
pull=completed 44/44 -> downloads/sample.txt
files=1: downloads/sample.txt
```

## 6.16 单播文件传输与 MQTT 分组广播分发

### 6.16.1 能力边界

`FileTransferService` 是单播数据面：`pushFile()` / `pullFile()` 只接受一个具体对端 GUID。空目标、逗号/分号/竖线分隔的多目标、`*`/`#`/`+` 通配符，以及 `all`、`broadcast`、`multicast`、`group` 等伪目标都会返回 `InvalidArgument`。`handleFrame()` 还会校验帧中的 `targetGuid`，没有具体目标的 MQTT 广播帧不会进入单播状态机。

需要把同一文件发给桥接分组内多个客户端时，不要循环调用单播接口，也不要扩展文件服务为多目标；应使用 `MqttFileBroadcast` 通过 MQTT pub/sub 分发。两条路径共用 `FileTransferCodec`、`FileBlockCodec` 和统一 `Data` 消息格式，但控制状态机彼此独立。

### 6.16.2 主题规则

```text
分组前缀：<topicPrefix>/groups/<groupId>/files
订阅过滤：<topicPrefix>/groups/<groupId>/files/#
请求/完成/错误：<topicPrefix>/groups/<groupId>/files/<distributionId>/control
数据块：      <topicPrefix>/groups/<groupId>/files/<distributionId>/data
```

- `distributionId` 是 32 位小写十六进制的事务 ID。
- `control` 承载 `Req/Done/Error/Cancel`，`data` 只承载 `Data`。
- 发布主题不能包含 `+` 或 `#`；订阅过滤由 `MqttCloudTransport::subscribe()` 在缺少 `#` 时自动追加 `/#`。
- 启用分组鉴权时，`MqttOptions::subscribeTopic` 必须保留基础 topic（默认与 `topic` 相同），否则收不到基础 topic 上的鉴权响应；广播层会按实际 topic 自行筛选文件消息。仅无鉴权的文件接收端可订阅 `MqttFileBroadcast::groupTopicPrefix(prefix, groupId)`，由传输层追加 `/#`；也可直接填 `subscriptionTopic(prefix, groupId)`。
- MQTT Broker 只做消息转发，不保存文件；本实现不设置 retained 消息。

### 6.16.3 MQTT 句柄新增入口

```cpp
#include "SharePanel/File/MqttFileBroadcast.h"

// 按指定 topic 发布统一云信封，不再固定使用 MqttOptions::topic。
auto sent = mqtt.publishToTopic(topic, frame);

// 订阅回调收到实际 topic；返回 true 表示该消息已由广播层消费。
mqtt.setTopicDataHandler(
    [&broadcast](const std::string& topic, const sc::Bytes& payload) {
        std::string error;
        return broadcast.handleFrame(topic, payload, &error);
    });
```

`ICloudTransport::publishTo()` 是底层新增入口；MQTT 的 QoS>0 持久化记录也保存实际 topic，重传不会退回默认主题。`LoopbackCloudTransport` 与 `TransportSelector` 同样支持该入口，便于无 Broker 的单测。

### 6.16.4 发送端与接收端

```cpp
sc::filetransfer::MqttFileBroadcastOptions options;
options.selfGuid = "guid-sender";
options.groupId = 42;
options.topicPrefix = "sharepanel/mqtt";
options.chunkSize = 64u * 1024u;

sc::filetransfer::MqttFileBroadcast broadcast(
    options,
    [&mqtt](const std::string& topic, const sc::Bytes& frame) {
        return mqtt.publishToTopic(topic, frame);
    });

std::string distributionId;
auto result = broadcast.broadcastFile(
    "C:/outgoing/report.bin", "shared/report.bin", &distributionId);
```

接收端必须配置分组校验，至少设置 `groupId`、`groupState()` 或 `membershipChecker` 之一：

```cpp
sc::filetransfer::MqttFileBroadcastOptions options;
options.selfGuid = "guid-receiver";
options.groupId = 42;
options.incomingDirectory = "mqtt-incoming";
options.groupState = [&mqtt]() { return mqtt.groupAuthState(); };
options.membershipChecker =
    [&directory](std::uint32_t groupId, const std::string& senderGuid,
                 std::string*) {
        sc::GroupPeerInfo peer;
        std::string error;
        return directory->findPeerByGuid(senderGuid, &peer, &error) &&
               peer.groupId == groupId;
    };

sc::filetransfer::MqttFileBroadcast receiver(
    options,
    [&mqtt](const std::string& topic, const sc::Bytes& frame) {
        return mqtt.publishToTopic(topic, frame);
    });
mqtt.setTopicDataHandler(
    [&receiver](const std::string& topic, const sc::Bytes& payload) {
        std::string error;
        return receiver.handleFrame(topic, payload, &error);
    });
```

接收文件写入 `incomingDirectory/<senderGuid>/<distributionId>/<remotePath>`；`Req` 建立会话，`Data` 按序号/偏移写 `.part`，`Done` 校验整文件 SHA-256 后提交正式文件。`Error`/`Cancel` 与校验失败会发出 `Failed` 或 `Cancelled` 事件并清理会话。自己发布的消息按 `selfGuid` 忽略，跨分组主题直接拒绝。

### 6.16.5 测试覆盖

`file_transfer_tests.cpp` 中的 `testUnicastOnlyConstraints()`、`testMqttTopicAwareTransport()` 与 `testMqttFileBroadcast()` 分别验证单播目标拒绝、按 topic 投递，以及 1500 字节文件经 512 字节分块后的 MQTT 广播落盘、SHA-256 校验、跨分组拒绝和广播帧不进入单播状态机。

## 6.17 跨平台 SDK 与独立进程

### 6.17.1 支持平台与产物

| 平台 | SDK 产物 | 独立进程 |
|---|---|---|
| Windows x86-64 | `SharePanelCore.lib`、`SharePanelNet.lib`、`SharePanelSdk.lib` | `sharepanel-node.exe` |
| Android | `libSharePanelCore.a`、`libSharePanelNet.a`、`libSharePanelSdk.a` | `qt_add_executable()` 生成的 APK |
| Linux x86-64 | `libSharePanelCore.a`、`libSharePanelNet.a`、`libSharePanelSdk.a` | `sharepanel-node` |
| Linux arm64 | 同上，使用 arm64 Qt 工具链 | `sharepanel-node` |

SDK 安装包的 CMake 配置只要求 Qt6 `Core Network WebSockets Sql`；`Widgets` 和 `Test` 只用于本地测试 UI/测试程序。三个静态库统一开启 PIC。Android 与 Linux 使用 `PortableHardwareInfoCollector` 生成默认客户端 ID，Windows 使用 WMI 采集器。

### 6.17.2 独立进程模式

```bash
# 分组服务端：TCP 19020，可选 UDP/WebSocket/MQTT
sharepanel-node --mode server --tcp-port 19020 \
  --db ./sharepanel_groups.sqlite3 \
  --group-account admin1 --group-password secret

# 分组客户端
sharepanel-node --mode client --host 127.0.0.1 --tcp-port 19020 \
  --guid guid-node-client --group-account admin1 --group-password secret

# MQTT 广播发送
sharepanel-node --mode broadcast-send \
  --broker tcp://127.0.0.1:1883 --mqtt-topic sharepanel/mqtt \
  --file ./report.bin --remote-path shared/report.bin \
  --guid guid-node-sender --group-account admin1 --group-password secret

# MQTT 广播接收
sharepanel-node --mode broadcast-receive \
  --broker tcp://127.0.0.1:1883 --mqtt-topic sharepanel/mqtt \
  --incoming-dir ./mqtt-incoming \
  --guid guid-node-receiver --group-account admin1 --group-password secret
```

所有参数都有对应的 `SHAREPANEL_*` 环境变量兜底；运行 `sharepanel-node --help` 查看完整列表。启用分组鉴权时不要改窄 `--mqtt-subscribe-topic`，否则收不到基础 topic 上的鉴权响应。SIGINT/SIGTERM 会触发统一退出。

### 6.17.3 构建示例

```bash
# Windows MinGW
cmake -S . -B build-win -G "MinGW Makefiles" \
  -DCMAKE_PREFIX_PATH=C:/Qt/6.12.0/mingw_64/lib/cmake/Qt6
cmake --build build-win -j

# Linux x86-64
cmake -S . -B build-linux-x64 \
  -DCMAKE_PREFIX_PATH=/opt/Qt/6.12.0/gcc_64/lib/cmake/Qt6
cmake --build build-linux-x64 -j

# Linux arm64 交叉编译
cmake -S . -B build-linux-arm64 \
  -DCMAKE_TOOLCHAIN_FILE=/opt/toolchains/linux-arm64.cmake \
  -DCMAKE_PREFIX_PATH=/opt/Qt/6.12.0/gcc_arm64/lib/cmake/Qt6 \
  -DSHAREPANEL_BUILD_UI=OFF -DSHAREPANEL_BUILD_EXAMPLES=OFF \
  -DSHAREPANEL_BUILD_TOOLS=OFF
cmake --build build-linux-arm64 -j

# Android arm64-v8a
cmake -S . -B build-android-arm64 \
  -DCMAKE_TOOLCHAIN_FILE=$ANDROID_NDK_ROOT/build/cmake/android.toolchain.cmake \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-24 \
  -DQT_ANDROID_ABIS=arm64-v8a \
  -DCMAKE_PREFIX_PATH=$QT_ANDROID_ROOT/lib/cmake/Qt6 \
  -DSHAREPANEL_BUILD_TESTS=OFF -DSHAREPANEL_BUILD_EXAMPLES=OFF \
  -DSHAREPANEL_BUILD_TOOLS=OFF -DSHAREPANEL_BUILD_UI=OFF
cmake --build build-android-arm64 -j
```

### 6.17.4 CMake 开关

| 开关 | 默认值 | 说明 |
|---|---|---|
| `SHAREPANEL_BUILD_STANDALONE` | `ON` | 构建 `sharepanel-node` |
| `SHAREPANEL_BUILD_TESTS` | 桌面 `ON` / Android `OFF` | 构建单元测试 |
| `SHAREPANEL_BUILD_EXAMPLES` | 桌面 `ON` / Android `OFF` | 构建 SDK 示例 |
| `SHAREPANEL_BUILD_TOOLS` | 桌面 `ON` / Android `OFF` | 构建 load probe 工具 |
| `SHAREPANEL_BUILD_UI` | 桌面 `ON` / Android `OFF` | 构建 Qt Widgets 测试 UI |

## 6.18 守护进程的多平台约束

`sharepanel-supervisor` 与 SDK、`sharepanel-node` 使用同一套平台开关和 Qt6 基线，四个平台都必须作为独立交付目标，而不是只提供设计说明。

| 平台 | 守护进程形态 | 自启与常驻方式 | 约束 |
|---|---|---|---|
| Windows x86-64 | `sharepanel-supervisor.exe --daemon` | 任务计划程序 `ONLOGON` 或 Windows Service 包装 | 服务级安装需管理员权限；用户级自启无需管理员 |
| Linux x86-64 | `sharepanel-supervisor --daemon` | systemd user/service unit | 用户级开机前运行需 `loginctl enable-linger` |
| Linux arm64 | 同上，arm64 交叉编译产物 | 同上 | 使用目标板 Qt/NDK 工具链，禁止依赖 x86 二进制 |
| Android | 前台 Service，非传统 native daemon | `RECEIVE_BOOT_COMPLETED` + 常驻通知 | 受 Doze、后台限制和厂商省电策略约束；被守护对象优先使用应用内组件 |

实现约束：

1. 守护进程只依赖 Qt6 Core，复用 `QProcess`、`QLocalServer`、`QTimer`、`QSettings`/JSON 解析；不引入 Widgets/Test 依赖。
2. 平台差异收敛到 `AutostartInstaller`、`ProcessGroupKiller`、`ControlServer` 三个接口；主状态机、重启退避和日志逻辑四平台共用。
3. 控制通道在 Windows 使用 named pipe，在 Linux/Android 使用 Unix domain socket；Android 控制命令来自同一应用上下文或 adb shell，不暴露网络端口。
4. Android 不承诺任意 native 子进程永久存活：前台服务必须持续显示通知，目标进程以应用内服务/组件为主；跨进程拉起需遵守后台启动限制。
5. 四平台的配置文件格式、CLI 命令和状态 JSON 保持一致，部署脚本只切换自启安装方式和可执行文件路径。
6. 各平台均需验证：开机自启、三个目标异常退出后的退避重启、正常退出不重启、`start/stop/restart/status`、日志轮转与空闲资源占用。

---

## 6.19 Native UI 与无界面进程复用文件能力

Qt Native UI（`SharePanelTestUI`）、`sharepanel-node --mode client` 和 Web 控制台共用同一个 `sc::filetransfer::FileTransferService` 与 SDK 分组数据面；文件协议、状态机、校验和本地文件读写只在 SDK 中实现一次。Web 网关通过同一服务把浏览器请求映射到 SDK API，Native UI 与无界面进程不再各自实现文件传输逻辑。

### 6.19.1 sharepanel-node 文件操作 CLI

`--mode client` 下传入 `--file-op` 即进入一次性文件操作模式：等待分组鉴权成功后通过 `GroupClientProfile.dataMessageHandler` 把文件帧交给 `FileTransferService::handleFrame()`，发送端绑定 `TcpClientHandle::send()`；操作完成或失败后打印结果并退出。超时为 30 秒。

| 参数 | 说明 |
|---|---|
| `--file-op` | `push`、`pull`、`list`、`mkdir`、`delete`、`rmdir`、`checksum`、`sync` |
| `--target-guid` | 必填，单个具体对端 GUID，不接受通配符或伪目标 |
| `--file` | push 的本地源文件；pull 的本地目标路径；sync 的源相对路径 |
| `--remote-path` | push 保存路径、pull/list/fs/checksum/sync 的对端相对路径 |
| `--local-name` | pull 时 `--incoming-dir` 下的目标文件名；未指定时取 `remotePath` 文件名 |
| `--root` | list/fs/checksum 的根目录：`outgoing`（默认）或 `incoming` |
| `--sync-action` | `copy`（默认）、`delete`、`rmdir`、`skip` |
| `--incoming-dir` / `--outgoing-dir` | 本地接收/拉取源目录，未指定时使用应用数据目录下 `incoming`/`outgoing` |
| `--chunk-size` | 文件分块大小，默认 64KiB |

命令示例：

```bash
# 推送本地文件到目标 incoming 根目录下的 received/report.bin
sharepanel-node --mode client --tcp-port 19020 \
  --group-account admin1 --group-password secret \
  --guid guid-cli --name "File CLI" \
  --file-op push --target-guid guid-peer \
  --file ./report.bin --remote-path received/report.bin

# 从目标 outgoing 根目录拉取 shared/data.csv，保存到本地 incoming/data.csv
sharepanel-node --mode client --tcp-port 19020 \
  --group-account admin1 --group-password secret \
  --guid guid-cli --file-op pull --target-guid guid-peer \
  --remote-path shared/data.csv --local-name data.csv \
  --incoming-dir ./incoming --outgoing-dir ./outgoing

# 目录浏览、校验与文件系统操作
sharepanel-node --mode client --file-op list --target-guid guid-peer --remote-path shared --root outgoing
sharepanel-node --mode client --file-op checksum --target-guid guid-peer --remote-path shared/data.csv
sharepanel-node --mode client --file-op mkdir --target-guid guid-peer --remote-path created --root incoming
sharepanel-node --mode client --file-op delete --target-guid guid-peer --remote-path created/old.txt
sharepanel-node --mode client --file-op rmdir --target-guid guid-peer --remote-path created/obsolete

# 同步：把目标 outgoing 根目录下的 sync-source.txt 复制到其 incoming 根目录下 synced/target.txt
sharepanel-node --mode client --file-op sync --target-guid guid-peer \
  --file sync-source.txt --remote-path synced/target.txt --sync-action copy
```

`push` 使用目标的 `incomingDirectory` 作为保存根；`pull`、`list`、`checksum` 和 `sync` 使用目标的 `outgoingRoot` 作为源根（显式指定 `--root incoming` 时切换到 `incomingDirectory`）。所有对端路径都必须是安全相对路径。操作成功返回进程退出码 `0`，参数错误、启动失败、传输失败或超时返回非 `0`。

不带 `--file-op` 的 `--mode client` 常驻进程同样把 `dataMessageHandler` 绑定到 `FileTransferService::handleFrame()`，因此可直接作为上述 CLI 的对端接收 push、响应 pull/list/fs/checksum/sync；收到的文件写入其 `--incoming-dir`，拉取和同步源来自其 `--outgoing-dir`。

### 6.19.2 Qt Native UI 文件能力面板

`SharePanelTestUI` 的 “File Capability (Native SDK)” 面板提供 “Init Local/Peer File Services” 和 “Run File Operation” 两个按钮：

1. 初始化按钮在当前进程内创建一对本地 `FileTransferService`，分别代表本机与对端，使用真实 SDK 文件 API；帧经队列转发给对端 `handleFrame()`，事件和转发日志写入右侧日志区。初始化时会为两个根目录各写一个小示例文件，便于直接体验。
2. 操作下拉框覆盖 `push`、`pull`、`list`、`mkdir`、`delete`、`rmdir`、`checksum`、`sync`；`Root` 选择 `outgoing`/`incoming`，`Sync action` 选择 copy/delete/rmdir/skip。
3. `Source`、`Remote path`、`Destination` 分别对应本地源文件、对端相对路径和本地拉取目标；下拉框与执行结果、列目录条目、SHA-256 摘要均输出到同一个日志控件。

该面板不启动 Web 网关，也不需要 HTTP 服务；它直接验证 Native UI 与 SDK 文件能力的复用路径。

### 6.19.3 SDK 示例覆盖

`examples/sdk/sdk_file_transfer.cpp`（目标名 `sdk_file_transfer`）在原有 push/pull 基础上扩展了 `listDirectory(withHash=true)`、`requestChecksum()`、`requestFileSystemAction(Mkdir/Delete/Rmdir)` 和 `syncFiles()`，并在结束时打印请求计数和落盘校验结果：

```text
push started=Ok id=...
pull started=Ok id=...
list result=Ok entries=...
checksum result=Ok sha256=...
fs ack result=Ok message=
sync ack result=Ok message=
file transfer example push=ok pull=ok sync=ok mkdir=ok delete=ok rmdir=ok requests=6/6 all-ok
server stored files=0
```

---

## 6.20 客户端在分组服务器主备切换下的行为

分组服务器（= 中间服务器）以主备形态部署：主实例故障时备实例接管该分组，客户端**不需要知道切换发生过**。

> 完整设计（仲裁模型、VIP、租约、阶段划分）见服务端工程的权威设计文档
> `d:\CodeBudd\SHarePanelServer\docs\INTERMEDIATE_SERVER_DESIGN.md` 第 11 章。
> 本节只规定**客户端侧的契约**。
>
> **状态（2026-12-20）**：分组服务器的主备切换**暂缓实施**，当前部署形态不要求切换。
> 本节中的「快速重连」与「双端口分工」与主备无关，可单独实施。

### 6.20.1 客户端看到的不变项

| 项 | 约定 |
|---|---|
| 接入地址 | 分组服务器的地址**恒定**（跨机部署时是每组一个虚拟地址），切换不改变地址 |
| 分发令牌 | **分组级固定**，主备一致；客户端手上的令牌在接管后依然有效 |
| 会话身份 | 客户端的 GUID 与所属分组不变 |

因此客户端**不需要重新鉴权**就能在切换后恢复工作，也不需要感知「当前连的是主还是备」。

### 6.20.2 已实施：心跳、失败分类与重连

`GroupRecoverySession` 现在能区分两种失联，并把分组服务器的状态暴露给应用。

| 事项 | 实现 |
|---|---|
| 心跳 | `GroupRecoveryOptions::heartbeatIntervalMs`（默认 3000）与 `heartbeatTimeoutMs`（默认 2000）；心跳应答由分组服务器的事件循环处理，**事件循环卡住就不会应答**，客户端因此能判定「卡死」。`heartbeatIntervalMs` 置 0 关闭。同一时刻只有一个心跳在途：上一个心跳得到应答后才发下一个，超时从**发出那一刻**起算，因此心跳间隔短于超时同样能判定卡死 |
| 失败分类 | `GroupServerFailure::Unreachable`＝连不上（没有监听或网络不通）；`GroupServerFailure::Unresponsive`＝连上了但不回应（卡死）。两者的处置不同，所以必须分开 |
| 上报 | 检测到分组服务器不可用时，向**上层服务器**发送 `group.server.report`（含 `guid`、`reason`、`error`、`host`、`port`、`groupId`）。`groupId` 是鉴权时拿到的分组 ID：实例可能已经没了，上层服务器靠它把上报归到正确的分组。`reportUnreachable` 置 false 关闭 |
| 重新鉴权 | 重新向上层服务器鉴权时带上**已知的分发令牌**（`dispatchToken`）：上层服务器用它确认「这是本组的老成员」，分组被标记为不可用时也会把分组服务器地址重新发给它 —— 否则它回不来，也就无法上报「已经恢复」 |
| 退避 | 指数退避：`reconnectBaseDelayMs`（默认 500）× 2ⁿ，封顶 `reconnectMaxDelayMs`（默认 8000），再叠加 `reconnectJitterMs`（默认 300）的随机抖动，避免全体成员同时回来 |
| 连续失败上限 | `maxConsecutiveFailures`（默认 0＝一直重试）；达到上限后停止重连并把状态暴露给应用 |
| 状态暴露 | `GroupRecoverySession::status()` 返回 `GroupConnectionStatus`（状态、失败分类、最后错误、连续失败次数、当前分组服务器地址、上次重连延迟、重连次数）；`setStatusHandler()` 在状态变化时回调 |

```cpp
sdk::GroupRecoveryOptions options;
options.heartbeatIntervalMs = 3000;   // 每 3 秒确认一次分组服务器仍在服务
options.heartbeatTimeoutMs = 2000;    // 2 秒不回应即判定卡死
options.reconnectBaseDelayMs = 500;    // 指数退避的基数
options.reconnectJitterMs = 300;       // 抖动，避免重连风暴

sdk::GroupRecoverySession session(options);
session.setStatusHandler([](const sdk::GroupConnectionStatus& status) {
    if (status.state == sdk::GroupConnectionState::Degraded) {
        std::cerr << "group server unavailable: " << status.error << "\n";
    }
});
session.start();
```

> **平台差异**：被拒绝的连接在 **Windows 上要约 4 秒**才被报告（操作系统的 TCP 重试），而「卡死」由心跳在**毫秒级**发现。心跳正是为了绕开这个差异。

> **上层服务器的对应行为（W3）**：上层服务器收到上报后，把该分组标记为**降级**并停止下发分发信息。此后新来的客户端在 `group.auth.resp` 里**拿不到** `groupServerHost`/`groupServerPort`，状态停在 `Authenticating` 并按退避重试——这是预期行为：与其把成员派到一个已知的坏实例，不如先不派发。分组服务器重新注册（重启）或有人上报 `available` 之后，下发恢复，客户端随即连上。

### 6.20.3 双端口（TCP + UDP）分工

客户端可以同时保持 TCP 与 UDP 两条会话，**按消息类型分工**，而不是把同一份消息在两条通道上各发一遍：

| 通道 | 承载 | 说明 |
|---|---|---|
| TCP | 文件传输、可靠消息、需要回执的操作（push/pull、目录同步） | 分块、校验、断点续传与背压都建立在可靠有序之上 |
| UDP | 状态上报、成员列表刷新、心跳、实时轻量消息 | 轻量低延迟，不要求可靠 |

约束：

- **不做冗余投递**：同一消息只走一条通道，避免去重与跨通道顺序保证；
- **切换只作用在 TCP 上**：TCP 有明确的断连事件，UDP 没有；主故障时两条通道一起断、一起重建，UDP 并不会加速切换；
- 服务端侧的成员视图要能同时容纳同一成员的两条连接（按「成员 + 传输」索引），否则第二条连接会顶掉第一条。

### 6.20.4 可选：到上层服务器的 UDP 控制通道

上层服务器在切换的同一刻向客户端推送「立即重试」的通知，客户端收到后立刻重连，而不是等退避周期。它只是**加速器**：

- 通知丢失时客户端自动退化为原有的重连路径，**功能不降级**；
- 它不承担地址分发职责（地址恒定，客户端本来就不需要新地址）。

### 6.20.5 客户端侧仍待实现的接口

| 接口 | 说明 |
|---|---|
| 可选的 UDP 控制通道 | 新增到上层服务器的常驻 UDP 会话与「切换通知」回调 |
| 双会话生命周期 | TCP 与 UDP 两条会话各自的重连与退避策略；按消息类型选择通道的策略配置 |

> 已完成：心跳、失败分类、上报、指数退避加抖动、状态暴露（见 6.20.2）。

---

## 7. 注意事项

1. **必须有 Qt 事件循环**  
   所有示例都创建 `QCoreApplication` 并调用 `app.exec()`。UDP 接收、TCP readyRead、定时 flush 和拒绝帧处理都依赖 Qt 事件循环。

2. **端口需要唯一**  
   同时运行多个示例或集成多个实例时，必须为每个服务端指定不同端口。

3. **客户端 ID 不能为 0**  
   `0` 保留给服务端。`clientId == 0` 会返回 `InvalidArgument`。

4. **接收作用域**  
   `UdpClientOptions::scopeIds` 为空时，SDK 自动设置为 `{clientId}`。若需要接收额外目标 ID，请显式配置。

5. **回调建议前置**  
   推荐把 `messageHandler`、`rejectHandler`、`dataHandler` 放进 options，在连接完成前设置，避免错过早期消息或拒绝帧。句柄也提供 setter，适合连接后动态替换。

6. **TCP 拒绝是异步事件**  
   `connectTcpClient()` 成功只表示 TCP 三次握手完成。服务端拒绝帧随后到达，应通过回调或 `connectionRejected()` 查询最终状态。

7. **关闭顺序**  
   示例顺序为：客户端 `disconnect()` / `close()` → 服务端 `stop()` / `close()` → `app.quit()`。这样可以避免对象析构与事件循环交叉。

8. **35 客户端上限**  
   UDP 与 TCP 都使用共享常量 `SharePanelSdk::kMaxClientCount = 35`。TCP `maxClientCount` 只能下调，不能上调超过 35。

9. **底层访问**  
   各句柄提供 `raw()` 返回底层对象指针，仅用于进阶扩展。通过 `raw()` 修改状态时，SDK 不负责一致性校验。

10. **长时运行建议**  
   生产环境应持续观察 `metrics().dropped`、`TcpServerStats::slowClientDisconnects` 与 `pendingWriteBytes`；这些指标异常通常意味着客户端处理速度不足或网络背压。

## 6.21 分组角色与转发规则

- 上层服务端维护**按分组**的角色表：`roles(group_id, role_id, name, created_us)`，`role_id` 在分组内唯一；每个新分组自动创建默认角色 `role_id=1, name=default`。
- 客户端账号通过 `client_accounts.role_id` 绑定角色；角色由管理员在创建/管理客户端账号时指定，客户端不能在鉴权请求中自报角色。
- 角色名为“管理端”的角色是单例角色：同一分组最多绑定一个客户端账号；创建第二个时服务端返回错误。该规则按角色名判断，不依赖固定 `role_id`。
- 分组服务器账号使用独立绑定表 `group_servers(group_id, account, guid, enabled, created_us)`；账号密码仍保存在 `client_accounts`，业务角色“管理端 / 终端”保持不变。
- 管理端角色客户端鉴权成功且账号/GUID 命中 `group_servers` 绑定，并在鉴权请求中提供 `clientHost` / `clientPort` / `dispatchToken` 时，上层服务器会把该连接注册为本分组的分组服务器，后续跨组消息由该连接转发。
- 鉴权成功后，服务端在 `group.auth.resp` 中返回 `clientRoleId` 与 `clientRoleName`；客户端 `GroupClientController::state()` 暴露 `roleId` / `roleName`。
- `group.auth.resp`、`group.list.resp` 与中间层 `group.join.resp` / `group.list.resp` 均携带 `primary`、`roleId`、`roleName`。
- 转发规则抽象位于 `SharePanel/Forward/ForwardingRule.h`：
  - `IForwardingRule` 定义规则；
  - 所有规则统一返回 `ForwardingRuleResult`：裁决只取 `Pass` / `Resolve` / `Reject`，分别通过 `pass()` / `resolve()` / `reject()` 构造，不允许各规则自定义返回格式；
  - `ForwardingRuleSet` 是规则链：按注册顺序逐条评估，可通过 `select({0,2})` 等接口启用任意子集（如 1,2 / 1,3 / 2,3）；`Pass` 继续下一条，`Resolve` 产生路由且后执行的覆盖先执行的，`Reject` 立即拒绝整链；
  - `GuidGroupForwardingRule` 是第一个规则对象，复现原有的“按目标 `guid` + 当前 `groupId` 本地投递，找不到则上行”的行为；
  - `GroupForwardingRule` 用于上层服务器按目标 `groupId` 解析组服务器连接。
- exchange selector 在原有 `primary` / `secondary` / `all_online` 之外新增 `role_id:<id>` 与 `role_name:<名称>`；上层服务器校验 selector，中间服务器据此选择本组目标成员。
