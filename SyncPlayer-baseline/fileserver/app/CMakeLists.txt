if(NOT TARGET Qt5::Core OR NOT TARGET Qt5::Network)
    return()
endif()

# 独立文件服务小工具：承载素材/灯光文件通道与控制面。
add_executable(sp_fileserver_tool
    main.cpp
    ControlServer.cpp
    ControlServer.h
    UdpControl.cpp
    UdpControl.h
    ClientSync.cpp
    ClientSync.h)

set_target_properties(sp_fileserver_tool PROPERTIES
    OUTPUT_NAME sp_fileserver
    AUTOMOC ON
    AUTOUIC OFF
    AUTORCC OFF)

target_compile_features(sp_fileserver_tool PRIVATE cxx_std_17)
target_include_directories(sp_fileserver_tool PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR})

target_link_libraries(sp_fileserver_tool PRIVATE
    syncplayer::fileserver_qt
    sp_transport_qt
    syncplayer::http_core
    syncplayer::device_web
    Qt5::Core
    Qt5::Network)

sp_apply_warnings(sp_fileserver_tool)

if(WIN32 AND DEFINED SP_DEPLOY_DIR)
    add_custom_command(TARGET sp_fileserver_tool POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            $<TARGET_FILE:sp_fileserver_tool>
            ${SP_DEPLOY_DIR}/sp_fileserver.exe)
endif()
