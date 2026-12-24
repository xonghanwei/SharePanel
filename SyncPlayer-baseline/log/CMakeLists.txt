# 统一日志与皮肤库：三端（服务器/主播/分播）共用。
find_package(Qt5 REQUIRED COMPONENTS Core Widgets)

set(SP_LOG_RESOURCES resources/skins.qrc)

add_library(sp_log STATIC
    src/LogManager.cpp
    src/LogWindow.cpp
    src/ThemeManager.cpp
    src/WindowChrome.cpp
    include/syncplayer/log/Log.h
    include/syncplayer/log/LogWindow.h
    include/syncplayer/log/ThemeManager.h
    include/syncplayer/log/WindowChrome.h
    ${SP_LOG_RESOURCES})

add_library(syncplayer::log ALIAS sp_log)

target_include_directories(sp_log PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include)

target_compile_features(sp_log PUBLIC cxx_std_17)

target_link_libraries(sp_log PUBLIC
    Qt5::Core
    Qt5::Widgets)

if(WIN32)
    target_link_libraries(sp_log PRIVATE dwmapi)
endif()

set_target_properties(sp_log PROPERTIES
    AUTOMOC ON
    AUTOUIC OFF
    AUTORCC ON)

sp_apply_warnings(sp_log)
