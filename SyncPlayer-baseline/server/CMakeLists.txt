function(sp_configure_lib target)
    target_compile_features(${target} PUBLIC cxx_std_17)
    set_target_properties(${target} PROPERTIES
        AUTOMOC OFF
        AUTOUIC OFF
        AUTORCC OFF)
    sp_apply_warnings(${target})
endfunction()


add_library(sp_storage_core STATIC
    src/storage/MemoryRoomStateStore.cpp
    src/lighting/FileUtil.cpp
    src/lighting/JsonUtil.cpp
    src/lighting/Sha256.cpp
    src/lighting/LightingAssetStore.cpp
    src/lighting/LightingBindingStore.cpp)

add_library(syncplayer::storage_core ALIAS sp_storage_core)

target_include_directories(sp_storage_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include)

target_link_libraries(sp_storage_core PUBLIC syncplayer::protocol)
sp_configure_lib(sp_storage_core)


# SessionExceptionQueue 由 sp_server_session_service 使用。

add_library(sp_transport_core STATIC
    src/transport/OutboundQueue.cpp
    src/transport/Connection.cpp)

add_library(syncplayer::transport_core ALIAS sp_transport_core)

target_include_directories(sp_transport_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include)

target_link_libraries(sp_transport_core PUBLIC syncplayer::protocol)
sp_configure_lib(sp_transport_core)

# 新栈 Catalog：独立作业类型、调度器、异常队列与按房索引/管家工厂。
# 只依赖协议与会话层契约。
add_library(sp_server_catalog STATIC
    src/servercatalog/BarrierTracker.cpp
    src/servercatalog/FollowRoom.cpp
    src/servercatalog/HostRole.cpp
    src/servercatalog/ReplicaRole.cpp
    src/servercatalog/RoomActor.cpp
    src/servercatalog/RoomRuntime.cpp
    src/servercatalog/RoomStateMachine.cpp
    src/servercatalog/ServerExceptionQueue.cpp
    src/servercatalog/ServerJobScheduler.cpp
    src/servercatalog/ServerRoomCatalog.cpp
    src/servercatalog/ServerRoomManager.cpp
    src/servercatalog/ServerRoomManagerIndex.cpp
    src/servercatalog/ServerStateCodec.cpp)

add_library(syncplayer::server_catalog ALIAS sp_server_catalog)

target_include_directories(sp_server_catalog PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include)

target_link_libraries(sp_server_catalog PUBLIC
    syncplayer::protocol
    syncplayer::transport_core)
sp_configure_lib(sp_server_catalog)

# 服务器内存数据：按域拆分的四个小对象，各自独立接口与单一写者。
add_library(sp_server_state STATIC
    src/serverstate/ServerDatabase.cpp
    src/serverstate/ServerMemoryDomains.cpp)

add_library(syncplayer::server_state ALIAS sp_server_state)

target_include_directories(sp_server_state PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include)

target_link_libraries(sp_server_state PUBLIC syncplayer::protocol)
sp_configure_lib(sp_server_state)

# Postgres 真实后端：QPSQL 驱动，同一 IDatabase 接口；仅在 Qt Sql 可用时编译。
find_package(Qt5 QUIET COMPONENTS Sql)
if(TARGET Qt5::Sql)
    add_library(sp_server_db_postgres STATIC
        src/serverstate/PostgresDatabase.cpp)

    add_library(syncplayer::server_db_postgres ALIAS sp_server_db_postgres)

    target_include_directories(sp_server_db_postgres PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include)

    target_link_libraries(sp_server_db_postgres PUBLIC
        syncplayer::server_state
        Qt5::Core
        Qt5::Sql)

    target_compile_features(sp_server_db_postgres PRIVATE cxx_std_17)
    set_target_properties(sp_server_db_postgres PROPERTIES
        AUTOMOC OFF
        AUTOUIC OFF
        AUTORCC OFF)
    sp_configure_lib(sp_server_db_postgres)
endif()

# 新会话层对象：ServerSessionService 及其专属登记/心跳。
add_library(sp_server_session_service STATIC
    src/session/SessionExceptionQueue.cpp
    src/session/ServerSessionService.cpp
    src/session/ServerSessionRegistry.cpp
    src/session/ServerHeartbeatScheduler.cpp)

add_library(syncplayer::server_session_service ALIAS sp_server_session_service)

target_include_directories(sp_server_session_service PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include)

target_link_libraries(sp_server_session_service PUBLIC
    syncplayer::protocol
    syncplayer::transport_core)

sp_configure_lib(sp_server_session_service)

add_library(sp_observability STATIC
    src/observability/MetricsRegistry.cpp
    src/observability/JsonLogger.cpp
    include/syncplayer/observability/MetricsRegistry.h
    include/syncplayer/observability/JsonLogger.h)

add_library(syncplayer::observability ALIAS sp_observability)

target_include_directories(sp_observability PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include)

sp_configure_lib(sp_observability)

