add_library(sp_sdk_client STATIC
    src/PlayerClient.cpp
    src/FeatureGates.cpp
    src/SdkLog.cpp
    src/Sha256.cpp
    src/FileMaterialStore.cpp
    src/FileLightingStore.cpp
    src/RemoteMaterialStore.cpp
    src/PlaybackController.cpp
    src/OutputMirror.cpp
    src/synclock/SyncLockPlaybackSession.cpp
    src/follow/FollowPlaybackSession.cpp)

add_library(syncplayer::sdk_client ALIAS sp_sdk_client)

target_include_directories(sp_sdk_client PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include)

target_compile_features(sp_sdk_client PUBLIC cxx_std_17)

target_link_libraries(sp_sdk_client PUBLIC syncplayer::protocol)

set_target_properties(sp_sdk_client PROPERTIES
    AUTOMOC OFF
    AUTOUIC OFF
    AUTORCC OFF)

sp_apply_warnings(sp_sdk_client)

# artnet_sdk 适配器始终构建；未指定 SDK 时保持不可用（Prepare 会明确失败），
# 指定 SP_ARTNET_SDK_DIR 时链接真实组件库（Windows 导入库 / Linux -l + RPATH）。
add_library(sp_sdk_lighting STATIC
    src/LightingPlayerAdapter.cpp)
add_library(syncplayer::sdk_lighting ALIAS sp_sdk_lighting)

target_include_directories(sp_sdk_lighting PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include)

target_compile_features(sp_sdk_lighting PUBLIC cxx_std_17)
target_link_libraries(sp_sdk_lighting PUBLIC syncplayer::sdk_client)

if(WIN32)
    # 输出镜像监听（OutputMirror.cpp）使用 Winsock。
    target_link_libraries(sp_sdk_client PUBLIC ws2_32)
endif()

# 解析结果供 tests/player 的部署目标复用（每次配置重置）。
set(SP_ARTNET_SDK_INCLUDE_DIR "" CACHE INTERNAL "artnet_sdk 头文件目录" FORCE)
set(SP_ARTNET_SDK_LIBRARY "" CACHE INTERNAL "artnet_sdk 链接库" FORCE)
set(SP_ARTNET_SDK_RUNTIME_FILE "" CACHE INTERNAL "artnet_sdk 运行库" FORCE)

