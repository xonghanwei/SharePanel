cmake_minimum_required(VERSION 3.20)

project(SharePanelSupervisor VERSION 2.0.0 LANGUAGES CXX)

# Generic process supervisor. It depends only on Qt6 Core and Network (the
# local control socket needs Network) and supervises any number of processes
# that are described by a JSON configuration. It does not parse any business
# traffic of the processes it watches.

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTOUIC OFF)
set(CMAKE_AUTORCC OFF)

find_package(Qt6 REQUIRED COMPONENTS Core Network Widgets)

add_executable(sharepanel-supervisor
    src/main.cpp
    src/supervisorconfig.cpp
    src/healthprobe.cpp
    src/processsupervisor.cpp
    src/supervisormanager.cpp
    src/controlserver.cpp
    src/processcontrol.cpp
    src/webconsole.cpp
)

target_include_directories(sharepanel-supervisor
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_link_libraries(sharepanel-supervisor
    PRIVATE
        Qt6::Core
        Qt6::Network
)

add_executable(sharepanel-supervisor-ui
    apps/supervisor-ui/main.cpp
)

target_include_directories(sharepanel-supervisor-ui
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_link_libraries(sharepanel-supervisor-ui
    PRIVATE
        Qt6::Core
        Qt6::Gui
        Qt6::Widgets
        Qt6::Network
)

install(TARGETS sharepanel-supervisor sharepanel-supervisor-ui
    RUNTIME DESTINATION bin
)

install(FILES examples/sharepanel-supervisor.json
    DESTINATION share
    OPTIONAL
)
