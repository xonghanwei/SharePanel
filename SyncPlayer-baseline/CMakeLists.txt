cmake_minimum_required(VERSION 3.16)

project(SyncPlayer
    VERSION 0.1.0
    DESCRIPTION "SyncPlayer protocol and synchronization services"
    LANGUAGES CXX)

if(WIN32)
    enable_language(RC)
endif()

# 为 Windows 可执行文件写入文件版本资源，供管理端读取显示。
function(sp_add_windows_version target description)
    if(NOT WIN32)
        return()
    endif()
    set(SP_VERSION_TARGET "${target}")
    set(SP_VERSION_DESCRIPTION "${description}")
    set(version_rc "${CMAKE_CURRENT_BINARY_DIR}/${target}_version.rc")
    configure_file("${PROJECT_SOURCE_DIR}/cmake/Version.rc.in" "${version_rc}" @ONLY)
    target_sources(${target} PRIVATE "${version_rc}")
endfunction()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Linux 下部分静态库会被链接进共享插件（如 sp_lighting_plugin），需统一位置无关代码。
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

option(SP_WITH_QT_TRANSPORT "构建 Qt5 TCP 适配器" ON)
set(SP_QT_PREFIX "" CACHE PATH "Qt5 安装前缀；仅用于构建 Qt 适配器")

# 将主播/分播接入 SharePanel 音视频管理服务器（需同时开启 SuperPlayer 播放引擎）。
option(SP_ENABLE_SHAREPANEL_AV "接入 SharePanel 音视频管理服务器" OFF)
set(SP_SHAREPANEL_CLIENT_DIR "${PROJECT_SOURCE_DIR}/../SHarePanelClient"
    CACHE PATH "SharePanelClient SDK 源码根目录")

if(SP_WITH_QT_TRANSPORT)
    if(SP_QT_PREFIX)
        list(PREPEND CMAKE_PREFIX_PATH "${SP_QT_PREFIX}")
    endif()
    find_package(Qt5 COMPONENTS Core Network QUIET)
endif()

function(sp_apply_warnings target)
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4 /permissive- /utf-8)
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra)
    endif()
endfunction()

add_subdirectory(protocol)
add_subdirectory(sdk)
add_subdirectory(fileserver)
add_subdirectory(model)

# 统一日志与皮肤库（三端共用）；仅在 Qt5 Widgets 可用时构建。
find_package(Qt5 QUIET COMPONENTS Widgets)
if(TARGET Qt5::Widgets)
    add_subdirectory(log)
endif()

add_subdirectory(sharepanel)
add_subdirectory(player)
add_subdirectory(server)
if(TARGET Qt5::Widgets)
    add_subdirectory(manager)
endif()
if(TARGET sp_transport_qt)
    add_subdirectory(fileserver/app)
endif()
