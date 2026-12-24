#pragma once

#include <cstdint>

#include "syncplayer/sdk/ILightingPlayerPort.h"
#include "syncplayer/sdk/ILightingPort.h"

// 灯光插件 C ABI：引擎层只依赖本头文件，不链接 artnet。
// 插件 DLL 仅在确认 Follow 后由 PlayerRuntime 通过 QLibrary 惰性加载。
namespace syncplayer::sdk {

struct LightingPluginConfig {
    const char* sourceDirectory = nullptr;
    const char* cacheDirectory = nullptr;
    // Art-Net 本地目标：host 为空表示不配置。
    const char* artnetHost = nullptr;
    std::uint16_t artnetPort = 6454;
    const char* dmxPortName = nullptr;
    int dmxBaudRate = 0;
    int dmxUniverse = -1;
    bool blackoutOnStop = true;
};

struct LightingPlugin {
    void* context = nullptr;
    void (*destroy)(void* context) = nullptr;
    ILightingPort* (*materialPort)(void* context) = nullptr;
    ILightingPlayerPort* (*playerPort)(void* context) = nullptr;
    const char* (*lastError)(void* context) = nullptr;
    const char* (*sdkVersion)() = nullptr;
};

using LightingPluginCreateFn = const LightingPlugin* (*)(const LightingPluginConfig*);

#if defined(_WIN32)
// MinGW 产物带 lib 前缀，QLibrary 按原名查找。
inline constexpr const char* kLightingPluginFileName = "libsp_lighting_plugin";
#else
inline constexpr const char* kLightingPluginFileName = "sp_lighting_plugin";
#endif
inline constexpr const char* kLightingPluginCreateSymbol = "sp_lighting_plugin_create";

} // namespace syncplayer::sdk
