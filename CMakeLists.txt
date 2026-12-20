cmake_minimum_required(VERSION 3.20)

project(SharePanel VERSION 1.3.0 LANGUAGES C CXX)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_AUTOMOC OFF)
set(CMAKE_AUTOUIC OFF)
set(CMAKE_AUTORCC OFF)

find_package(Qt6 REQUIRED COMPONENTS Core Network WebSockets Sql)
if(ANDROID)
    find_package(Qt6 REQUIRED COMPONENTS Gui)
endif()
find_package(Qt6 QUIET COMPONENTS Widgets)
find_package(Qt6 QUIET COMPONENTS Test)

if(ANDROID)
    set(SHAREPANEL_DEFAULT_TESTS OFF)
    set(SHAREPANEL_DEFAULT_EXAMPLES OFF)
    set(SHAREPANEL_DEFAULT_TOOLS OFF)
    set(SHAREPANEL_DEFAULT_UI OFF)
else()
    set(SHAREPANEL_DEFAULT_TESTS ON)
    set(SHAREPANEL_DEFAULT_EXAMPLES ON)
    set(SHAREPANEL_DEFAULT_TOOLS ON)
    set(SHAREPANEL_DEFAULT_UI ON)
endif()

option(SHAREPANEL_BUILD_STANDALONE "Build the sharepanel-node standalone process" ON)
option(SHAREPANEL_BUILD_ADMIN_WEB "Build super admin web console" ON)
option(SHAREPANEL_BUILD_ADMIN_UI "Build super admin desktop UI" ${SHAREPANEL_DEFAULT_UI})
option(SHAREPANEL_BUILD_TESTS "Build SharePanel unit tests" ${SHAREPANEL_DEFAULT_TESTS})
option(SHAREPANEL_BUILD_EXAMPLES "Build SDK examples" ${SHAREPANEL_DEFAULT_EXAMPLES})
option(SHAREPANEL_BUILD_TOOLS "Build load probe tools" ${SHAREPANEL_DEFAULT_TOOLS})
option(SHAREPANEL_BUILD_UI "Build the Qt Widgets test UI" ${SHAREPANEL_DEFAULT_UI})

if(SHAREPANEL_BUILD_TESTS AND NOT Qt6Test_FOUND)
    message(WARNING "Qt6 Test component not found; disabling SharePanel tests")
    set(SHAREPANEL_BUILD_TESTS OFF)
endif()
if(SHAREPANEL_BUILD_UI AND NOT Qt6Widgets_FOUND)
    message(WARNING "Qt6 Widgets component not found; disabling SharePanel test UI")
    set(SHAREPANEL_BUILD_UI OFF)
endif()
if(SHAREPANEL_BUILD_ADMIN_UI AND NOT Qt6Widgets_FOUND)
    message(WARNING "Qt6 Widgets component not found; disabling SharePanel admin UI")
    set(SHAREPANEL_BUILD_ADMIN_UI OFF)
endif()

include(CMakePackageConfigHelpers)

set(SHAREPANEL_PUBLIC_INCLUDE ${CMAKE_CURRENT_SOURCE_DIR}/include)

set(SHAREPANEL_COMPRESSION_SOURCES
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
    set(SHAREPANEL_COMPRESSION_WARNING_OPTION /W0)
else()
    set(SHAREPANEL_COMPRESSION_WARNING_OPTION -w)
endif()
set_source_files_properties(${SHAREPANEL_COMPRESSION_SOURCES}
    PROPERTIES
        COMPILE_OPTIONS "${SHAREPANEL_COMPRESSION_WARNING_OPTION}"
        COMPILE_DEFINITIONS "ZSTD_DISABLE_ASM=1")

add_library(SharePanelCore STATIC
    src/core/Crc32C.cpp
    src/core/ProtocolCodec.cpp
    src/core/BodyGuardValidator.cpp
    src/core/BusinessPayloadCodec.cpp
    src/file/FileBlockCodec.cpp
    src/file/FileTransferProtocol.cpp
    src/core/DestinationFilter.cpp
    src/core/MessageFragmenter.cpp
    src/core/MessageReassembler.cpp
    src/core/MetricsCollector.cpp
    src/core/FlowController.cpp
    src/load/LoadCodec.cpp
    src/load/LoadCodecRegistry.cpp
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
    src/group/GroupDirectory.cpp
    src/group/QSqlGroupDirectory.cpp
    src/group/SqliteGroupDirectory.cpp
    src/group/PostgresSchema.cpp
    src/group/PostgresGroupDirectory.cpp
    src/group/GroupSharedState.cpp
    src/group/GroupAuthExecutor.cpp
    src/group/GroupProtocol.cpp
    src/persistence/OutboxInbox.cpp
    src/identity/Sha256.cpp
    src/identity/ClientId.cpp
    src/identity/WindowsHardwareInfoCollector.cpp
    ${SHAREPANEL_COMPRESSION_SOURCES}
)

target_include_directories(SharePanelCore
    PUBLIC
        $<BUILD_INTERFACE:${SHAREPANEL_PUBLIC_INCLUDE}>
        $<INSTALL_INTERFACE:include>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/core
)

target_include_directories(SharePanelCore SYSTEM PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/lz4
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/zstd/lib
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/zstd/lib/common
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/zstd/lib/compress
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/zstd/lib/decompress
)

target_link_libraries(SharePanelCore
    PUBLIC
        Qt6::Core
        Qt6::Sql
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
    src/file/FileTransferService.cpp
    src/file/MqttFileBroadcast.cpp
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

if(SHAREPANEL_BUILD_UI)
    add_executable(SharePanelTestUI
        ui-test/main.cpp
        ui-test/MainWindow.cpp
    )

    target_link_libraries(SharePanelTestUI
        PRIVATE
            SharePanelSdk
            SharePanelNet
            Qt6::Widgets
    )
endif()

if(SHAREPANEL_BUILD_STANDALONE)
    add_subdirectory(apps/sharepanel-node)
endif()

if(SHAREPANEL_BUILD_ADMIN_WEB)
    add_subdirectory(apps/sharepanel-admin-web)
endif()

if(SHAREPANEL_BUILD_ADMIN_UI)
    add_subdirectory(apps/sharepanel-admin-ui)
endif()

if(SHAREPANEL_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests/test_core)
endif()
if(SHAREPANEL_BUILD_EXAMPLES)
    add_subdirectory(examples/thirdparty)
    add_subdirectory(examples/sdk)
endif()

if(SHAREPANEL_BUILD_TOOLS)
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

add_executable(SharePanelMigrateSqliteToPostgres
    tools/migrate_sqlite_to_postgres/main.cpp
)
target_include_directories(SharePanelMigrateSqliteToPostgres
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/group
)
target_link_libraries(SharePanelMigrateSqliteToPostgres
    PRIVATE
        SharePanelCore
        Qt6::Core
        Qt6::Sql
)
endif()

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
