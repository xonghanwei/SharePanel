# 播放器适配层：不依赖 Qt，可被 SDK/桌面/Android 共同使用。
add_library(sp_player_adapter STATIC
    src/SuperPlayerAdapter.cpp)

add_library(syncplayer::player_adapter ALIAS sp_player_adapter)

target_include_directories(sp_player_adapter PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include)

target_compile_features(sp_player_adapter PUBLIC cxx_std_17)

target_link_libraries(sp_player_adapter PUBLIC
    syncplayer::sdk_client)

set_target_properties(sp_player_adapter PROPERTIES
    AUTOMOC OFF
    AUTOUIC OFF
    AUTORCC OFF)

sp_apply_warnings(sp_player_adapter)

# ------------------------------------------------------------------------------
# SuperPlayer MediaPlayer 后端（Windows/Linux + Qt5 + FFmpeg）
# 默认关闭；需要真实播放能力时显式开启。
# ------------------------------------------------------------------------------
option(SP_WITH_SUPERPLAYER_ENGINE "构建 SuperPlayer MediaPlayer 后端" OFF)
set(SP_FFMPEG_PREFIX "" CACHE PATH "自编译 FFmpeg 安装前缀（Linux）；空=使用系统 pkg-config")

if(SP_WITH_SUPERPLAYER_ENGINE)
    find_package(Qt5 REQUIRED COMPONENTS Core Gui Network Widgets)

    # X11 合成管理器探测：用于决定窗口是否能用半透明背景。
    if(UNIX AND NOT APPLE AND NOT ANDROID)
        find_package(X11 QUIET)
    endif()

    if(WIN32)
        set(SP_SUPERPLAYER_ROOT "D:/TraeCode/SuperPlayer" CACHE PATH "SuperPlayer 源码根目录")
        set(SP_SUPERPLAYER_FFMPEG_DIR "${SP_SUPERPLAYER_ROOT}/third_party/ffmpeg-9.0.2"
            CACHE PATH "FFmpeg 开发包目录（含 include/ 与 lib/*.dll.a）")

        if(NOT EXISTS "${SP_SUPERPLAYER_FFMPEG_DIR}/include/libavcodec/avcodec.h")
            message(FATAL_ERROR "未找到 FFmpeg 头文件：${SP_SUPERPLAYER_FFMPEG_DIR}/include/libavcodec/avcodec.h")
        endif()

        set(SP_PLAYER_AUDIO_SOURCE media/audiooutput_win.cpp)
        set(SP_FFMPEG_INCLUDE_DIR "${SP_SUPERPLAYER_FFMPEG_DIR}/include")
        set(SP_FFMPEG_LIB_DIR "${SP_SUPERPLAYER_FFMPEG_DIR}/lib")
        set(SP_FFMPEG_LINK
            "${SP_FFMPEG_LIB_DIR}/libavformat.dll.a"
            "${SP_FFMPEG_LIB_DIR}/libavcodec.dll.a"
            "${SP_FFMPEG_LIB_DIR}/libavutil.dll.a"
            "${SP_FFMPEG_LIB_DIR}/libavdevice.dll.a"
            "${SP_FFMPEG_LIB_DIR}/libswscale.dll.a"
            "${SP_FFMPEG_LIB_DIR}/libswresample.dll.a")
        set(SP_PLAYER_PLATFORM_LIBS winmm ole32 ws2_32)
    else()
        # 终端侧自编译 FFmpeg（例如 --enable-rkmpp）通常装在 /usr/local 或自定义前缀：
        # 优先把该前缀加入 pkg-config 搜索路径，避免链接到系统自带的旧版本。
        if(SP_FFMPEG_PREFIX)
            set(ENV{PKG_CONFIG_PATH} "${SP_FFMPEG_PREFIX}/lib/pkgconfig:$ENV{PKG_CONFIG_PATH}")
            link_directories("${SP_FFMPEG_PREFIX}/lib")
        endif()

        find_package(PkgConfig REQUIRED)
        pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET
            libavformat libavcodec libavutil libavdevice libswscale libswresample)
        pkg_check_modules(ALSA REQUIRED IMPORTED_TARGET alsa)

        set(SP_PLAYER_AUDIO_SOURCE media/audiooutput_linux.cpp)
        set(SP_FFMPEG_INCLUDE_DIR "")
        set(SP_FFMPEG_LINK PkgConfig::FFMPEG)
        set(SP_PLAYER_PLATFORM_LIBS PkgConfig::ALSA)
    endif()

    add_library(sp_player_engine STATIC
        src/SuperPlayerEngine.cpp
        src/PlayerRuntime.cpp
        src/LocalMaterialLibrary.cpp
        src/timecode/TimecodeOutputHub.cpp
        src/timecode/SlotTimecodeOutput.cpp
        src/timecode/UdpTimecodeOutput.cpp
        src/timecode/MtcTimecode.cpp
        src/timecode/MtcMidiOutput.cpp
        src/timecode/MidiTimecodeOutput.cpp
        include/syncplayer/player/PlayerRuntime.h
        include/syncplayer/player/timecode/TimecodeOutput.h
        include/syncplayer/player/timecode/SlotTimecodeOutput.h
        include/syncplayer/player/timecode/UdpTimecodeOutput.h
        include/syncplayer/player/timecode/MtcTimecode.h
        include/syncplayer/player/timecode/MtcMidiOutput.h
        include/syncplayer/player/timecode/MidiTimecodeOutput.h
        ui/configeditorwindow.cpp
        ui/configeditorwindow.h
        ui/floatingtoolbar.cpp
        ui/floatingtoolbar.h
        ui/glvideosurface.cpp
        ui/glvideosurface.h
        ui/playbackcontrolbar.cpp
        ui/playbackcontrolbar.h
        ui/overlaystyle.h
        ui/loopmode.h
        ui/playerdatastore.h
        # MediaPlayer 已停用（S6）：文件保留在 media/ 下仅作弃用参考，不再参与构建。
        media/MediaDecodePipeline.cpp
        media/MediaDecodePipeline.h
        media/ffmpegdecoder.cpp
        media/audiooutput.h
        ${SP_PLAYER_AUDIO_SOURCE}
        media/globalclock.cpp
        media/globalclock.h
        media/GlobalClockWallClock.cpp
        media/GlobalClockWallClock.h
        include/syncplayer/player/media/IWallClock.h
        media/PlaybackClock.cpp
        include/syncplayer/player/media/PlaybackClock.h)

    add_library(syncplayer::player_engine ALIAS sp_player_engine)

    target_include_directories(sp_player_engine
        PUBLIC
            ${CMAKE_CURRENT_SOURCE_DIR}/include
            ${CMAKE_CURRENT_SOURCE_DIR}/ui
            # VideoFrame 随帧回调暴露给桌面外壳（PlayerWindow/GLVideoSurface）使用
            ${CMAKE_CURRENT_SOURCE_DIR}/media
        PRIVATE
            ${SP_FFMPEG_INCLUDE_DIR})

    target_compile_features(sp_player_engine PUBLIC cxx_std_17)

    target_link_libraries(sp_player_engine PUBLIC
        sp_player_adapter
        syncplayer::manifest_qt
        syncplayer::sdk_qt
        syncplayer::model_json
        syncplayer::log
        Qt5::Core
        Qt5::Gui
        Qt5::Network
        Qt5::Widgets
        ${SP_FFMPEG_LINK}
        ${SP_PLAYER_PLATFORM_LIBS})

    set_target_properties(sp_player_engine PROPERTIES
        AUTOMOC ON
        AUTOUIC OFF
        AUTORCC OFF)

    if(WIN32)
        file(GLOB SP_PLAYER_FFMPEG_DLLS
            "${SP_SUPERPLAYER_FFMPEG_DIR}/bin/avformat-*.dll"
            "${SP_SUPERPLAYER_FFMPEG_DIR}/bin/avcodec-*.dll"
            "${SP_SUPERPLAYER_FFMPEG_DIR}/bin/avutil-*.dll"
            "${SP_SUPERPLAYER_FFMPEG_DIR}/bin/avdevice-*.dll"
            "${SP_SUPERPLAYER_FFMPEG_DIR}/bin/avfilter-*.dll"
            "${SP_SUPERPLAYER_FFMPEG_DIR}/bin/swscale-*.dll"
            "${SP_SUPERPLAYER_FFMPEG_DIR}/bin/swresample-*.dll")
    endif()

    # 可直接运行的桌面客户端外壳：通用名 + 角色专用 UI 名（便于识别）。
    function(sp_add_desktop_player target)
        add_executable(${target}
            src/main.cpp
            src/PlayerWindow.cpp
            src/PlayerUiCore.cpp
            src/x11compositor.cpp
            src/RoomTabsBar.cpp
            src/RoomDiscoveryWatcher.cpp
            include/syncplayer/player/PlayerWindow.h
            include/syncplayer/player/PlayerUiCore.h
            include/syncplayer/player/RoomTabsBar.h
            include/syncplayer/player/RoomDiscoveryWatcher.h)

        target_link_libraries(${target} PRIVATE
            sp_player_engine
            Qt5::Widgets)

        if(TARGET sp_sharepanel_av)
            target_link_libraries(${target} PRIVATE sp_sharepanel_av)
            target_compile_definitions(${target} PRIVATE SP_ENABLE_SHAREPANEL_AV=1)
        endif()

        if(UNIX AND NOT APPLE AND NOT ANDROID AND X11_FOUND)
            target_include_directories(${target} PRIVATE ${X11_INCLUDE_DIR})
            target_link_libraries(${target} PRIVATE ${X11_LIBRARIES})
            target_compile_definitions(${target} PRIVATE SP_HAVE_X11=1)
        endif()

        if(ARGN)
            target_compile_definitions(${target} PRIVATE ${ARGN})
        endif()

        set_target_properties(${target} PROPERTIES
            AUTOMOC ON
            AUTOUIC OFF
            AUTORCC OFF
            # GUI 程序：Windows 下使用 GUI 子系统，启动时不弹 cmd 控制台窗口
            WIN32_EXECUTABLE TRUE)

        sp_add_windows_version(${target} "SyncPlayer Player")

        if(WIN32)
            add_custom_command(TARGET ${target} POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    ${SP_PLAYER_FFMPEG_DLLS}
                    "$<TARGET_FILE_DIR:${target}>")
        endif()
    endfunction()

    sp_add_desktop_player(sp_client_player)
    sp_add_desktop_player(sp_host_ui SYNC_PLAYER_DEFAULT_ROLE_HOST=1)
    sp_add_desktop_player(sp_replica_ui SYNC_PLAYER_DEFAULT_ROLE_REPLICA=1)

    if(WIN32)
        # 可分发目录：exe + Qt 运行库/平台插件 + MinGW/FFmpeg 运行库。
        # 该 Qt 安装的 windeployqt 会把 release 插件误判为 debug，故显式复制。
        get_target_property(SP_QMAKE_EXECUTABLE Qt5::qmake IMPORTED_LOCATION)
        get_filename_component(SP_QT_BIN_DIR "${SP_QMAKE_EXECUTABLE}" DIRECTORY)
        get_filename_component(SP_QT_PREFIX_DIR "${SP_QT_BIN_DIR}" DIRECTORY)
        set(SP_QT_PLUGIN_DIR "${SP_QT_PREFIX_DIR}/plugins")
        set(SP_DEPLOY_DIR "${CMAKE_BINARY_DIR}/deploy/SyncPlayer")

        set(SP_QT_RUNTIME_DLLS
            "${SP_QT_BIN_DIR}/Qt5Core.dll"
            "${SP_QT_BIN_DIR}/Qt5Gui.dll"
            "${SP_QT_BIN_DIR}/Qt5Network.dll"
            "${SP_QT_BIN_DIR}/Qt5Widgets.dll"
            "${SP_QT_BIN_DIR}/libgcc_s_seh-1.dll"
            "${SP_QT_BIN_DIR}/libstdc++-6.dll"
            "${SP_QT_BIN_DIR}/libwinpthread-1.dll")

        add_custom_target(deploy_player
            COMMAND ${CMAKE_COMMAND} -E make_directory
                "${SP_DEPLOY_DIR}/platforms"
                "${SP_DEPLOY_DIR}/styles"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "$<TARGET_FILE:sp_client_player>"
                "${SP_DEPLOY_DIR}/sp_client_player.exe"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "$<TARGET_FILE:sp_host_ui>"
                "${SP_DEPLOY_DIR}/sp_host_ui.exe"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "$<TARGET_FILE:sp_replica_ui>"
                "${SP_DEPLOY_DIR}/sp_replica_ui.exe"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                ${SP_QT_RUNTIME_DLLS}
                ${SP_PLAYER_FFMPEG_DLLS}
                "${SP_DEPLOY_DIR}"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${SP_QT_PLUGIN_DIR}/platforms/qwindows.dll"
                "${SP_DEPLOY_DIR}/platforms"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${SP_QT_PLUGIN_DIR}/styles/qwindowsvistastyle.dll"
                "${SP_DEPLOY_DIR}/styles"
            DEPENDS sp_client_player sp_host_ui sp_replica_ui
            COMMENT "部署 SyncPlayer 到 ${SP_DEPLOY_DIR}")
    endif()

    if(UNIX)
        # Linux 部署：只拷贝三个可执行文件，Qt 库与平台插件使用目标机系统安装的版本
        # （与编译机的 aarch64 ABI 一致，避免把 x86 插件误拷到 RK3576）。
        set(SP_LINUX_DEPLOY_DIR "${CMAKE_BINARY_DIR}/deploy/SyncPlayer")
        add_custom_target(deploy_player_linux
            COMMAND ${CMAKE_COMMAND} -E make_directory
                "${SP_LINUX_DEPLOY_DIR}"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "$<TARGET_FILE:sp_client_player>"
                "$<TARGET_FILE:sp_host_ui>"
                "$<TARGET_FILE:sp_replica_ui>"
                "${SP_LINUX_DEPLOY_DIR}"
            DEPENDS sp_client_player sp_host_ui sp_replica_ui
            COMMENT "部署 Linux 播放器到 ${SP_LINUX_DEPLOY_DIR}")
    endif()

    # --------------------------------------------------------------------------
    # S3 视频渲染器（第57–59章）：以下均为追加条目，不改动上方既有定义。
    # --------------------------------------------------------------------------
    target_sources(sp_player_engine PRIVATE
        render/FrameDescriptor.h
        render/IVideoRenderer.h
        render/VideoFrameBridge.h
        render/VideoFrameBridge.cpp
        render/OffscreenRenderer.h
        render/OffscreenRenderer.cpp
        render/D3D11Renderer.h
        render/D3D11Renderer.cpp
        render/EglDmabufRenderer.h
        render/EglDmabufRenderer.cpp
        render/RendererFactory.h
        render/RendererFactory.cpp)

    target_include_directories(sp_player_engine PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/render)

    if(WIN32)
        target_link_libraries(sp_player_engine PUBLIC d3d11 dxgi)
    endif()

    # Linux dmabuf → EGLImage 呈现（第56章 §7.1）：EGL/GLESv2 齐备时启用，
    # 缺失时保留 RGA/QImage 离屏路径。
    if(UNIX AND NOT APPLE)
        find_library(SP_EGL_LIBRARY NAMES EGL)
        find_library(SP_GLES2_LIBRARY NAMES GLESv2)
        if(SP_EGL_LIBRARY AND SP_GLES2_LIBRARY)
            target_link_libraries(sp_player_engine PUBLIC
                ${SP_EGL_LIBRARY} ${SP_GLES2_LIBRARY})
            target_compile_definitions(sp_player_engine PRIVATE SP_HAVE_EGL_DMABUF=1)
        endif()
    endif()

    # --------------------------------------------------------------------------
    # S5 播放内核（第50/54章）：以下为追加条目，不改动上方既有定义。
    # --------------------------------------------------------------------------
    target_sources(sp_player_engine PRIVATE
        media/PlayerPlaybackCore.h
        media/PlayerPlaybackCore.cpp)

    # S6：MediaContainer 承接 MediaPlayer 的职责与对外接口（MediaPlayer 保留但弃用）。
    target_sources(sp_player_engine PRIVATE
        media/mediacontainer.h
        media/mediacontainer.cpp)
