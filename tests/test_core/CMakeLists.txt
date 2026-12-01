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
    network_protocol_tests.cpp
)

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
)

add_test(NAME SharePanelCoreTests COMMAND SharePanelCoreTests)
