function(spgs_configure_test target)
    set_target_properties(${target} PROPERTIES
        AUTOMOC OFF
        AUTOUIC OFF
        AUTORCC OFF)
    spgs_apply_warnings(${target})
endfunction()

add_executable(spgs_protocol_tests unit/protocol/protocol_tests.cpp)
target_link_libraries(spgs_protocol_tests PRIVATE spgs::protocol)
spgs_configure_test(spgs_protocol_tests)
add_test(NAME spgs_protocol_tests
    COMMAND spgs_protocol_tests "${CMAKE_CURRENT_SOURCE_DIR}/golden/protocol_frames.txt")

add_executable(spgs_room_tests unit/room/room_tests.cpp)
target_link_libraries(spgs_room_tests PRIVATE spgs::room_core)
spgs_configure_test(spgs_room_tests)
add_test(NAME spgs_room_tests COMMAND spgs_room_tests)

add_executable(spgs_storage_tests unit/storage/store_tests.cpp)
target_link_libraries(spgs_storage_tests PRIVATE spgs::storage_core)
spgs_configure_test(spgs_storage_tests)
add_test(NAME spgs_storage_tests COMMAND spgs_storage_tests)

add_executable(spgs_lighting_binding_tests unit/storage/lighting_binding_tests.cpp)
target_link_libraries(spgs_lighting_binding_tests PRIVATE spgs::storage_core)
spgs_configure_test(spgs_lighting_binding_tests)
add_test(NAME spgs_lighting_binding_tests COMMAND spgs_lighting_binding_tests)

add_executable(spgs_lighting_asset_tests unit/storage/lighting_asset_tests.cpp)
target_link_libraries(spgs_lighting_asset_tests PRIVATE spgs::storage_core)
spgs_configure_test(spgs_lighting_asset_tests)
add_test(NAME spgs_lighting_asset_tests COMMAND spgs_lighting_asset_tests)

add_executable(spgs_actor_tests unit/room/actor_tests.cpp)
target_link_libraries(spgs_actor_tests PRIVATE spgs::room_actor)
spgs_configure_test(spgs_actor_tests)
add_test(NAME spgs_actor_tests COMMAND spgs_actor_tests)

if(TARGET spgs::storage_sqlite)
    add_executable(spgs_sqlite_store_tests unit/storage/sqlite_store_tests.cpp)
    target_link_libraries(spgs_sqlite_store_tests PRIVATE
        spgs::storage_sqlite
        spgs::room_actor)
    spgs_configure_test(spgs_sqlite_store_tests)
    add_test(NAME spgs_sqlite_store_tests COMMAND spgs_sqlite_store_tests)
endif()

add_executable(spgs_session_tests unit/session/session_tests.cpp)
target_link_libraries(spgs_session_tests PRIVATE spgs::session_service)
spgs_configure_test(spgs_session_tests)
add_test(NAME spgs_session_tests COMMAND spgs_session_tests)

add_executable(spgs_room_playback_tests unit/room/room_playback_tests.cpp)
target_link_libraries(spgs_room_playback_tests PRIVATE spgs::room_service)
spgs_configure_test(spgs_room_playback_tests)
add_test(NAME spgs_room_playback_tests COMMAND spgs_room_playback_tests)

add_executable(spgs_transport_tests unit/transport/transport_tests.cpp)
target_link_libraries(spgs_transport_tests PRIVATE spgs::transport_core)
spgs_configure_test(spgs_transport_tests)
add_test(NAME spgs_transport_tests COMMAND spgs_transport_tests)

if(TARGET spgs_room_config)
    add_executable(spgs_room_manager_config_tests
        unit/config/room_manager_config_tests.cpp)
    target_link_libraries(spgs_room_manager_config_tests PRIVATE
        spgs_room_config
        Qt6::Core)
    spgs_configure_test(spgs_room_manager_config_tests)
    add_test(NAME spgs_room_manager_config_tests
        COMMAND spgs_room_manager_config_tests)
    if(WIN32 AND CMAKE_VERSION VERSION_GREATER_EQUAL 3.22)
        set_tests_properties(spgs_room_manager_config_tests PROPERTIES
            ENVIRONMENT_MODIFICATION
                "PATH=path_list_prepend:$<TARGET_FILE_DIR:Qt6::Core>")
    endif()
endif()

if(TARGET spgs_player_control)
    add_executable(spgs_player_command_tests
        unit/control/player_command_tests.cpp)
    target_link_libraries(spgs_player_command_tests PRIVATE
        spgs_player_control
        spgs::room_service
        spgs::storage_core
        SharePanel::SharePanelServerSdk
        Qt6::Core)
    spgs_configure_test(spgs_player_command_tests)
    add_test(NAME spgs_player_command_tests COMMAND spgs_player_command_tests)
    if(WIN32 AND CMAKE_VERSION VERSION_GREATER_EQUAL 3.22)
        set_tests_properties(spgs_player_command_tests PROPERTIES
            ENVIRONMENT_MODIFICATION
                "PATH=path_list_prepend:$<TARGET_FILE_DIR:Qt6::Core>")
    endif()
endif()

if(TARGET spgs_player_control)
    add_executable(spgs_player_status_tests
        unit/control/player_status_tests.cpp)
    target_link_libraries(spgs_player_status_tests PRIVATE
        spgs_player_control
        spgs::room_service
        spgs::storage_core
        SharePanel::SharePanelServerSdk
        Qt6::Core)
    spgs_configure_test(spgs_player_status_tests)
    add_test(NAME spgs_player_status_tests COMMAND spgs_player_status_tests)
    if(WIN32 AND CMAKE_VERSION VERSION_GREATER_EQUAL 3.22)
        set_tests_properties(spgs_player_status_tests PROPERTIES
            ENVIRONMENT_MODIFICATION
                "PATH=path_list_prepend:$<TARGET_FILE_DIR:Qt6::Core>")
    endif()
endif()

if(TARGET spgs_player_control)
    add_executable(spgs_av_management_tests
        unit/control/av_management_tests.cpp)
    target_link_libraries(spgs_av_management_tests PRIVATE
        spgs_player_control
        spgs::room_service
        spgs::storage_core
        SharePanel::SharePanelServerSdk
        Qt6::Core)
    spgs_configure_test(spgs_av_management_tests)
    add_test(NAME spgs_av_management_tests COMMAND spgs_av_management_tests)
    if(WIN32 AND CMAKE_VERSION VERSION_GREATER_EQUAL 3.22)
        set_tests_properties(spgs_av_management_tests PROPERTIES
            ENVIRONMENT_MODIFICATION
                "PATH=path_list_prepend:$<TARGET_FILE_DIR:Qt6::Core>")
    endif()
endif()

if(TARGET spgs_player_transport)
    add_executable(spgs_player_sync_e2e_tests
        integration/player_sync_e2e_tests.cpp)
    target_link_libraries(spgs_player_sync_e2e_tests PRIVATE
        spgs::room_service
        spgs::session_service
        spgs::storage_core
        spgs_player_transport
        Qt6::Core
        Qt6::Network)
    spgs_configure_test(spgs_player_sync_e2e_tests)
    add_test(NAME spgs_player_sync_e2e_tests COMMAND spgs_player_sync_e2e_tests)
    if(WIN32 AND CMAKE_VERSION VERSION_GREATER_EQUAL 3.22)
        set_tests_properties(spgs_player_sync_e2e_tests PROPERTIES
            ENVIRONMENT_MODIFICATION
                "PATH=path_list_prepend:$<TARGET_FILE_DIR:Qt6::Core>")
    endif()
endif()