if(SP_ARTNET_SDK_DIR)
    # 兼容两种布局：分发目录（include/ + lib/）与组件源码树（sdk/include/ + build*/bin/）。
    foreach(candidate
            "${SP_ARTNET_SDK_DIR}/include/ArtNetSdk.h"
            "${SP_ARTNET_SDK_DIR}/sdk/include/ArtNetSdk.h")
        if(EXISTS "${candidate}")
            get_filename_component(SP_ARTNET_SDK_INCLUDE_DIR "${candidate}" DIRECTORY)
            set(SP_ARTNET_SDK_INCLUDE_DIR "${SP_ARTNET_SDK_INCLUDE_DIR}"
                CACHE INTERNAL "artnet_sdk 头文件目录" FORCE)
            break()
        endif()
    endforeach()
    if(NOT SP_ARTNET_SDK_INCLUDE_DIR)
        message(FATAL_ERROR
            "SP_ARTNET_SDK_DIR=${SP_ARTNET_SDK_DIR} 中未找到 ArtNetSdk.h"
            "（期望 include/ 或 sdk/include/）")
    endif()

    if(WIN32)
        set(SP_ARTNET_LIB_CANDIDATES
            "${SP_ARTNET_SDK_DIR}/lib/libartnet_sdk.dll.a"
            "${SP_ARTNET_SDK_DIR}/bin/libartnet_sdk.dll.a"
            "${SP_ARTNET_SDK_DIR}/build/bin/libartnet_sdk.dll.a"
            "${SP_ARTNET_SDK_DIR}/lib/artnet_sdk.lib"
            "${SP_ARTNET_SDK_DIR}/artnet_sdk.lib")
        set(SP_ARTNET_RUNTIME_CANDIDATES
            "${SP_ARTNET_SDK_DIR}/artnet_sdk.dll"
            "${SP_ARTNET_SDK_DIR}/bin/artnet_sdk.dll"
            "${SP_ARTNET_SDK_DIR}/lib/artnet_sdk.dll"
            "${SP_ARTNET_SDK_DIR}/build/bin/artnet_sdk.dll")
    else()
        set(SP_ARTNET_LIB_CANDIDATES
            "${SP_ARTNET_SDK_DIR}/lib/libartnet_sdk.so"
            "${SP_ARTNET_SDK_DIR}/bin/libartnet_sdk.so"
            "${SP_ARTNET_SDK_DIR}/build-linux/bin/libartnet_sdk.so"
            "${SP_ARTNET_SDK_DIR}/lib/artnet_sdk.so"
            "${SP_ARTNET_SDK_DIR}/bin/artnet_sdk.so"
            "${SP_ARTNET_SDK_DIR}/build-linux/bin/artnet_sdk.so"
            "${SP_ARTNET_SDK_DIR}/build/bin/artnet_sdk.so")
        set(SP_ARTNET_RUNTIME_CANDIDATES ${SP_ARTNET_LIB_CANDIDATES})
    endif()

    foreach(candidate ${SP_ARTNET_LIB_CANDIDATES})
        if(EXISTS "${candidate}")
            set(SP_ARTNET_SDK_LIBRARY "${candidate}"
                CACHE INTERNAL "artnet_sdk 链接库" FORCE)
            break()
        endif()
    endforeach()
    if(NOT SP_ARTNET_SDK_LIBRARY)
        message(FATAL_ERROR
            "SP_ARTNET_SDK_DIR=${SP_ARTNET_SDK_DIR} 中未找到 artnet_sdk 链接库")
    endif()

    foreach(candidate ${SP_ARTNET_RUNTIME_CANDIDATES})
        if(EXISTS "${candidate}")
            set(SP_ARTNET_SDK_RUNTIME_FILE "${candidate}"
                CACHE INTERNAL "artnet_sdk 运行库" FORCE)
            break()
        endif()
    endforeach()
    if(NOT SP_ARTNET_SDK_RUNTIME_FILE)
        message(FATAL_ERROR
            "SP_ARTNET_SDK_DIR=${SP_ARTNET_SDK_DIR} 中未找到 artnet_sdk 运行库")
    endif()

    target_include_directories(sp_sdk_lighting PRIVATE "${SP_ARTNET_SDK_INCLUDE_DIR}")
    target_compile_definitions(sp_sdk_lighting PRIVATE SP_HAVE_ARTNET_SDK)

    if(WIN32)
        # Windows：链接导入库，运行时 DLL 由 sp_artnet_runtime 与部署目标复制。
        target_link_libraries(sp_sdk_lighting PUBLIC "${SP_ARTNET_SDK_LIBRARY}")
    else()
        get_filename_component(SP_ARTNET_SDK_LIB_DIR "${SP_ARTNET_SDK_LIBRARY}" DIRECTORY)
        get_filename_component(SP_ARTNET_SDK_LIB_NAME "${SP_ARTNET_SDK_LIBRARY}" NAME)
        target_link_directories(sp_sdk_lighting PUBLIC "${SP_ARTNET_SDK_LIB_DIR}")
        # 组件发布名为 artnet_sdk.so，使用 -l:<文件名> 精确链接。
        target_link_libraries(sp_sdk_lighting PUBLIC "-l:${SP_ARTNET_SDK_LIB_NAME}")
        # 构建树内可直接运行测试；部署目录另由 $ORIGIN 指向同目录副本。
        target_link_options(sp_sdk_lighting INTERFACE
            "-Wl,-rpath,${SP_ARTNET_SDK_LIB_DIR}")
    endif()

    # Phase 4：灯光以插件 DLL 形式提供，仅 artnet 构建产出。
    # 引擎层不链接它；PlayerRuntime 在确认 Follow 后才用 QLibrary 加载，
    # 因此 Sync-Lock 启动路径不产生任何 artnet DLL 依赖。
    add_library(sp_lighting_plugin SHARED
        src/LightingPlayerAdapter.cpp
        src/LightingPlugin.cpp)
    target_include_directories(sp_lighting_plugin
        PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include
        PRIVATE "${SP_ARTNET_SDK_INCLUDE_DIR}")
    target_compile_definitions(sp_lighting_plugin PRIVATE SP_HAVE_ARTNET_SDK)
    target_compile_features(sp_lighting_plugin PUBLIC cxx_std_17)
    target_link_libraries(sp_lighting_plugin PUBLIC syncplayer::sdk_client)
    if(WIN32)
        target_link_libraries(sp_lighting_plugin PUBLIC "${SP_ARTNET_SDK_LIBRARY}")
    else()
        target_link_directories(sp_lighting_plugin PUBLIC "${SP_ARTNET_SDK_LIB_DIR}")
        target_link_libraries(sp_lighting_plugin PUBLIC "-l:${SP_ARTNET_SDK_LIB_NAME}")
        target_link_options(sp_lighting_plugin PRIVATE "-Wl,-rpath,$ORIGIN")
    endif()
    set_target_properties(sp_lighting_plugin PROPERTIES
        AUTOMOC OFF
        AUTOUIC OFF
        AUTORCC OFF
        # 与播放器 exe 同目录，QLibrary 按 applicationDirPath 查找。
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/player"
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/player")
    sp_apply_warnings(sp_lighting_plugin)

    if(WIN32)
        # 让构建目录内的播放器/测试进程也能加载 DLL（Windows 只搜索 exe 同目录与 PATH）。
        add_custom_target(sp_artnet_runtime ALL
            COMMAND ${CMAKE_COMMAND} -E make_directory
                "${CMAKE_BINARY_DIR}/tests" "${CMAKE_BINARY_DIR}/player"
                "${CMAKE_BINARY_DIR}/server"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${SP_ARTNET_SDK_RUNTIME_FILE}" "${CMAKE_BINARY_DIR}/tests"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${SP_ARTNET_SDK_RUNTIME_FILE}" "${CMAKE_BINARY_DIR}/player"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${SP_ARTNET_SDK_RUNTIME_FILE}" "${CMAKE_BINARY_DIR}/server"
            COMMENT "复制 artnet_sdk.dll 到构建输出目录")
    endif()
endif()

set_target_properties(sp_sdk_lighting PROPERTIES
    AUTOMOC OFF
    AUTOUIC OFF
    AUTORCC OFF)

sp_apply_warnings(sp_sdk_lighting)

if(TARGET Qt5::Core)
    add_library(sp_sdk_qt STATIC
        src/QtTcpClientTransport.cpp
        src/ServerDiscovery.cpp
        src/DiscoveryProtocol.cpp
        include/syncplayer/sdk/QtTcpClientTransport.h
        include/syncplayer/sdk/ServerDiscovery.h
        include/syncplayer/sdk/DiscoveryProtocol.h)

    add_library(syncplayer::sdk_qt ALIAS sp_sdk_qt)

    target_include_directories(sp_sdk_qt PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include)

    target_compile_features(sp_sdk_qt PUBLIC cxx_std_17)

    target_link_libraries(sp_sdk_qt PUBLIC
        syncplayer::sdk_client
        Qt5::Core
        Qt5::Network)

    set_target_properties(sp_sdk_qt PROPERTIES
        AUTOMOC ON
        AUTOUIC OFF
        AUTORCC OFF)

    sp_apply_warnings(sp_sdk_qt)
endif()
