add_executable(SharePanelThirdPartyExample main.cpp)

target_link_libraries(SharePanelThirdPartyExample
    PRIVATE
        SharePanelNet
        Qt6::Core
)
