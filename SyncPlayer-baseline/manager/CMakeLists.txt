if(NOT TARGET Qt5::Widgets OR NOT TARGET sp_transport_qt OR NOT TARGET syncplayer::http_core)
    return()
endif()

# 设备端管理栈（进程托管 + 本地 Web 页面）：sp_manager 与 sp_fileserver 共用。
add_library(sp_device_web STATIC
    src/ManagerConfig.h
    src/ManagerConfig.cpp
    src/SharedFileStore.h
    src/SharedFileStore.cpp
    src/ProcessControl.h
    src/ProcessControl.cpp
    src/HttpJsonClient.h
    src/HttpJsonClient.cpp
    src/ClientService.h
    src/ClientService.cpp
    src/ClientWebServer.h
    src/ClientWebServer.cpp)

add_library(syncplayer::device_web ALIAS sp_device_web)

target_include_directories(sp_device_web PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src)

target_compile_features(sp_device_web PUBLIC cxx_std_17)

target_link_libraries(sp_device_web PUBLIC
    syncplayer::http_core
    Qt5::Core
    Qt5::Network)

if(WIN32)
    target_link_libraries(sp_device_web PRIVATE version winmm)
endif()

set_target_properties(sp_device_web PROPERTIES
    AUTOMOC ON
    AUTOUIC OFF
    AUTORCC OFF)

sp_apply_warnings(sp_device_web)

# 跨平台远程管理小工具：管理端管理客户端；素材由独立 sp_fileserver 提供。
add_executable(sp_manager
    src/main.cpp
    src/ClientRegistry.h
    src/ClientRegistry.cpp
    src/ManagerService.h
    src/ManagerService.cpp
    src/ManagerWindow.h
    src/ManagerWindow.cpp
    src/ClientWindow.h
    src/ClientWindow.cpp)

target_include_directories(sp_manager PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src)

target_compile_features(sp_manager PRIVATE cxx_std_17)

target_link_libraries(sp_manager PRIVATE
    syncplayer::device_web
    sp_transport_qt
    syncplayer::http_core
    Qt5::Core
    Qt5::Network
    Qt5::Widgets)

if(WIN32)
    target_link_libraries(sp_manager PRIVATE version winmm)
endif()

set_target_properties(sp_manager PROPERTIES
    AUTOMOC ON
    AUTOUIC OFF
    AUTORCC OFF)

sp_add_windows_version(sp_manager "SyncPlayer Manager")

sp_apply_warnings(sp_manager)

if(WIN32 AND DEFINED SP_DEPLOY_DIR)
    add_custom_command(TARGET sp_manager POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            $<TARGET_FILE:sp_manager>
            ${SP_DEPLOY_DIR}/sp_manager.exe)
endif()
