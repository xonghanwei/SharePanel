add_executable(SharePanelClientTests
    main.cpp
    client_id_tests.cpp
    interval_scheduler_tests.cpp
    load_codec_tests.cpp
    priority_tests.cpp
    reliability_tests.cpp
    routing_tests.cpp
    send_queue_tests.cpp
    persistence_tests.cpp
    file_transfer_tests.cpp
    group_client_tests.cpp
    group_recovery_tests.cpp
    client_sdk_tests.cpp
    network_protocol_tests.cpp
)

if(MSVC)
    target_compile_options(SharePanelClientTests PRIVATE /UNDEBUG)
else()
    target_compile_options(SharePanelClientTests PRIVATE -UNDEBUG)
endif()

target_include_directories(SharePanelClientTests
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../../src/identity
)

target_link_libraries(SharePanelClientTests
    PRIVATE
        SharePanelClientSdk
        ${SHAREPANEL_QT_CORE}
        ${SHAREPANEL_QT_NETWORK}
        ${SHAREPANEL_QT_WEBSOCKETS}
)

add_test(NAME SharePanelClientTests COMMAND SharePanelClientTests)
