#pragma once

#include <cstdint>
#include <string>

#include "syncplayer/protocol/WireTypes.h"

namespace syncplayer::sdk {

// 灯光回放端口：封装 artnet_sdk 的 C ABI，避免 ans_* 泄漏到控制器。
// 所有方法要求在同一事件线程串行调用。
class ILightingPlayerPort {
public:
    virtual ~ILightingPlayerPort() = default;

    virtual bool prepare(const std::string& artrecPath,
                         protocol::PositionUs startPositionUs) = 0;
    // 按素材名激活已注册的灯光节目（UTF-8，SDK 6.15 关联表/同名文件解析）。
    // 实现直接调用 ans_playlist_select_name；失败原因通过 lastError() 返回。
    virtual bool selectByName(const std::string& materialName) = 0;
    // 增量注册一个灯光文件到播放列表（同步过程中边收边注册）。
    // 默认不支持；artnet_sdk 适配器会去重后调用 ans_playlist_add。
    virtual bool registerFile(const std::string& artrecPath)
    {
        (void)artrecPath;
        return false;
    }
    // 把已注册的灯光文件移出播放列表（镜像删除陈旧文件后调用，免重启即一致）。
    // 默认不支持；artnet_sdk 适配器调用 ans_playlist_remove_name。
    virtual bool removeFile(const std::string& artrecPath)
    {
        (void)artrecPath;
        return false;
    }
    // 应用服务端房间级输出配置。可能在 prepare 前后任意时刻调用；
    // 实现负责按本地覆盖优先级合并，并在播放中重建输出。
    virtual bool configure(const protocol::LightingConfig& config) = 0;
    // startAtLocalMonoUs：原定起播时刻换算到本端单调时钟的微秒值。
    // 实现按素材帧率逐帧输出时间码；调用晚于该时刻时按帧号顺序补发，不跳帧。
    virtual bool start(protocol::PositionUs positionUs,
                       protocol::MonoUs startAtLocalMonoUs) = 0;
    virtual bool pause() = 0;
    virtual bool resume() = 0;
    virtual bool seek(protocol::PositionUs positionUs) = 0;
    virtual bool stop() = 0;
    // Follow 模式以 advance 为主；Sync-Lock 漂移超阈值时应走 seek。
    virtual bool sync(protocol::PositionUs positionUs, bool playing) = 0;
    virtual std::uint16_t frameRateX100() const = 0;
    // 周期性诊断采样（可选）。控制器在 tick 中调用；默认空实现。
    virtual void pollDiagnostics(protocol::MonoUs nowMonoUs) { (void)nowMonoUs; }
    // 最近一次失败原因；实现可覆盖以提供可直接展示的错误文本。
    virtual std::string lastError() const { return {}; }
    // 服务端手动触发的「灯光复位到初始状态」（v5.4）。
    // 本层不做任何语义判定，直接转给灯光 SDK；具体复位方式（通道归零/回初始 cue/
    // 停输出等）由 SDK 决定。默认不支持；接入 SDK 入口后在实现中覆盖。
    // 放在类末尾以保持既有虚函数槽位不变，避免影响现网旧插件的调用。
    virtual bool resetToInitialState()
    {
        return false;
    }
};

} // namespace syncplayer::sdk
