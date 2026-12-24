#include "syncplayer/sdk/LightingPluginApi.h"

#include <new>

#include "syncplayer/sdk/FileLightingStore.h"
#include "syncplayer/sdk/LightingPlayerAdapter.h"

#if defined(_WIN32)
#define SP_LIGHTING_PLUGIN_EXPORT __declspec(dllexport)
#else
#define SP_LIGHTING_PLUGIN_EXPORT __attribute__((visibility("default")))
#endif

namespace syncplayer::sdk::plugin_detail {

// 插件实例：素材端口与输出端口成对创建，生命周期由宿主统一销毁。
struct LightingPluginBundle {
    explicit LightingPluginBundle(const LightingPluginConfig& config)
        : material(FileLightingStoreConfig{
              config.sourceDirectory != nullptr ? config.sourceDirectory : "",
              config.cacheDirectory != nullptr ? config.cacheDirectory : ""})
        , player(makeOutput(config))
    {
    }

    static LightingOutputConfig makeOutput(const LightingPluginConfig& config)
    {
        LightingOutputConfig output;
        if (config.sourceDirectory != nullptr) {
            output.sourceDirectory = config.sourceDirectory;
        }
        if (config.artnetHost != nullptr && *config.artnetHost != '\0') {
            output.targets.push_back(protocol::LightingTarget{
                config.artnetHost,
                static_cast<std::uint16_t>(
                    config.artnetPort == 0 ? 6454 : config.artnetPort)});
        }
        output.dmxPortName = config.dmxPortName != nullptr ? config.dmxPortName : "";
        output.dmxBaudRate = config.dmxBaudRate;
        output.dmxUniverse = config.dmxUniverse;
        output.blackoutOnStop = config.blackoutOnStop;
        return output;
    }

    FileLightingStore material;
    LightingPlayerAdapter player;
};

// 单次 create 的完整拥有者：api 与两个端口同生共死，destroy 一次释放全部。
struct LightingPluginHandle {
    explicit LightingPluginHandle(const LightingPluginConfig& config)
        : bundle(config)
    {
    }

    LightingPlugin api;
    LightingPluginBundle bundle;
};

void destroyHandle(void* context)
{
    delete static_cast<LightingPluginHandle*>(context);
}

ILightingPort* materialPort(void* context)
{
    return &static_cast<LightingPluginHandle*>(context)->bundle.material;
}

ILightingPlayerPort* playerPort(void* context)
{
    return &static_cast<LightingPluginHandle*>(context)->bundle.player;
}

const char* lastError(void* context)
{
    return static_cast<LightingPluginHandle*>(context)->bundle.player.lastError().c_str();
}

const char* sdkVersion()
{
    return LightingPlayerAdapter::sdkVersion().c_str();
}

} // namespace syncplayer::sdk::plugin_detail

extern "C" SP_LIGHTING_PLUGIN_EXPORT const syncplayer::sdk::LightingPlugin*
sp_lighting_plugin_create(const syncplayer::sdk::LightingPluginConfig* config);

extern "C" SP_LIGHTING_PLUGIN_EXPORT const syncplayer::sdk::LightingPlugin*
sp_lighting_plugin_create(const syncplayer::sdk::LightingPluginConfig* config)
{
    if (config == nullptr) {
        return nullptr;
    }
    auto* handle =
        new (std::nothrow) syncplayer::sdk::plugin_detail::LightingPluginHandle(*config);
    if (handle == nullptr) {
        return nullptr;
    }
    handle->api.context = handle;
    handle->api.destroy = &syncplayer::sdk::plugin_detail::destroyHandle;
    handle->api.materialPort = &syncplayer::sdk::plugin_detail::materialPort;
    handle->api.playerPort = &syncplayer::sdk::plugin_detail::playerPort;
    handle->api.lastError = &syncplayer::sdk::plugin_detail::lastError;
    handle->api.sdkVersion = &syncplayer::sdk::plugin_detail::sdkVersion;
    return &handle->api;
}
