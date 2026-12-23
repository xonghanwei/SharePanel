cmake_minimum_required(VERSION 3.20)

project(SharePanelClient VERSION 1.3.0 LANGUAGES C CXX)

# The SharePanel client SDK is a standalone component: it contains the wire
# protocol, the client transports and the client side SDK facade. It never
# links the group database or the server listeners.

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_AUTOMOC OFF)
set(CMAKE_AUTOUIC OFF)
set(CMAKE_AUTORCC OFF)

# Support both Qt 5.15 and Qt 6.x with the same public SDK interface.
if(DEFINED LS_QT_MAJOR)
    set(SHAREPANEL_QT_MAJOR ${LS_QT_MAJOR})
else()
    find_package(QT NAMES Qt6 Qt5 REQUIRED COMPONENTS Core Network WebSockets)
    set(SHAREPANEL_QT_MAJOR ${QT_VERSION_MAJOR})
endif()
find_package(Qt${SHAREPANEL_QT_MAJOR} REQUIRED COMPONENTS Core Network WebSockets)
set(SHAREPANEL_QT_CORE Qt${SHAREPANEL_QT_MAJOR}::Core)
set(SHAREPANEL_QT_NETWORK Qt${SHAREPANEL_QT_MAJOR}::Network)
set(SHAREPANEL_QT_WEBSOCKETS Qt${SHAREPANEL_QT_MAJOR}::WebSockets)

option(SHAREPANEL_CLIENT_BUILD_TESTS "Build the SharePanel client SDK tests" ON)
option(SHAREPANEL_CLIENT_BUILD_EXAMPLES "Build the SharePanel client SDK examples" ON)

include(CMakePackageConfigHelpers)

set(SHAREPANEL_CLIENT_PUBLIC_INCLUDE ${CMAKE_CURRENT_SOURCE_DIR}/include)

set(SHAREPANEL_CLIENT_COMPRESSION_SOURCES
    third_party/lz4/lz4.c
    third_party/zstd/lib/common/debug.c
    third_party/zstd/lib/common/entropy_common.c
    third_party/zstd/lib/common/error_private.c
    third_party/zstd/lib/common/fse_decompress.c
    third_party/zstd/lib/common/pool.c
    third_party/zstd/lib/common/threading.c
    third_party/zstd/lib/common/xxhash.c
    third_party/zstd/lib/common/zstd_common.c
    third_party/zstd/lib/compress/fse_compress.c
    third_party/zstd/lib/compress/hist.c
    third_party/zstd/lib/compress/huf_compress.c
    third_party/zstd/lib/compress/zstd_compress.c
    third_party/zstd/lib/compress/zstd_compress_literals.c
    third_party/zstd/lib/compress/zstd_compress_sequences.c
    third_party/zstd/lib/compress/zstd_compress_superblock.c
    third_party/zstd/lib/compress/zstd_double_fast.c
    third_party/zstd/lib/compress/zstd_fast.c
    third_party/zstd/lib/compress/zstd_lazy.c
    third_party/zstd/lib/compress/zstd_ldm.c
    third_party/zstd/lib/compress/zstd_opt.c
    third_party/zstd/lib/compress/zstd_preSplit.c
    third_party/zstd/lib/decompress/huf_decompress.c
    third_party/zstd/lib/decompress/zstd_ddict.c
    third_party/zstd/lib/decompress/zstd_decompress.c
    third_party/zstd/lib/decompress/zstd_decompress_block.c
)
if(MSVC)
    set(SHAREPANEL_CLIENT_COMPRESSION_WARNING_OPTION /W0)
else()
    set(SHAREPANEL_CLIENT_COMPRESSION_WARNING_OPTION -w)
endif()
set_source_files_properties(${SHAREPANEL_CLIENT_COMPRESSION_SOURCES}
    PROPERTIES
        COMPILE_OPTIONS "${SHAREPANEL_CLIENT_COMPRESSION_WARNING_OPTION}"
        COMPILE_DEFINITIONS "ZSTD_DISABLE_ASM=1")

