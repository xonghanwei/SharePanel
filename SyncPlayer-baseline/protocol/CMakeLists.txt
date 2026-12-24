add_library(sp_protocol STATIC
    src/WireCodec.cpp
    src/MessageValidator.cpp)

add_library(syncplayer::protocol ALIAS sp_protocol)

target_include_directories(sp_protocol PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include)

target_compile_features(sp_protocol PUBLIC cxx_std_17)

set_target_properties(sp_protocol PROPERTIES
    AUTOMOC OFF
    AUTOUIC OFF
    AUTORCC OFF)

sp_apply_warnings(sp_protocol)
