set(SHAREPANEL_SDK_EXAMPLES
    sdk_udp_unicast
    sdk_udp_broadcast
    sdk_tcp_fanout
    sdk_tcp_unicast
    sdk_tcp_limit
    sdk_unified_log
    sdk_heartbeat
    sdk_payload_codec
    sdk_send_queue
    sdk_tcp_heartbeat
)

foreach(example IN LISTS SHAREPANEL_SDK_EXAMPLES)
    add_executable(${example} ${example}.cpp)
    target_link_libraries(${example}
        PRIVATE
            SharePanelSdk
            Qt6::Core
            Qt6::Network
    )
endforeach()
