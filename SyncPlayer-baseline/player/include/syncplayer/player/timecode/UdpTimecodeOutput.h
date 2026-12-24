#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>

#include "syncplayer/player/timecode/TimecodeOutput.h"

namespace syncplayer::player {

// 旧 JSON schema 保持不变：
// {"role","fps","frameIndex","ptsUs","timecode","wallMs","seq"}。
// 队列上限 8，拥塞时丢最旧样本，绝不让界面/解码线程等网络。
class UdpTimecodeOutput final : public ITimecodeOutput {
public:
    UdpTimecodeOutput(std::string ip, std::uint16_t port);
    ~UdpTimecodeOutput() override;

    std::string name() const override { return "udp"; }
    bool start(const std::string& role, std::string* error) override;
    void stop() override;
    bool running() const override { return running_.load(); }
    void submit(const TimecodeSample& sample) override;

    // 广播级时间码 HH:MM:SS:FF（非丢帧）；帧率未知时 FF 恒为 00。
    static std::string timecodeText(double ptsSeconds, double frameRate);

private:
    void workerLoop();

    std::string ip_;
    std::uint16_t port_ = 0;
    std::string role_;
    std::uintptr_t socket_ = ~std::uintptr_t{0};
    // 以不透明字节保存 sockaddr_in，避免在头文件引入平台 socket 头。
    alignas(8) unsigned char address_[16]{};
    int addressLength_ = 0;
    std::thread worker_;
    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<std::string> queue_;
    bool stop_ = false;
    std::atomic<bool> running_{false};
#if defined(_WIN32)
    bool wsaStarted_ = false;
#endif
};

} // namespace syncplayer::player
