add_executable(SharePanelServerTests
    main.cpp
    client_id_tests.cpp
    interval_scheduler_tests.cpp
    load_codec_tests.cpp
    priority_tests.cpp
    reliability_tests.cpp
    routing_tests.cpp
    persistence_tests.cpp
    message_forwarder_tests.cpp
    group_tests.cpp
    intermediate_tests.cpp
    network_protocol_tests.cpp
    server_sdk_tests.cpp
    process_watchdog_tests.cpp
)

if(MSVC)
    target_compile_options(SharePanelServerTests PRIVATE /UNDEBUG)
else()
    target_compile_options(SharePanelServerTests PRIVATE -UNDEBUG)
endif()

target_include_directories(SharePanelServerTests
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../../src/identity
)

target_link_libraries(SharePanelServerTests
    PRIVATE
        SharePanelServerSdk
        Qt${QT_VERSION_MAJOR}::Core
        Qt${QT_VERSION_MAJOR}::Network
        Qt${QT_VERSION_MAJOR}::WebSockets
        Qt${QT_VERSION_MAJOR}::Sql
)

add_test(NAME SharePanelServerTests COMMAND SharePanelServerTests)
