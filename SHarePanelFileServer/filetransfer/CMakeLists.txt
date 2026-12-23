# FileTransferTool —— 独立进程文件传输工具（主控/终端均可拉起）

set(FTOOL_SOURCES
    src/main.cpp
    src/clioptions.cpp
    src/protocol.cpp
    src/fileservice.cpp
    src/transferserver.cpp
    src/transferclient.cpp
    src/ui/statuswindow.cpp
)

set(FTOOL_HEADERS
    src/clioptions.h
    src/protocol.h
    src/fileservice.h
    src/transferserver.h
    src/transferclient.h
    src/toolog.h
    src/ui/statuswindow.h
)

add_executable(FileTransferTool ${FTOOL_SOURCES} ${FTOOL_HEADERS})

target_include_directories(FileTransferTool PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(FileTransferTool PRIVATE
    Qt5::Core Qt5::Gui Qt5::Widgets Qt5::Network
)

set_target_properties(FileTransferTool PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY ${SUITE_BIN_DIR}
    OUTPUT_NAME "FileTransferTool"
)
