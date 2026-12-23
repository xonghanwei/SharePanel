add_executable(server_quickstart server_quickstart.cpp)

target_link_libraries(server_quickstart
    PRIVATE
        SharePanelServerSdk
        Qt${QT_VERSION_MAJOR}::Core
        Qt${QT_VERSION_MAJOR}::Network
)
