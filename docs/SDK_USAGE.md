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
        auto sections = delegate_.encodeSections(payload);
        if (!sections.ok()) {
            return {sections.error, {}};
        }
        sc::Bytes out{'S', 'P', 'C', '1'};
        out.insert(out.end(), sections.value.begin(), sections.value.end());
        return {sc::ErrorCode::Ok, std::move(out)};
    }

    sc::Result<sc::sdk::PayloadDataset> decode(
        const sc::Bytes& wirePayload) const override {
        const sc::Bytes magic{'S', 'P', 'C', '1'};
        if (wirePayload.size() < magic.size() ||
            !std::equal(magic.begin(), magic.end(), wirePayload.begin())) {
            return {sc::ErrorCode::InvalidPayload, {}};
        }
        const sc::Bytes sections(wirePayload.begin() + magic.size(),
                                 wirePayload.end());
        auto decoded = delegate_.decodeSections(sections);
        if (!decoded.ok()) {
            return {decoded.error, {}};
        }
        decoded.value.header.magic = sc::kPayloadMagic;
        decoded.value.header.version = sc::kPayloadVersion;
        return decoded;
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
client.publish(dataset);
```

要点：

- 未注入 `payloadCodec` 时，SDK 自动使用 `DefaultPayloadDatasetCodec`，行为与之前一致。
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
