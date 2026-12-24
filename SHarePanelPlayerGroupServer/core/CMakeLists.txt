# Pure C++17 SyncPlayer core, split into an independent module.
# Qt5 transport adapters and the lighting UI workbench are intentionally excluded.

function(spgs_configure_lib target)
    target_compile_features(${target} PUBLIC cxx_std_17)
    set_target_properties(${target} PROPERTIES
        AUTOMOC OFF
        AUTOUIC OFF
        AUTORCC OFF)
    spgs_apply_warnings(${target})
endfunction()

add_library(spgs_protocol STATIC
    protocol/src/WireCodec.cpp
    protocol/src/MessageValidator.cpp)
add_library(spgs::protocol ALIAS spgs_protocol)
target_include_directories(spgs_protocol PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/protocol/include)
spgs_configure_lib(spgs_protocol)

add_library(spgs_room_core STATIC
    src/room/BarrierTracker.cpp
    src/room/RoomStateMachine.cpp)
add_library(spgs::room_core ALIAS spgs_room_core)
target_include_directories(spgs_room_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(spgs_room_core PUBLIC spgs::protocol)
spgs_configure_lib(spgs_room_core)

add_library(spgs_storage_core STATIC
    src/storage/StateCodec.cpp
    src/storage/MemoryRoomStateStore.cpp
    src/lighting/FileUtil.cpp
    src/lighting/JsonUtil.cpp
    src/lighting/Sha256.cpp
    src/lighting/LightingAssetStore.cpp
    src/lighting/LightingBindingStore.cpp)
add_library(spgs::storage_core ALIAS spgs_storage_core)
target_include_directories(spgs_storage_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(spgs_storage_core PUBLIC spgs::room_core)
spgs_configure_lib(spgs_storage_core)

add_library(spgs_room_actor STATIC src/room/RoomActor.cpp)
add_library(spgs::room_actor ALIAS spgs_room_actor)
target_include_directories(spgs_room_actor PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(spgs_room_actor PUBLIC
    spgs::room_core
    spgs::storage_core)
spgs_configure_lib(spgs_room_actor)

add_library(spgs_session_core STATIC
    src/session/SessionRegistry.cpp
    src/session/HeartbeatScheduler.cpp)
add_library(spgs::session_core ALIAS spgs_session_core)
target_include_directories(spgs_session_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(spgs_session_core PUBLIC spgs::protocol)
spgs_configure_lib(spgs_session_core)

add_library(spgs_transport_core STATIC
    src/transport/OutboundQueue.cpp
    src/transport/Connection.cpp)
add_library(spgs::transport_core ALIAS spgs_transport_core)
target_include_directories(spgs_transport_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(spgs_transport_core PUBLIC spgs::protocol)
spgs_configure_lib(spgs_transport_core)

add_library(spgs_session_service STATIC src/session/SessionService.cpp)
add_library(spgs::session_service ALIAS spgs_session_service)
target_include_directories(spgs_session_service PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(spgs_session_service PUBLIC
    spgs::session_core
    spgs::transport_core)
spgs_configure_lib(spgs_session_service)

add_library(spgs_room_service STATIC src/room/RoomPlaybackService.cpp)
add_library(spgs::room_service ALIAS spgs_room_service)
target_include_directories(spgs_room_service PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_include_directories(spgs_room_service PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src/lighting)
target_link_libraries(spgs_room_service PUBLIC
    spgs::room_actor
    spgs::session_service)
spgs_configure_lib(spgs_room_service)

if(SPGS_WITH_SQLITE)
    if(NOT TARGET SQLite::SQLite3)
        find_package(SQLite3 QUIET)
    endif()
    if(NOT TARGET SQLite::SQLite3)
        find_path(SPGS_SQLITE3_INCLUDE_DIR
            NAMES sqlite3.h
            HINTS "$ENV{MSYS2_ROOT}/mingw64/include" "C:/msys64/mingw64/include")
        find_file(SPGS_SQLITE3_STATIC_LIB
            NAMES libsqlite3.a
            HINTS "$ENV{MSYS2_ROOT}/mingw64/lib" "C:/msys64/mingw64/lib")
        if(SPGS_SQLITE3_INCLUDE_DIR AND SPGS_SQLITE3_STATIC_LIB)
            add_library(SQLite::SQLite3 STATIC IMPORTED)
            set_target_properties(SQLite::SQLite3 PROPERTIES
                IMPORTED_LOCATION "${SPGS_SQLITE3_STATIC_LIB}"
                INTERFACE_INCLUDE_DIRECTORIES "${SPGS_SQLITE3_INCLUDE_DIR}")
        endif()
    endif()
    if(TARGET SQLite::SQLite3)
        add_library(spgs_storage_sqlite STATIC
            src/storage/SqliteRoomStateStore.cpp)
        add_library(spgs::storage_sqlite ALIAS spgs_storage_sqlite)
        target_include_directories(spgs_storage_sqlite PUBLIC
            ${CMAKE_CURRENT_SOURCE_DIR}/include)
        target_link_libraries(spgs_storage_sqlite PUBLIC
            spgs::storage_core
            SQLite::SQLite3)
        spgs_configure_lib(spgs_storage_sqlite)
    else()
        message(STATUS "SQLite3 未找到，跳过 spgs_storage_sqlite")
    endif()
endif()
