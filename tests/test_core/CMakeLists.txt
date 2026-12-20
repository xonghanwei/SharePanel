add_executable(SharePanelCoreTests
    main.cpp
    load_codec_tests.cpp
    interval_scheduler_tests.cpp
    priority_tests.cpp
    message_forwarder_tests.cpp
    client_id_tests.cpp
    reliability_tests.cpp
    routing_tests.cpp
    send_queue_tests.cpp
    persistence_tests.cpp
    group_tests.cpp
    group_shared_state_tests.cpp
    group_auth_executor_tests.cpp
    file_transfer_tests.cpp
    network_protocol_tests.cpp
)

if(MSVC)
    target_compile_options(SharePanelCoreTests PRIVATE /UNDEBUG)
else()
    target_compile_options(SharePanelCoreTests PRIVATE -UNDEBUG)
endif()

target_include_directories(SharePanelCoreTests
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../../src/identity
)

target_link_libraries(SharePanelCoreTests
    PRIVATE
        SharePanelCore
        SharePanelNet
        SharePanelSdk
        Qt6::Core
        Qt6::Network
        Qt6::Sql
)

add_test(NAME SharePanelCoreTests COMMAND SharePanelCoreTests)
