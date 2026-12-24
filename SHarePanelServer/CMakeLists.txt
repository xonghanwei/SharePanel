cmake_minimum_required(VERSION 3.20)

project(SharePanelServer VERSION 1.3.0 LANGUAGES C CXX)

# The SharePanel server SDK is a standalone component: it owns the group
# database (SQLite / PostgreSQL), the transport listeners and the group
# administration API.

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_AUTOMOC OFF)
set(CMAKE_AUTOUIC OFF)
set(CMAKE_AUTORCC OFF)

# Keep the public SDK interface unchanged across Qt 5.15 and Qt 6.12.
# Select the Qt major version through CMAKE_PREFIX_PATH (or Qt5_DIR / Qt6_DIR).
find_package(QT NAMES Qt6 Qt5 REQUIRED COMPONENTS Core Network WebSockets Sql)
find_package(Qt${QT_VERSION_MAJOR} REQUIRED COMPONENTS Core Network WebSockets Sql)

option(SHAREPANEL_SERVER_BUILD_TESTS "Build the SharePanel server SDK tests" ON)
option(SHAREPANEL_SERVER_BUILD_EXAMPLES "Build the SharePanel server SDK examples" ON)
option(SHAREPANEL_SERVER_BUILD_APPS "Build the SharePanel server applications" ON)
option(SHAREPANEL_SERVER_BUILD_ADMIN_UI
    "Build the SharePanel admin desktop UI (requires Qt Widgets)" ON)

include(CMakePackageConfigHelpers)

set(SHAREPANEL_SERVER_PUBLIC_INCLUDE ${CMAKE_CURRENT_SOURCE_DIR}/include)

