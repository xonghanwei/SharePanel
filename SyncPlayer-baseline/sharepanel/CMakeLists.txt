# SharePanel AV management server integration for SyncPlayer host/replica.
# Enabled with -DSP_ENABLE_SHAREPANEL_AV=ON together with
# -DSP_WITH_SUPERPLAYER_ENGINE=ON.

if(NOT SP_ENABLE_SHAREPANEL_AV)
    return()
endif()

if(NOT SP_WITH_SUPERPLAYER_ENGINE)
    message(FATAL_ERROR
        "SP_ENABLE_SHAREPANEL_AV 需要同时开启 SP_WITH_SUPERPLAYER_ENGINE=ON")
endif()

if(NOT TARGET SharePanelClientSdk)
    if(NOT EXISTS "${SP_SHAREPANEL_CLIENT_DIR}/CMakeLists.txt")
        message(FATAL_ERROR
            "未找到 SharePanelClient 源码目录：${SP_SHAREPANEL_CLIENT_DIR}；"
            "请通过 -DSP_SHAREPANEL_CLIENT_DIR=<路径> 指定")
    endif()
    set(SHAREPANEL_CLIENT_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(SHAREPANEL_CLIENT_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(LS_QT_MAJOR 5 CACHE STRING "" FORCE)
    add_subdirectory("${SP_SHAREPANEL_CLIENT_DIR}"
                     "${CMAKE_BINARY_DIR}/sharepanel-client")
endif()

add_library(sp_sharepanel_av STATIC
    src/SharePanelPlayerBridge.cpp
    protocol/control/PlayerCommandCodec.cpp
    protocol/control/PlayerCommandModel.cpp
    protocol/control/PlayerFrameModel.cpp
    protocol/control/PlayerStatusModel.cpp
    protocol/player/FileServerPullClient.cpp
    protocol/player/PlaybackFrameSource.cpp
    include/sp_sharepanel/SharePanelPlayerBridge.h)

add_library(syncplayer::sharepanel_av ALIAS sp_sharepanel_av)

target_include_directories(sp_sharepanel_av PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/protocol)

if(SP_FFMPEG_INCLUDE_DIR)
    target_include_directories(sp_sharepanel_av PRIVATE ${SP_FFMPEG_INCLUDE_DIR})
endif()

target_compile_features(sp_sharepanel_av PUBLIC cxx_std_17)
# 启用 PlaybackFrameSource 的 FFmpeg 视频解码（电视墙真实帧上报）。
target_compile_definitions(sp_sharepanel_av PRIVATE SPGS_HAVE_FFMPEG=1)

target_link_libraries(sp_sharepanel_av PUBLIC
    SharePanelClientSdk
    sp_player_engine
    Qt5::Core
    Qt5::Gui
    Qt5::Network
    Qt5::Widgets)

sp_apply_warnings(sp_sharepanel_av)