add_library(SharePanelClientSdk STATIC
    src/codec/ArtNetEventCodec.cpp
    src/codec/AvEventCodec.cpp
    src/core/AckNack.cpp
    src/core/BodyGuardValidator.cpp
    src/core/BusinessPayloadCodec.cpp
    src/core/CloudEnvelope.cpp
    src/core/Crc32C.cpp
    src/core/DataTransform.cpp
    src/core/DestinationFilter.cpp
    src/core/FlowController.cpp
    src/core/MessageFragmenter.cpp
    src/core/MessageReassembler.cpp
    src/core/MetricsCollector.cpp
    src/core/ProtocolCodec.cpp
    src/core/Routing.cpp
    src/file/FileBlockCodec.cpp
    src/file/FileTransferProtocol.cpp
    src/file/FileTransferService.cpp
    src/file/MqttFileBroadcast.cpp
    src/flow/IntervalScheduler.cpp
    src/flow/PriorityArbiter.cpp
    src/flow/PriorityClient.cpp
    src/flow/PriorityProtocol.cpp
    src/group/GroupProtocol.cpp
    src/identity/ClientId.cpp
    src/identity/Sha256.cpp
    src/identity/WindowsHardwareInfoCollector.cpp
    src/load/LoadCodec.cpp
    src/load/LoadCodecRegistry.cpp
    src/load/LoadSchemaRegistry.cpp
    src/net/CloudTransports.cpp
    src/net/LocalClient.cpp
    src/net/TcpControlChannel.cpp
    src/net/UdpDataChannel.cpp
    src/persistence/OutboxInbox.cpp
    src/sdk/SendQueue.cpp
    src/sdk/SharePanelClientSdk.cpp
    ${SHAREPANEL_CLIENT_COMPRESSION_SOURCES}
)

add_library(SharePanel::SharePanelClientSdk ALIAS SharePanelClientSdk)

target_include_directories(SharePanelClientSdk
    PUBLIC
        $<BUILD_INTERFACE:${SHAREPANEL_CLIENT_PUBLIC_INCLUDE}>
        $<INSTALL_INTERFACE:include>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/codec
        ${CMAKE_CURRENT_SOURCE_DIR}/src/core
        ${CMAKE_CURRENT_SOURCE_DIR}/src/identity
        ${CMAKE_CURRENT_SOURCE_DIR}/src/group
        ${CMAKE_CURRENT_SOURCE_DIR}/src/net
        ${CMAKE_CURRENT_SOURCE_DIR}/src/file
)

target_include_directories(SharePanelClientSdk SYSTEM PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/lz4
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/zstd/lib
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/zstd/lib/common
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/zstd/lib/compress
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/zstd/lib/decompress
)

target_link_libraries(SharePanelClientSdk
    PUBLIC
        ${SHAREPANEL_QT_CORE}
        ${SHAREPANEL_QT_NETWORK}
        ${SHAREPANEL_QT_WEBSOCKETS}
)

if(WIN32)
    target_link_libraries(SharePanelClientSdk
        PUBLIC
            wbemuuid
            ole32
            oleaut32
    )
endif()

if(SHAREPANEL_CLIENT_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests/client_tests)
endif()

if(SHAREPANEL_CLIENT_BUILD_EXAMPLES)
    add_subdirectory(examples/client)
endif()

install(TARGETS SharePanelClientSdk
    EXPORT SharePanelClientTargets
    ARCHIVE DESTINATION lib
    LIBRARY DESTINATION lib
    RUNTIME DESTINATION bin
)

install(DIRECTORY include/ DESTINATION include)

install(EXPORT SharePanelClientTargets
    FILE SharePanelClientTargets.cmake
    NAMESPACE SharePanel::
    DESTINATION lib/cmake/SharePanelClient
)

configure_package_config_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/cmake/SharePanelClientConfig.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/SharePanelClientConfig.cmake
    INSTALL_DESTINATION lib/cmake/SharePanelClient
)

install(FILES ${CMAKE_CURRENT_BINARY_DIR}/SharePanelClientConfig.cmake
    DESTINATION lib/cmake/SharePanelClient
)