set(SHAREPANEL_SERVER_COMPRESSION_SOURCES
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
    set(SHAREPANEL_SERVER_COMPRESSION_WARNING_OPTION /W0)
else()
    set(SHAREPANEL_SERVER_COMPRESSION_WARNING_OPTION -w)
endif()
set_source_files_properties(${SHAREPANEL_SERVER_COMPRESSION_SOURCES}
    PROPERTIES
        COMPILE_OPTIONS "${SHAREPANEL_SERVER_COMPRESSION_WARNING_OPTION}"
        COMPILE_DEFINITIONS "ZSTD_DISABLE_ASM=1")

add_library(SharePanelServerSdk STATIC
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
    src/flow/IntervalScheduler.cpp
    src/flow/PriorityArbiter.cpp
    src/flow/PriorityClient.cpp
    src/flow/PriorityProtocol.cpp
    src/forward/MessageForwarder.cpp
    src/intermediate/CenterClient.cpp
    src/intermediate/CenterExchangeRouter.cpp
    src/intermediate/ExchangeHandler.cpp
    src/intermediate/ExchangePolicy.cpp
    src/intermediate/ExchangeUplink.cpp
    src/intermediate/IntermediateGroupProtocol.cpp
    src/intermediate/IntermediateServerRuntime.cpp
    src/intermediate/TokenBucket.cpp
    src/group/GroupAuthExecutor.cpp
    src/group/GroupDirectory.cpp
    src/group/GroupProtocol.cpp
    src/group/GroupSharedState.cpp
    src/group/PostgresGroupDirectory.cpp
    src/group/PostgresSchema.cpp
    src/group/QSqlGroupDirectory.cpp
    src/group/SqliteGroupDirectory.cpp
    src/identity/ClientId.cpp
    src/identity/Sha256.cpp
    src/load/LoadCodec.cpp
    src/load/LoadCodecRegistry.cpp
    src/load/LoadSchemaRegistry.cpp
    src/net/CloudTransports.cpp
    src/net/LocalServer.cpp
    src/net/TcpControlChannel.cpp
    src/net/UdpDataChannel.cpp
    src/persistence/OutboxInbox.cpp
    src/runtime/ProcessWatchdog.cpp
    src/sdk/SharePanelServerSdk.cpp
    src/sdk/SharePanelServerIntermediate.cpp
    src/sdk/SharePanelServerTcpServer.cpp
    ${SHAREPANEL_SERVER_COMPRESSION_SOURCES}
)

add_library(SharePanel::SharePanelServerSdk ALIAS SharePanelServerSdk)

# Header-only common base shared by the three group server identities
# (gateway management, group, AV management). Exported alongside the SDK.
add_library(SharePanelGroupServerBase INTERFACE)
add_library(SharePanel::GroupServerBase ALIAS SharePanelGroupServerBase)
set_target_properties(SharePanelGroupServerBase PROPERTIES EXPORT_NAME GroupServerBase)
target_include_directories(SharePanelGroupServerBase INTERFACE
    $<BUILD_INTERFACE:${SHAREPANEL_SERVER_PUBLIC_INCLUDE}>
    $<INSTALL_INTERFACE:include>)
target_link_libraries(SharePanelGroupServerBase INTERFACE
    Qt${QT_VERSION_MAJOR}::Core
    Qt${QT_VERSION_MAJOR}::Network
    Qt${QT_VERSION_MAJOR}::WebSockets)

target_include_directories(SharePanelServerSdk
    PUBLIC
        $<BUILD_INTERFACE:${SHAREPANEL_SERVER_PUBLIC_INCLUDE}>
        $<INSTALL_INTERFACE:include>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/core
        ${CMAKE_CURRENT_SOURCE_DIR}/src/identity
        ${CMAKE_CURRENT_SOURCE_DIR}/src/group
        ${CMAKE_CURRENT_SOURCE_DIR}/src/net
)

target_include_directories(SharePanelServerSdk SYSTEM PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/lz4
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/zstd/lib
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/zstd/lib/common
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/zstd/lib/compress
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/zstd/lib/decompress
)

target_link_libraries(SharePanelServerSdk
    PUBLIC
        Qt${QT_VERSION_MAJOR}::Core
        Qt${QT_VERSION_MAJOR}::Network
        Qt${QT_VERSION_MAJOR}::WebSockets
        Qt${QT_VERSION_MAJOR}::Sql
)

if(WIN32)
    target_sources(SharePanelServerSdk PRIVATE
        src/identity/WindowsHardwareInfoCollector.cpp
    )
    target_link_libraries(SharePanelServerSdk
        PUBLIC
            wbemuuid
            ole32
            oleaut32
    )
endif()

if(SHAREPANEL_SERVER_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests/server_tests)
endif()

if(SHAREPANEL_SERVER_BUILD_EXAMPLES)
    add_subdirectory(examples/server)
endif()

if(SHAREPANEL_SERVER_BUILD_APPS)
    add_subdirectory(apps/sharepanel-node)
    add_subdirectory(apps/sharepanel-intermediate)
    add_subdirectory(apps/sharepanel-admin-web)
    add_subdirectory(apps/sharepanel-admin-ui)
endif()

install(TARGETS SharePanelServerSdk SharePanelGroupServerBase
    EXPORT SharePanelServerTargets
    ARCHIVE DESTINATION lib
    LIBRARY DESTINATION lib
    RUNTIME DESTINATION bin
)

install(DIRECTORY include/ DESTINATION include)

install(EXPORT SharePanelServerTargets
    FILE SharePanelServerTargets.cmake
    NAMESPACE SharePanel::
    DESTINATION lib/cmake/SharePanelServer
)

configure_package_config_file(
    ${CMAKE_CURRENT_SOURCE_DIR}/cmake/SharePanelServerConfig.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/SharePanelServerConfig.cmake
    INSTALL_DESTINATION lib/cmake/SharePanelServer
)

install(FILES ${CMAKE_CURRENT_BINARY_DIR}/SharePanelServerConfig.cmake
    DESTINATION lib/cmake/SharePanelServer
)