endif()

# ------------------------------------------------------------------------------
# Qt Multimedia 播放后端（Android 使用 Android MediaPlayer；桌面可联调）
# ------------------------------------------------------------------------------
option(SP_WITH_QT_MULTIMEDIA_PLAYER "构建 Qt Multimedia 播放后端" OFF)

if(SP_WITH_QT_MULTIMEDIA_PLAYER)
    find_package(Qt5 REQUIRED COMPONENTS
        Core Gui Widgets Multimedia MultimediaWidgets)

    add_library(sp_qtmultimedia_player STATIC
        src/QtMultimediaPlayerPort.cpp
        src/QtMultimediaPlayerRuntime.cpp
        src/SyncStateSnapshot.cpp
        src/VideoOutput.cpp
        src/GlVideoWidget.cpp
        src/GlWindowVideoOutput.cpp
        src/NativeSurfacePlayerPort.cpp
        src/FfmpegSoftPlayerPort.cpp
        include/syncplayer/player/QtMultimediaPlayerPort.h
        include/syncplayer/player/QtMultimediaPlayerRuntime.h
        include/syncplayer/player/IVideoOutput.h
        include/syncplayer/player/GlVideoWidget.h
        include/syncplayer/player/GlWindowVideoOutput.h
        include/syncplayer/player/NativeSurfacePlayerPort.h
        include/syncplayer/player/FfmpegSoftPlayerPort.h)

    add_library(syncplayer::qtmultimedia_player ALIAS sp_qtmultimedia_player)

    target_include_directories(sp_qtmultimedia_player
        PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)

    target_compile_features(sp_qtmultimedia_player PUBLIC cxx_std_17)

    option(SP_HAVE_ANDROID_FFMPEG "Android 上启用 FFmpeg 软解回退（需自备 FFmpeg 头/库）" OFF)
    if(SP_HAVE_ANDROID_FFMPEG)
        target_compile_definitions(sp_qtmultimedia_player PUBLIC SP_HAVE_ANDROID_FFMPEG)
    endif()

    if(ANDROID)
        find_package(Qt5 REQUIRED COMPONENTS AndroidExtras)
        set(SP_MEDIA_PLATFORM_LIBS
            Qt5::AndroidExtras
            mediandk android log EGL GLESv2)
    else()
        set(SP_MEDIA_PLATFORM_LIBS "")
    endif()

    target_link_libraries(sp_qtmultimedia_player PUBLIC
        syncplayer::manifest_qt
        syncplayer::sdk_qt
        syncplayer::model_json
        Qt5::Core
        Qt5::Gui
        Qt5::Widgets
        Qt5::Multimedia
        Qt5::MultimediaWidgets
        ${SP_MEDIA_PLATFORM_LIBS})

    set_target_properties(sp_qtmultimedia_player PROPERTIES
        AUTOMOC ON
        AUTOUIC OFF
        AUTORCC OFF)

    if(ANDROID)
        add_library(sp_android_player SHARED
            android/AndroidMain.cpp
            android/AndroidPlayerWindow.cpp
            android/AndroidPlayerWindow.h
            android/RoomSelectionDialog.cpp
            android/RoomSelectionDialog.h)

        target_link_libraries(sp_android_player PRIVATE
            sp_qtmultimedia_player
            Qt5::Widgets
            Qt5::Multimedia)

        set_target_properties(sp_android_player PROPERTIES
            AUTOMOC ON
            AUTOUIC OFF
            AUTORCC OFF)
    endif()
endif()
