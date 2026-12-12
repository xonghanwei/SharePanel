if(ANDROID AND COMMAND qt_add_executable)
    qt_add_executable(sharepanel-node main.cpp)
else()
    add_executable(sharepanel-node main.cpp)
endif()

target_link_libraries(sharepanel-node
    PRIVATE
        SharePanelSdk
        Qt6::Core
        Qt6::Network
        Qt6::WebSockets
)

if(ANDROID)
    target_link_libraries(sharepanel-node PRIVATE Qt6::Gui)
endif()

set_target_properties(sharepanel-node PROPERTIES
    OUTPUT_NAME "sharepanel-node"
)

install(TARGETS sharepanel-node
    RUNTIME DESTINATION bin
    LIBRARY DESTINATION lib
    ARCHIVE DESTINATION lib
    BUNDLE DESTINATION bin
)
