find_package(Qt${QT_VERSION_MAJOR} QUIET COMPONENTS Widgets)

if(NOT Qt${QT_VERSION_MAJOR}Widgets_FOUND)
    message(STATUS
        "Qt${QT_VERSION_MAJOR} Widgets not found - skipping the sharepanel-admin-ui target "
        "(configure with -DSHAREPANEL_SERVER_BUILD_ADMIN_UI=OFF to silence)")
    return()
endif()

add_executable(sharepanel-admin-ui
    main.cpp
    AdminConsoleWindow.cpp
    AdminConsoleWindow.h
    AccessConsoleTab.cpp
    AccessConsoleTab.h
)

target_link_libraries(sharepanel-admin-ui
    PRIVATE
        SharePanelServerSdk
        Qt${QT_VERSION_MAJOR}::Widgets
        Qt${QT_VERSION_MAJOR}::Network
)

install(TARGETS sharepanel-admin-ui
    RUNTIME DESTINATION bin
)
