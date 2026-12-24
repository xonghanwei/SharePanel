add_executable(sharepanel-node
    main.cpp
    ../sharepanel-admin-web/accessconsolemonitor.cpp
    ../sharepanel-admin-web/accessconsolemonitor.h
    ../sharepanel-admin-web/adminwebserver.h
)

target_include_directories(sharepanel-node PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../sharepanel-admin-web
)

target_link_libraries(sharepanel-node
    PRIVATE
        SharePanelServerSdk
        Qt${QT_VERSION_MAJOR}::Core
        Qt${QT_VERSION_MAJOR}::Network
)

add_custom_target(sharepanel_node_admin_html ALL
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_CURRENT_SOURCE_DIR}/../sharepanel-admin-web/web/admin_console.html"
        "$<TARGET_FILE_DIR:sharepanel-node>/admin_console.html"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/../sharepanel-admin-web/web/admin_console.html"
    COMMENT "Copying admin console page next to sharepanel-node"
)
add_dependencies(sharepanel-node sharepanel_node_admin_html)

install(TARGETS sharepanel-node
    RUNTIME DESTINATION bin
)
