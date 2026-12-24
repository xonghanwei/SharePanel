# 独立灯光 UI 目标：不接入 server/CMakeLists，等待主窗口接线完成后再 add_subdirectory。
# 依赖由 server/CMakeLists 在 add_subdirectory 前创建：syncplayer::storage_core、
# syncplayer::sdk_lighting、Qt5::Widgets/Network/Core。

add_library(sp_lighting_ui STATIC
    include/syncplayer/lighting_ui/ArtNetInput.h
    include/syncplayer/lighting_ui/AssetLibraryPage.h
    include/syncplayer/lighting_ui/AudioWaveformView.h
    include/syncplayer/lighting_ui/DmxSerialInput.h
    include/syncplayer/lighting_ui/IDmxInput.h
    include/syncplayer/lighting_ui/LightingStudioController.h
    include/syncplayer/lighting_ui/MediaMonitorWidgets.h
    include/syncplayer/lighting_ui/RecordPage.h
    include/syncplayer/lighting_ui/ReplayDialog.h
    include/syncplayer/lighting_ui/ReplayPage.h
    src/ArtNetInput.cpp
    src/AssetLibraryPage.cpp
    src/AudioWaveformView.cpp
    src/DmxSerialInput.cpp
    src/LightingStudioController.cpp
    src/MediaMonitorWidgets.cpp
    src/RecordPage.cpp
    src/ReplayDialog.cpp
    src/ReplayPage.cpp
    third_party/audiomonitor/audioinfopanel.cpp
    third_party/audiomonitor/audioinfopanel.h
    third_party/audiomonitor/audiomonitor.cpp
    third_party/audiomonitor/audiomonitor.h
    third_party/audiomonitor/audiovumeter.cpp
    third_party/audiomonitor/audiovumeter.h
    third_party/audiomonitor/audiowaveform.cpp
    third_party/audiomonitor/audiowaveform.h
    third_party/audiomonitor/fft.h
    third_party/audiomonitor/levelmeter.h
    third_party/audiomonitor/spectrumanalyzer.cpp
    third_party/audiomonitor/spectrumanalyzer.h
    third_party/audiomonitor/waveformextractor.cpp
    third_party/audiomonitor/waveformextractor.h
    third_party/audiomonitor/waveformpanel.cpp
    third_party/audiomonitor/waveformpanel.h)

add_library(syncplayer::lighting_ui ALIAS sp_lighting_ui)

target_include_directories(sp_lighting_ui PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include)

target_include_directories(sp_lighting_ui PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/lighting
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/audiomonitor
    ${SP_ARTNET_SDK_INCLUDE_DIR}
    ${SP_SUPERPLAYER_FFMPEG_DIR}/include)

target_compile_definitions(sp_lighting_ui PRIVATE SP_HAVE_ARTNET_SDK)

set(_lighting_ui_links
    syncplayer::storage_core
    syncplayer::sdk_lighting
    Qt5::Core
    Qt5::Network
    Qt5::Widgets)
if(TARGET syncplayer::player_engine)
    list(APPEND _lighting_ui_links syncplayer::player_engine)
endif()
target_link_libraries(sp_lighting_ui PUBLIC ${_lighting_ui_links})

target_compile_features(sp_lighting_ui PUBLIC cxx_std_17)

# ---- DMX512 串口输入 SDK（dmx_sdk，可选；与 artnet_sdk 同仓库）----
set(SP_DMX512_SDK_INCLUDE_DIR "" CACHE INTERNAL "dmx512_sdk 头文件目录" FORCE)
set(SP_DMX512_SDK_LIBRARY "" CACHE INTERNAL "dmx512_sdk 链接库" FORCE)
set(SP_DMX512_SDK_RUNTIME_FILE "" CACHE INTERNAL "dmx512_sdk 运行库" FORCE)
if(SP_ARTNET_SDK_DIR AND EXISTS "${SP_ARTNET_SDK_DIR}/dmx_sdk/include/Dmx512Sdk.h")
    set(SP_DMX512_SDK_INCLUDE_DIR "${SP_ARTNET_SDK_DIR}/dmx_sdk/include"
        CACHE INTERNAL "dmx512_sdk 头文件目录" FORCE)
    foreach(_candidate
            "${SP_ARTNET_SDK_DIR}/build/bin/libdmx512_sdk.dll.a"
            "${SP_ARTNET_SDK_DIR}/lib/libdmx512_sdk.dll.a"
            "${SP_ARTNET_SDK_DIR}/bin/libdmx512_sdk.dll.a")
        if(EXISTS "${_candidate}" AND NOT SP_DMX512_SDK_LIBRARY)
            set(SP_DMX512_SDK_LIBRARY "${_candidate}"
                CACHE INTERNAL "dmx512_sdk 链接库" FORCE)
        endif()
    endforeach()
    foreach(_candidate
            "${SP_ARTNET_SDK_DIR}/build/bin/dmx512_sdk.dll"
            "${SP_ARTNET_SDK_DIR}/bin/dmx512_sdk.dll"
            "${SP_ARTNET_SDK_DIR}/lib/dmx512_sdk.dll")
        if(EXISTS "${_candidate}" AND NOT SP_DMX512_SDK_RUNTIME_FILE)
            set(SP_DMX512_SDK_RUNTIME_FILE "${_candidate}"
                CACHE INTERNAL "dmx512_sdk 运行库" FORCE)
        endif()
    endforeach()
endif()

if(SP_DMX512_SDK_INCLUDE_DIR AND SP_DMX512_SDK_LIBRARY)
    target_compile_definitions(sp_lighting_ui PRIVATE SP_HAVE_DMX512_SDK)
    target_include_directories(sp_lighting_ui PRIVATE "${SP_DMX512_SDK_INCLUDE_DIR}")
    target_link_libraries(sp_lighting_ui PUBLIC "${SP_DMX512_SDK_LIBRARY}")
    if(SP_DMX512_SDK_RUNTIME_FILE)
        get_filename_component(_sp_qt_bin_dir "${Qt5_DIR}/../../../bin" ABSOLUTE)
        add_custom_command(TARGET sp_lighting_ui POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${SP_DMX512_SDK_RUNTIME_FILE}" "${CMAKE_BINARY_DIR}/server"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                    "${SP_DMX512_SDK_RUNTIME_FILE}" "${CMAKE_SOURCE_DIR}/bin"
            COMMENT "复制 dmx512_sdk.dll 到构建输出与 bin")
        if(EXISTS "${_sp_qt_bin_dir}/Qt5SerialPort.dll")
            add_custom_command(TARGET sp_lighting_ui POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                        "${_sp_qt_bin_dir}/Qt5SerialPort.dll" "${CMAKE_BINARY_DIR}/server"
                COMMAND ${CMAKE_COMMAND} -E copy_if_different
                        "${_sp_qt_bin_dir}/Qt5SerialPort.dll" "${CMAKE_SOURCE_DIR}/bin"
                COMMENT "复制 Qt5SerialPort.dll 到构建输出与 bin")
        endif()
    endif()
endif()

set_target_properties(sp_lighting_ui PROPERTIES
    AUTOMOC ON
    AUTOUIC OFF
    AUTORCC OFF)

sp_apply_warnings(sp_lighting_ui)
