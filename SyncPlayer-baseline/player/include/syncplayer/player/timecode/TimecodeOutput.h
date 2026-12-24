#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace syncplayer::player {

// 时间码样本：信号槽/UDP/MIDI 三路共用同一份五字段。
struct TimecodeSample {
    double frameRate = 0.0;
    std::int64_t ptsUs = 0;
    std::int64_t wallMs = 0;
    std::uint64_t seq = 0;
    std::string role;
    // 播放速率（倍速），MIDI quarter-frame 间隔按它换算。
    double rate = 1.0;
};

// 时间码输出端口。上层只依赖本接口；配置决定装配哪几路。
class ITimecodeOutput {
public:
    virtual ~ITimecodeOutput() = default;
    virtual std::string name() const = 0;
    // 启动失败时把可直接展示的原因写入 error，不影响其它输出。
    virtual bool start(const std::string& role, std::string* error) = 0;
    virtual void stop() = 0;
    virtual bool running() const = 0;
    virtual void submit(const TimecodeSample& sample) = 0;
    // 传输状态变化（PlayerPortState 数值）：用于暂停/停止后补发 full-frame。
    virtual void notifyTransport(int /*state*/, std::int64_t /*ptsUs*/) {}
};

// 能力尚未提供的输出占位（如 MIDI：由 artnet_sdk 侧补齐）。
// 启动时明确报错，绝不静默不发。
class UnavailableTimecodeOutput final : public ITimecodeOutput {
public:
    UnavailableTimecodeOutput(std::string name, std::string message);
    std::string name() const override { return name_; }
    bool start(const std::string& role, std::string* error) override;
    void stop() override {}
    bool running() const override { return false; }
    void submit(const TimecodeSample&) override {}

private:
    std::string name_;
    std::string message_;
};

// 多路装配：单路启动/提交失败只记录，不影响其它路。
class TimecodeOutputHub {
public:
    using SlotCallback = std::function<void(const TimecodeSample&)>;

    void add(std::unique_ptr<ITimecodeOutput> output);
    // 逐路启动；失败原因追加到 errors。至少一路成功即返回 true。
    bool start(const std::string& role, std::vector<std::string>* errors);
    void stop();
    bool running() const;
    void submit(const TimecodeSample& sample);
    void notifyTransport(int state, std::int64_t ptsUs);
    std::size_t size() const { return outputs_.size(); }

private:
    std::vector<std::unique_ptr<ITimecodeOutput>> outputs_;
};

} // namespace syncplayer::player
