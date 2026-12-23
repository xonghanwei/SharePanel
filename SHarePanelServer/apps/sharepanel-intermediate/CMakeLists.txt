add_executable(sharepanel-intermediate
    main.cpp
)

target_link_libraries(sharepanel-intermediate
    PRIVATE
        SharePanelServerSdk
        Qt${QT_VERSION_MAJOR}::Core
        Qt${QT_VERSION_MAJOR}::Network
)

install(TARGETS sharepanel-intermediate
    RUNTIME DESTINATION bin
)
