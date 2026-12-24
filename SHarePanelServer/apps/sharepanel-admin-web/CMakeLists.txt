add_executable(sharepanel-admin-web
    main.cpp
    accessconsolemonitor.cpp
    accessconsolemonitor.h
)

target_link_libraries(sharepanel-admin-web
    PRIVATE
        SharePanelServerSdk
        Qt${QT_VERSION_MAJOR}::Core
        Qt${QT_VERSION_MAJOR}::Network
)

add_custom_target(sharepanel_admin_web_html ALL
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_CURRENT_SOURCE_DIR}/web/admin_console.html"
        "$<TARGET_FILE_DIR:sharepanel-admin-web>/admin_console.html"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/web/admin_console.html"
    COMMENT "Copying SharePanel super admin console page"
)
add_dependencies(sharepanel-admin-web sharepanel_admin_web_html)

install(TARGETS sharepanel-admin-web
    RUNTIME DESTINATION bin
)
