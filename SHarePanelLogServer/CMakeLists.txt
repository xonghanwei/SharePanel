cmake_minimum_required(VERSION 3.16)
project(SharePanelLogServer LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)

find_package(Qt6 REQUIRED COMPONENTS Core Network)

add_executable(sharepanel-log-server
    src/main.cpp
)

target_include_directories(sharepanel-log-server PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_link_libraries(sharepanel-log-server PRIVATE
    Qt6::Core
    Qt6::Network
)

if(UNIX AND NOT APPLE)
    target_link_libraries(sharepanel-log-server PRIVATE pthread)
endif()
