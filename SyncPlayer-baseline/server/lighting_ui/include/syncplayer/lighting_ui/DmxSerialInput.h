#pragma once

#include <QByteArray>
#include <QElapsedTimer>
#include <QMutex>
#include <QString>

#include "syncplayer/lighting_ui/IDmxInput.h"

namespace syncplayer::lighting_ui {

// DMX512 串口输入：封装 dmx512_sdk 的被动接收（dmx_start_rx + 帧回调）。
// 只缓存绑定 Universe 的最新一帧，供录制 tick 采样；回调在 SDK 线程执行，内部加锁。
class DmxSerialInput final : public IDmxInput {
public:
    DmxSerialInput() = default;
    ~DmxSerialInput() override;

    DmxSerialInput(const DmxSerialInput&) = delete;
    DmxSerialInput& operator=(const DmxSerialInput&) = delete;

    // baudRate <= 0 使用 250000（DMX512 标准 8N2）。
    bool start(const QString& portName, int baudRate, quint16 universe, QString* detail);
    void stop();
    bool isRunning() const noexcept;

    bool hasData() const override;
    QByteArray latest(quint16 universe) const override;
    ArtNetInputStats stats() const override;

private:
    static void onFrame(const unsigned char* channels, int count, void* user);

    mutable QMutex mutex_;
    quint16 universe_ = 0;
    QByteArray cache_;
    bool hasData_ = false;
    bool running_ = false;
    ArtNetInputStats stats_;
    QElapsedTimer rateTimer_;
    quint64 rateFrames_ = 0;
};

} // namespace syncplayer::lighting_ui