if(SP_WITH_QT_TRANSPORT AND TARGET Qt5::Core)
    add_library(sp_transport_qt STATIC
        src/transport/ServerQtTcpServer.cpp
        src/transport/QtConnection.cpp
        src/transport/FileTransferServer.cpp
        src/transport/QtDiscoveryResponder.cpp
        include/syncplayer/transport/ServerQtTcpServer.h
        include/syncplayer/transport/QtConnection.h
        include/syncplayer/transport/FileTransferServer.h
        include/syncplayer/transport/QtDiscoveryResponder.h)

    add_library(syncplayer::transport_qt ALIAS sp_transport_qt)

    target_include_directories(sp_transport_qt PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include)

    target_link_libraries(sp_transport_qt PUBLIC
        syncplayer::server_session_service
        syncplayer::sdk_qt
        Qt5::Core
        Qt5::Network)

    target_compile_features(sp_transport_qt PUBLIC cxx_std_17)
    set_target_properties(sp_transport_qt PROPERTIES
        AUTOMOC ON
        AUTOUIC OFF
        AUTORCC OFF)
    sp_apply_warnings(sp_transport_qt)

    # 新栈 HTTP 承载：只含 HttpServer 本体，不依赖旧房间/会话对象。
    add_library(sp_http_core STATIC
        src/http/HttpServer.cpp
        include/syncplayer/http/HttpServer.h)

    add_library(syncplayer::http_core ALIAS sp_http_core)

    target_include_directories(sp_http_core PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include)

    target_link_libraries(sp_http_core PUBLIC
        Qt5::Core
        Qt5::Network)

    target_compile_features(sp_http_core PUBLIC cxx_std_17)
    set_target_properties(sp_http_core PROPERTIES
        AUTOMOC ON
        AUTOUIC OFF
        AUTORCC OFF)
    sp_apply_warnings(sp_http_core)

    # HTTP 承载仅保留 src/http/HttpServer.cpp。

    find_package(Qt5 QUIET COMPONENTS Widgets)
    if(TARGET Qt5::Widgets)
        add_subdirectory(lighting_ui)

        add_executable(sp_server_ui
            ui/ServerMain.cpp
            ui/ServerWindow.cpp
            ui/ServerWindow.h
            ui/DeviceManagerWindow.cpp
            ui/DeviceManagerWindow.h
            ui/WidgetsServerUi.cpp
            ui/WidgetsServerUi.h
            ui/ServerUiFactory.cpp
            ui_api/ServerUi.h
            ui_api/UiKind.h
            core/ServerConfig.h
            core/ServerViewData.h
            core/ServerFeatureGates.cpp
            core/ServerFeatureGates.h
            core/ServerCore.cpp
            core/ServerCore.h
            core/LocalMaterialLibrary.cpp
            core/LocalMaterialLibrary.h
            core/SyncStateMapper.cpp
            core/SyncStateMapper.h)

        target_include_directories(sp_server_ui PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/ui
            ${CMAKE_CURRENT_SOURCE_DIR}/ui_api
            ${CMAKE_CURRENT_SOURCE_DIR}/core)

        target_link_libraries(sp_server_ui PRIVATE
            syncplayer::server_catalog
            syncplayer::transport_qt
            syncplayer::http_core
            syncplayer::observability
            syncplayer::storage_core
            syncplayer::manifest_qt
            syncplayer::lighting_ui
            syncplayer::log
            syncplayer::model_json
            Qt5::Core
            Qt5::Network
            Qt5::Widgets)

        if(WIN32)
            target_link_libraries(sp_server_ui PRIVATE
                # 必须放在对象与 Qt 库之后：静态 C++ 运行时与 winpthread 才能被真正拉入。
                "-Wl,-Bstatic"
                "-lstdc++"
                "-lwinpthread"
                "-Wl,-Bdynamic")

            # 产物自带 C++/GCC 运行时，避免 bin 内旧版 MinGW DLL 造成入口点缺失。
            target_link_options(sp_server_ui PRIVATE
                -static-libstdc++
                -static-libgcc)
        endif()

        target_compile_features(sp_server_ui PRIVATE cxx_std_17)
        set_target_properties(sp_server_ui PROPERTIES
            AUTOMOC ON
            AUTOUIC OFF
            AUTORCC OFF
            # GUI 程序：Windows 下使用 GUI 子系统，启动时不弹 cmd 控制台窗口
            WIN32_EXECUTABLE TRUE)
        sp_apply_warnings(sp_server_ui)
    endif()
elseif(SP_WITH_QT_TRANSPORT)
    message(STATUS "Qt5 Core/Network 未找到，跳过 sp_transport_qt；可设置 SP_QT_PREFIX")
endif()

option(SP_WITH_SQLITE "构建 SQLite 单机状态存储" ON)

if(SP_WITH_SQLITE)
    if(NOT TARGET SQLite::SQLite3)
        find_package(SQLite3 QUIET)
    endif()

    if(NOT TARGET SQLite::SQLite3)
        find_path(SP_SQLITE3_INCLUDE_DIR
            NAMES sqlite3.h
            HINTS "$ENV{MSYS2_ROOT}/mingw64/include" "C:/msys64/mingw64/include")
        find_file(SP_SQLITE3_STATIC_LIB
            NAMES libsqlite3.a
            HINTS "$ENV{MSYS2_ROOT}/mingw64/lib" "C:/msys64/mingw64/lib")
        if(SP_SQLITE3_INCLUDE_DIR AND SP_SQLITE3_STATIC_LIB)
            add_library(SQLite::SQLite3 STATIC IMPORTED)
            set_target_properties(SQLite::SQLite3 PROPERTIES
                IMPORTED_LOCATION "${SP_SQLITE3_STATIC_LIB}"
                INTERFACE_INCLUDE_DIRECTORIES "${SP_SQLITE3_INCLUDE_DIR}")
        endif()
    endif()

    if(TARGET SQLite::SQLite3)
        add_library(sp_storage_sqlite STATIC
            src/storage/SqliteRoomStateStore.cpp)

        add_library(syncplayer::storage_sqlite ALIAS sp_storage_sqlite)

        target_include_directories(sp_storage_sqlite PUBLIC
            ${CMAKE_CURRENT_SOURCE_DIR}/include)

        target_link_libraries(sp_storage_sqlite PUBLIC
            syncplayer::storage_core
            SQLite::SQLite3)

        sp_configure_lib(sp_storage_sqlite)
    else()
        message(STATUS "SQLite3 未找到，跳过 sp_storage_sqlite")
    endif()
endif()
