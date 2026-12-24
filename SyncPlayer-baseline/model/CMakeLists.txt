add_library(sp_model INTERFACE)
add_library(syncplayer::model ALIAS sp_model)

target_include_directories(sp_model INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_features(sp_model INTERFACE cxx_std_17)

if(NOT TARGET Qt5::Core)
    message(STATUS "sp_model_json skipped: Qt5::Core not found")
    return()
endif()

add_library(sp_model_json STATIC
    src/StateEnums.cpp
    src/SyncStateJson.cpp)

add_library(syncplayer::model_json ALIAS sp_model_json)

target_link_libraries(sp_model_json PUBLIC
    sp_model
    Qt5::Core)

target_compile_features(sp_model_json PUBLIC cxx_std_17)

set_target_properties(sp_model_json PROPERTIES
    AUTOMOC OFF
    AUTOUIC OFF
    AUTORCC OFF)

sp_apply_warnings(sp_model_json)

option(SP_BUILD_MODEL_TESTS "构建模型库冒烟测试" ON)
if(SP_BUILD_MODEL_TESTS)
    add_executable(sp_model_smoke tests/SyncStateSmoke.cpp)
    target_link_libraries(sp_model_smoke PRIVATE sp_model_json)
    sp_apply_warnings(sp_model_smoke)
endif()

option(SP_BUILD_MODEL_GOLDEN_TESTS "构建模型库 JSON golden 测试" ON)
if(SP_BUILD_MODEL_GOLDEN_TESTS)
    add_executable(sp_model_golden tests/SyncStateGolden.cpp)
    target_link_libraries(sp_model_golden PRIVATE sp_model_json)
    target_compile_definitions(sp_model_golden PRIVATE
        SP_MODEL_GOLDEN_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/golden")
    sp_apply_warnings(sp_model_golden)
endif()
