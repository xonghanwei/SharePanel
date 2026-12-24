#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "syncplayer/protocol/WireTypes.h"
#include "syncplayer/sdk/ILightingPlayerPort.h"

namespace syncplayer::sdk {

struct LightingOutputConfig {
    // 灯光素材目录：整体预加载进 SDK 播放列表，供按素材名选择。
    std::string sourceDirectory;
    // 本地 Art-Net 目标；房间配置未下发或允许本地覆盖时使用。
    std::vector<protocol::LightingTarget> targets;
    std::uint16_t defaultPort = 6454;
    // 本地 DMX512 串口覆盖（优先级最高；与 Art-Net 目标互斥）。
    std::string dmxPortName;
    int dmxBaudRate = 0;
    int dmxUniverse = -1;
    // 停止/析构时是否清屏（ans_blackout）；需要保留最后一帧时可关闭。
    bool blackoutOnStop = true;
    // 运行期诊断采样间隔（微秒）；0=关闭。采样包数、DMX 端口状态与降级 Universe。
    protocol::MonoUs statsLogIntervalUs = 5'000'000;
    // F12 诊断镜像：把同一路输出额外发往 127.0.0.1:mirrorPort 做只读监听。
    // 监听失败或镜像目标添加失败只影响显示，真实目标仍按原样直发。
    bool mirrorEnabled = true;
    std::uint16_t mirrorPort = 6455;
};

// artnet_sdk（C ABI）适配器。必须在创建它的同一 Qt 事件循环线程调用。
class LightingPlayerAdapter final : public ILightingPlayerPort {
public:
    explicit LightingPlayerAdapter(LightingOutputConfig config = {});
    ~LightingPlayerAdapter() override;

    LightingPlayerAdapter(const LightingPlayerAdapter&) = delete;
    LightingPlayerAdapter& operator=(const LightingPlayerAdapter&) = delete;

    bool prepare(const std::string& artrecPath,
                 protocol::PositionUs startPositionUs) override;
    bool selectByName(const std::string& materialName) override;
    bool registerFile(const std::string& artrecPath) override;
    bool removeFile(const std::string& artrecPath) override;
    bool configure(const protocol::LightingConfig& config) override;
    // startAtLocalMonoUs：原定起播时刻换算到本端单调时钟的微秒值。
    // 适配器据此按素材帧率逐帧输出时间码；调用若已晚于该时刻，
    // 落后的帧会按帧号顺序补发，起播不跳帧。
    bool start(protocol::PositionUs positionUs,
               protocol::MonoUs startAtLocalMonoUs) override;
    bool pause() override;
    bool resume() override;
    bool seek(protocol::PositionUs positionUs) override;
    bool stop() override;
    bool sync(protocol::PositionUs positionUs, bool playing) override;
    std::uint16_t frameRateX100() const override;
    // 周期采样输出统计并写日志；无 SDK 或统计关闭时为空操作。
    void pollDiagnostics(protocol::MonoUs nowMonoUs) override;

    // 最近一次配置输出失败的原因（包含 ans_last_error 文本）；成功时为空。
    std::string lastError() const override;

    // 真实 artnet_sdk 版本（ans_version）；未接入 SDK 时返回 "unavailable"。
    static std::string sdkVersion();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace syncplayer::sdk
