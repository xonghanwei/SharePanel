cmake_minimum_required(VERSION 3.20)

project(SharePanel VERSION 1.3.0 LANGUAGES CXX)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC OFF)
set(CMAKE_AUTOUIC OFF)
set(CMAKE_AUTORCC OFF)

find_package(Qt6 REQUIRED COMPONENTS Core Network WebSockets Widgets Test)

include(CMakePackageConfigHelpers)

set(SHAREPANEL_PUBLIC_INCLUDE ${CMAKE_CURRENT_SOURCE_DIR}/include)

add_library(SharePanelCore STATIC
    src/core/Crc32C.cpp
    src/core/ProtocolCodec.cpp
    src/core/BodyGuardValidator.cpp
    src/core/BusinessPayloadCodec.cpp
    src/core/DestinationFilter.cpp
    src/core/MessageFragmenter.cpp
    src/core/MessageReassembler.cpp
    src/core/MetricsCollector.cpp
    src/core/FlowController.cpp
    src/load/LoadCodec.cpp
    src/load/LoadSchemaRegistry.cpp
    src/flow/IntervalScheduler.cpp
    src/flow/PriorityProtocol.cpp
    src/flow/PriorityArbiter.cpp
    src/flow/PriorityClient.cpp
    src/forward/MessageForwarder.cpp
    src/core/AckNack.cpp
    src/core/CloudEnvelope.cpp
    src/core/Routing.cpp
    src/core/DataTransform.cpp
    src/persistence/OutboxInbox.cpp
    src/identity/Sha256.cpp
    src/identity/ClientId.cpp
    src/identity/WindowsHardwareInfoCollector.cpp
)

target_include_directories(SharePanelCore
    PUBLIC
        $<BUILD_INTERFACE:${SHAREPANEL_PUBLIC_INCLUDE}>
        $<INSTALL_INTERFACE:include>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/core
)

if(WIN32)
    target_link_libraries(SharePanelCore
        PUBLIC
            wbemuuid
            ole32
            oleaut32
    )
endif()

add_library(SharePanelNet STATIC
    src/net/UdpDataChannel.cpp
    src/net/LocalServer.cpp
    src/net/LocalClient.cpp
    src/net/TcpControlChannel.cpp
    src/net/CloudTransports.cpp
)

target_include_directories(SharePanelNet
    PUBLIC
        $<BUILD_INTERFACE:${SHAREPANEL_PUBLIC_INCLUDE}>
        $<INSTALL_INTERFACE:include>
)

target_link_libraries(SharePanelNet
    PUBLIC
        SharePanelCore
        Qt6::Core
        Qt6::Network
        Qt6::WebSockets
)

add_library(SharePanelSdk STATIC
    src/sdk/SharePanelSdk.cpp
    src/sdk/SendQueue.cpp
)
target_include_directories(SharePanelSdk
    PUBLIC
        $<BUILD_INTERFACE:${SHAREPANEL_PUBLIC_INCLUDE}>
        $<INSTALL_INTERFACE:include>
)
target_link_libraries(SharePanelSdk
    PUBLIC
        SharePanelNet
        SharePanelCore
        Qt6::Core
        Qt6::Network
        Qt6::WebSockets
)

add_executable(SharePanelTestUI
    ui-test/main.cpp
    ui-test/MainWindow.cpp
)

target_link_libraries(SharePanelTestUI
    PRIVATE
        SharePanelNet
        Qt6::Widgets
)

enable_testing()
add_subdirectory(tests/test_core)
add_subdirectory(examples/thirdparty)
add_subdirectory(examples/sdk)

add_executable(SharePanelLoadProbe
    tools/load_probe/main.cpp
)
target_link_libraries(SharePanelLoadProbe
    PRIVATE
        SharePanelNet
        Qt6::Core
        Qt6::Network
)

add_executable(SharePanelLoadProbeMT
    tools/load_probe_mt/main.cpp
)
target_link_libraries(SharePanelLoadProbeMT
    PRIVATE
        SharePanelNet
        Qt6::Core
        Qt6::Network
)

add_executable(SharePanelLoadProbeTcp
    tools/load_probe_tcp/main.cpp
)
target_link_libraries(SharePanelLoadProbeTcp
    PRIVATE
        SharePanelNet
        Qt6::Core
        Qt6::Network
)

add_executable(SharePanelLoadProbeMqtt
    tools/load_probe_mqtt/main.cpp
)
target_link_libraries(SharePanelLoadProbeMqtt
    PRIVATE
        SharePanelSdk
        Qt6::Core
        Qt6::Network
)

add_executable(SharePanelLoadProbeWebSocket
    tools/load_probe_websocket/main.cpp
)
target_link_libraries(SharePanelLoadProbeWebSocket
    PRIVATE
        SharePanelSdk
        Qt6::Core
        Qt6::Network
        Qt6::WebSockets
)

install(TARGETS SharePanelCore SharePanelNet SharePanelSdk
    EXPORT SharePanelTargets
    ARCHIVE DESTINATION lib
    LIBRARY DESTINATION lib
    RUNTIME DESTINATION bin
)

install(DIRECTORY include/ DESTINATION include)

install(EXPORT SharePanelTargets
    FILE SharePanelTargets.cmake
    NAMESPACE SharePanel::
    DESTINATION lib/cmake/SharePanel
)

configure_package_config_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/cmake/SharePanelConfig.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/SharePanelConfig.cmake
    INSTALL_DESTINATION lib/cmake/SharePanel
)

install(FILES ${CMAKE_CURRENT_BINARY_DIR}/SharePanelConfig.cmake
    DESTINATION lib/cmake/SharePanel
)
