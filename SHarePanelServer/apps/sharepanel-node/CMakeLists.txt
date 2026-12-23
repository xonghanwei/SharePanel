add_executable(sharepanel-node
    main.cpp
)

target_link_libraries(sharepanel-node
    PRIVATE
        SharePanelServerSdk
        Qt${QT_VERSION_MAJOR}::Core
        Qt${QT_VERSION_MAJOR}::Network
)

install(TARGETS sharepanel-node
    RUNTIME DESTINATION bin
)
