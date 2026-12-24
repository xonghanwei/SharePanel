cmake_minimum_required(VERSION 3.20)

project(SharePanelPlayerGroupServer
    VERSION 0.1.0
    DESCRIPTION "SharePanel player group server / playback management platform"
    LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
include_directories(${CMAKE_CURRENT_SOURCE_DIR}/include)

option(SPGS_WITH_SQLITE "构建 SQLite 房间状态存储" ON)
option(SPGS_WITH_PLAYER_SERVER "构建 Qt6 播放器数据面与独立进程入口" ON)
option(SPGS_WITH_SHAREPANEL_SDK "内嵌 SharePanel 分组服务器 SDK" ON)
option(SPGS_WITH_SHAREPANEL_CLIENT "构建基于 SharePanelClientSdk 的主/分播放器端" ON)
option(SP_ENABLE_DROGON_WEB "Enable optional Drogon upgrade Web stack" OFF)
set(SPGS_CLIENT_SDK_INCLUDE "${PROJECT_SOURCE_DIR}/../SHarePanelClient/include"
    CACHE PATH "SharePanelClientSdk include directory")
set(SPGS_CLIENT_SDK_LIB "${PROJECT_SOURCE_DIR}/../SHarePanelClient/dist/lib/libSharePanelClientSdk.a"
    CACHE FILEPATH "SharePanelClientSdk static library")
option(SPGS_BUILD_TESTS "构建纯 C++ 基线单元测试" ON)

function(spgs_apply_warnings target)
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4 /permissive- /utf-8)
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra)
    endif()
endfunction()

add_subdirectory(core)

