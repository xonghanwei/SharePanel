add_executable(client_quickstart client_quickstart.cpp)

target_link_libraries(client_quickstart
    PRIVATE
        SharePanelClientSdk
        ${SHAREPANEL_QT_CORE}
        ${SHAREPANEL_QT_NETWORK}
)
