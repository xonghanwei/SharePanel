add_executable(sharepanel-admin-ui
    main.cpp
    AdminConsoleWindow.cpp
    AdminConsoleWindow.h
)

target_link_libraries(sharepanel-admin-ui
    PRIVATE
        SharePanelSdk
        Qt6::Widgets
)

install(TARGETS sharepanel-admin-ui
    RUNTIME DESTINATION bin
)
