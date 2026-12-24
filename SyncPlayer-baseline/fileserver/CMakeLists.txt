# 共享清单类型：素材/灯光清单结构，供 fileserver、server、player、manager 共用，
# 不依赖 fileserver 的扫描/同步实现。
add_library(sp_manifest INTERFACE)
add_library(syncplayer::manifest ALIAS sp_manifest)
target_include_directories(sp_manifest INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_features(sp_manifest INTERFACE cxx_std_17)

add_library(sp_material_core STATIC
    src/MaterialStore.cpp)

add_library(syncplayer::material_core ALIAS sp_material_core)

target_include_directories(sp_material_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include)

target_compile_features(sp_material_core PUBLIC cxx_std_17)
target_link_libraries(sp_material_core PUBLIC
    syncplayer::protocol
    syncplayer::sdk_client)
sp_apply_warnings(sp_material_core)

add_library(sp_fileserver STATIC
    src/FileServer.cpp
    src/FileClient.cpp)

add_library(syncplayer::fileserver ALIAS sp_fileserver)

target_include_directories(sp_fileserver PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include)

target_compile_features(sp_fileserver PUBLIC cxx_std_17)
target_link_libraries(sp_fileserver PUBLIC
    syncplayer::material_core
    syncplayer::sdk_client)
sp_apply_warnings(sp_fileserver)

if(TARGET Qt5::Core)
    # 清单读写（Qt JSON）单独成库：服务端/播放器只需清单，不需要文件同步实现。
    add_library(sp_manifest_qt STATIC
        src/QtJsonManifestStore.cpp
        include/syncplayer/fileserver/QtJsonManifestStore.h)

    add_library(syncplayer::manifest_qt ALIAS sp_manifest_qt)

    target_include_directories(sp_manifest_qt PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include)

    target_compile_features(sp_manifest_qt PUBLIC cxx_std_17)
    target_link_libraries(sp_manifest_qt PUBLIC
        syncplayer::manifest
        syncplayer::sdk_client
        Qt5::Core)

    add_library(sp_fileserver_qt STATIC
        src/ControlCodec.cpp
        src/QtFileChannel.cpp
        src/UsbMaterialSource.cpp
        include/syncplayer/fileserver/ControlCodec.h
        include/syncplayer/fileserver/QtFileChannel.h
        include/syncplayer/fileserver/UsbMaterialSource.h)

    add_library(syncplayer::fileserver_qt ALIAS sp_fileserver_qt)

    target_include_directories(sp_fileserver_qt PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include)

    target_compile_features(sp_fileserver_qt PUBLIC cxx_std_17)
    target_link_libraries(sp_fileserver_qt PUBLIC
        syncplayer::fileserver
        syncplayer::manifest_qt
        Qt5::Core
        Qt5::Network)
    set_target_properties(sp_fileserver_qt PROPERTIES
        AUTOMOC ON
        AUTOUIC OFF
        AUTORCC OFF)
    sp_apply_warnings(sp_fileserver_qt)
endif()