if(SPGS_WITH_PLAYER_SERVER)
    find_package(Qt6 REQUIRED COMPONENTS Core Network Gui Widgets WebSockets)
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(SPGS_FFMPEG QUIET IMPORTED_TARGET
            libavformat libavcodec libavutil libswscale)
    endif()

    add_library(spgs_player_transport STATIC
        src/transport/PlayerTcpConnection.cpp
        src/transport/PlayerTcpServer.cpp
        src/transport/PlayerTcpConnection.h
        src/transport/PlayerTcpServer.h)

    target_include_directories(spgs_player_transport PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(spgs_player_transport PUBLIC
        spgs::session_service
        Qt6::Core
        Qt6::Network)
    target_compile_features(spgs_player_transport PUBLIC cxx_std_17)
    set_target_properties(spgs_player_transport PROPERTIES
        AUTOMOC ON
        AUTOUIC OFF
        AUTORCC OFF)
    spgs_apply_warnings(spgs_player_transport)

    add_library(spgs_room_config STATIC
        src/config/RoomManagerConfig.cpp
        src/config/RoomManagerConfig.h)
    target_include_directories(spgs_room_config PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(spgs_room_config PUBLIC Qt6::Core)
    target_compile_features(spgs_room_config PUBLIC cxx_std_17)
    set_target_properties(spgs_room_config PROPERTIES
        AUTOMOC OFF
        AUTOUIC OFF
        AUTORCC OFF)
    spgs_apply_warnings(spgs_room_config)

    set(SPGS_EMBED_SOURCES)
    set(SPGS_EMBED_LIBRARIES)
    if(SPGS_WITH_SHAREPANEL_SDK)
        find_package(SharePanelServer REQUIRED)
        list(APPEND SPGS_EMBED_SOURCES
            src/integration/GroupServerEmbedder.cpp
            src/integration/GroupServerEmbedder.h
            src/control/RoomManager.cpp
            src/control/RoomManager.h
            src/control/RoomManagerRegistry.cpp
            src/control/RoomManagerRegistry.h
            src/control/RoomFileBridge.cpp
            src/control/RoomFileBridge.h
            src/control/LocalReplicaSupervisor.cpp
            src/control/LocalReplicaSupervisor.h
            src/control/MonitorWeb.cpp
            src/control/MonitorWeb.h)
        list(APPEND SPGS_EMBED_LIBRARIES
            SharePanel::SharePanelServerSdk
            SharePanel::GroupServerBase
            Qt6::Sql
            Qt6::WebSockets)

        add_library(spgs_player_control STATIC
            ${SPGS_CLIENT_SDK_INCLUDE}/../src/codec/AvEventCodec.cpp
            src/control/PlayerCommandModel.cpp
            src/control/PlayerCommandCodec.cpp
            src/control/CommandArbiter.cpp
            src/control/PlayerStatusModel.cpp
            src/control/PlayerStatusMonitor.cpp
            src/control/PlayerFrameModel.cpp
            src/control/FrameRelay.cpp
            src/control/RoomMediaLayout.cpp
            src/control/ManagementLog.cpp
            src/control/PlayerCommandModel.h
            src/control/PlayerCommandCodec.h
            src/control/CommandArbiter.h
            src/control/PlayerStatusModel.h
            src/control/PlayerStatusMonitor.h
            src/control/PlayerFrameModel.h
            src/control/FrameRelay.h
            src/control/RoomMediaLayout.h
            src/control/ManagementLog.h)
        target_include_directories(spgs_player_control PUBLIC
            ${CMAKE_CURRENT_SOURCE_DIR}/src
            ${SPGS_CLIENT_SDK_INCLUDE})
        get_target_property(SPGS_SDK_INCLUDES SharePanel::SharePanelServerSdk
            INTERFACE_INCLUDE_DIRECTORIES)
        target_include_directories(spgs_player_control PUBLIC
            ${SPGS_SDK_INCLUDES})
        target_link_libraries(spgs_player_control PUBLIC
            spgs::room_service
            Qt6::Core
            Qt6::Network)
        target_compile_features(spgs_player_control PUBLIC cxx_std_17)
        set_target_properties(spgs_player_control PROPERTIES
            AUTOMOC OFF
            AUTOUIC OFF
            AUTORCC OFF)
        spgs_apply_warnings(spgs_player_control)
        list(APPEND SPGS_EMBED_LIBRARIES spgs_player_control)
    endif()

    if(SPGS_WITH_SHAREPANEL_CLIENT AND SPGS_WITH_SHAREPANEL_SDK)
        if(NOT EXISTS "${SPGS_CLIENT_SDK_INCLUDE}/SharePanel/SDK/GroupRecovery.h")
            message(FATAL_ERROR "SharePanelClientSdk headers not found: ${SPGS_CLIENT_SDK_INCLUDE}")
        endif()
        if(NOT EXISTS "${SPGS_CLIENT_SDK_LIB}")
            message(FATAL_ERROR "SharePanelClientSdk library not found: ${SPGS_CLIENT_SDK_LIB}")
        endif()

        add_library(spgs_player_endpoint STATIC
            src/player/PlayerEndpoint.cpp
            src/player/PlaybackFrameSource.cpp
            src/player/FileServerPullClient.cpp
            src/player/PlayerEndpoint.h
            src/player/PlaybackFrameSource.h
            src/player/FileServerPullClient.h)
        target_include_directories(spgs_player_endpoint BEFORE PUBLIC
            ${SPGS_CLIENT_SDK_INCLUDE})
        target_include_directories(spgs_player_endpoint PUBLIC
            ${CMAKE_CURRENT_SOURCE_DIR}/src)
        target_include_directories(spgs_player_endpoint PRIVATE
            $<TARGET_PROPERTY:Qt6::Core,INTERFACE_INCLUDE_DIRECTORIES>
            $<TARGET_PROPERTY:Qt6::Network,INTERFACE_INCLUDE_DIRECTORIES>
            $<TARGET_PROPERTY:Qt6::Gui,INTERFACE_INCLUDE_DIRECTORIES>)
        # Qt6::Core / Qt6::Network / Qt6::Gui are linked by the final
        # executable after the client SDK archive for MinGW single-pass linking.
        target_link_libraries(spgs_player_endpoint PUBLIC
            spgs_player_control
            spgs::transport_core
            ${SPGS_CLIENT_SDK_LIB})
        if(SPGS_FFMPEG_FOUND)
            target_compile_definitions(spgs_player_endpoint PRIVATE
                SPGS_HAVE_FFMPEG=1)
            target_link_libraries(spgs_player_endpoint PUBLIC
                PkgConfig::SPGS_FFMPEG)
        endif()
        target_compile_features(spgs_player_endpoint PUBLIC cxx_std_17)
        set_target_properties(spgs_player_endpoint PROPERTIES
            AUTOMOC OFF
            AUTOUIC OFF
            AUTORCC OFF)
        spgs_apply_warnings(spgs_player_endpoint)

        if(CMAKE_VERSION VERSION_LESS 3.24 AND NOT MSVC)
            set(SPGS_PLAYER_RESCAN_LIBS
                "-Wl,--start-group" ${SPGS_CLIENT_SDK_LIB}
                Qt6::Core Qt6::Network Qt6::Gui "-Wl,--end-group")
            set(SPGS_SERVER_RESCAN_LIBS
                "-Wl,--start-group" ${SPGS_CLIENT_SDK_LIB}
                Qt6::Core Qt6::Network Qt6::Sql Qt6::WebSockets "-Wl,--end-group")
        else()
            set(SPGS_PLAYER_RESCAN_LIBS
                "$<LINK_GROUP:RESCAN,${SPGS_CLIENT_SDK_LIB},Qt6::Core,Qt6::Network,Qt6::Gui>")
            set(SPGS_SERVER_RESCAN_LIBS
                "$<LINK_GROUP:RESCAN,${SPGS_CLIENT_SDK_LIB},Qt6::Core,Qt6::Network,Qt6::Sql,Qt6::WebSockets>")
        endif()

        add_executable(sharepanel-player
            apps/sharepanel-player/main.cpp)
        target_link_libraries(sharepanel-player PRIVATE
            spgs_player_endpoint
            Qt6::Widgets
            ${SPGS_PLAYER_RESCAN_LIBS})
        spgs_apply_warnings(sharepanel-player)
    endif()

    add_executable(player-management-ui
        apps/player-management-ui/main.cpp
        apps/player-management-ui/management_web_proxy.cpp
        apps/player-management-ui/management_web_proxy.h)
    target_include_directories(player-management-ui PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(player-management-ui PRIVATE
        SharePanel::GroupServerBase
        Qt6::Core Qt6::Gui Qt6::Widgets Qt6::Network Qt6::WebSockets)
    spgs_apply_warnings(player-management-ui)

    add_executable(sharepanel-player-group-server
        apps/player-group-server/main.cpp
        ${SPGS_EMBED_SOURCES})

    target_link_libraries(sharepanel-player-group-server PRIVATE
        spgs::room_service
        spgs::session_service
        spgs::storage_core
        spgs_player_transport
        spgs_room_config
        ${SPGS_EMBED_LIBRARIES}
        ${SPGS_SERVER_RESCAN_LIBS})

    if(SPGS_WITH_SHAREPANEL_SDK)
        target_compile_definitions(sharepanel-player-group-server PRIVATE
            SPGS_WITH_SHAREPANEL_SDK)
        target_include_directories(sharepanel-player-group-server PRIVATE
            ${SPGS_CLIENT_SDK_INCLUDE})
    endif()

    if(TARGET spgs::storage_sqlite)
        target_link_libraries(sharepanel-player-group-server PRIVATE spgs::storage_sqlite)
        target_compile_definitions(sharepanel-player-group-server PRIVATE SPGS_WITH_SQLITE)
    endif()

    set_target_properties(sharepanel-player-group-server PROPERTIES
        AUTOMOC OFF
        AUTOUIC OFF
        AUTORCC OFF)
    if(SP_ENABLE_DROGON_WEB)
        find_package(Drogon CONFIG REQUIRED)
        target_compile_definitions(sharepanel-player-group-server PRIVATE
            SHAREPANEL_ENABLE_DROGON_WEB=1)
        target_link_libraries(sharepanel-player-group-server PRIVATE Drogon::Drogon)
    endif()
    spgs_apply_warnings(sharepanel-player-group-server)
endif()

if(SPGS_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
