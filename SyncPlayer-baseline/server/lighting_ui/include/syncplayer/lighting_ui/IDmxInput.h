#pragma once

#include <QByteArray>
#include <QtGlobal>

namespace syncplayer::lighting_ui {

struct ArtNetInputStats {
    quint64 totalPackets = 0;
    double packetsPerSecond = 0.0;
    qint64 lastPacketMs = -1;
};

// DMX 输入抽象：P1 只有 Art-Net，P2 可增加串口实现。
class IDmxInput {
public:
    virtual ~IDmxInput() = default;

    virtual bool hasData() const = 0;
    // 指定 Universe 的最新 DMX（固定 512 字节，未收到时为全零）。
    virtual QByteArray latest(quint16 universe) const = 0;
    virtual ArtNetInputStats stats() const = 0;
};

} // namespace syncplayer::lighting_ui
