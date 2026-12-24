#include "syncplayer/lighting_ui/DmxSerialInput.h"

#include <QDateTime>
#include <QMutexLocker>

#if defined(SP_HAVE_DMX512_SDK)
#  include "Dmx512Sdk.h"
#endif

namespace syncplayer::lighting_ui {
namespace {

#if defined(SP_HAVE_DMX512_SDK)
constexpr int kDmxChannels = DMX512_CHANNELS;
#else
constexpr int kDmxChannels = 512;
#endif

QString sdkErrorText()
{
#if defined(SP_HAVE_DMX512_SDK)
    const char* error = dmx_last_error();
    return QString::fromUtf8(error != nullptr ? error : "");
#else
    return QStringLiteral("dmx512_sdk 未链接");
#endif
}

} // namespace

DmxSerialInput::~DmxSerialInput()
{
    stop();
}

bool DmxSerialInput::start(const QString& portName, int baudRate, quint16 universe,
                           QString* detail)
{
    stop();
    if (portName.isEmpty()) {
        if (detail != nullptr) {
            *detail = QStringLiteral("DMX512 输入串口为空");
        }
        return false;
    }
#if !defined(SP_HAVE_DMX512_SDK)
    if (detail != nullptr) {
        *detail = QStringLiteral("当前构建未链接 dmx512_sdk，无法使用 DMX512 串口输入");
    }
    return false;
#else
    if (dmx_init() != 0) {
        if (detail != nullptr) {
            *detail = QStringLiteral("dmx512_sdk 初始化失败: %1").arg(sdkErrorText());
        }
        return false;
    }
    {
        QMutexLocker lock(&mutex_);
        universe_ = universe;
        cache_ = QByteArray(kDmxChannels, '\0');
        hasData_ = false;
        stats_ = ArtNetInputStats{};
        rateFrames_ = 0;
    }
    rateTimer_.start();
    dmx_set_frame_callback(&DmxSerialInput::onFrame, this);
    if (dmx_start_rx(portName.toUtf8().constData(), baudRate) != 0) {
        if (detail != nullptr) {
            *detail = QStringLiteral("打开 DMX512 输入串口 %1 失败: %2")
                          .arg(portName, sdkErrorText());
        }
        dmx_set_frame_callback(nullptr, nullptr);
        dmx_shutdown();
        return false;
    }
    running_ = true;
    return true;
#endif
}

void DmxSerialInput::stop()
{
#if defined(SP_HAVE_DMX512_SDK)
    if (running_) {
        dmx_stop_rx();
        running_ = false;
    }
    dmx_set_frame_callback(nullptr, nullptr);
    dmx_shutdown();
#endif
    running_ = false;
    QMutexLocker lock(&mutex_);
    hasData_ = false;
    cache_.clear();
}

bool DmxSerialInput::isRunning() const noexcept
{
    return running_;
}

bool DmxSerialInput::hasData() const
{
    QMutexLocker lock(&mutex_);
    return hasData_;
}

QByteArray DmxSerialInput::latest(quint16 universe) const
{
    QMutexLocker lock(&mutex_);
    if (!hasData_ || universe != universe_) {
        return QByteArray(kDmxChannels, '\0');
    }
    return cache_;
}

ArtNetInputStats DmxSerialInput::stats() const
{
    QMutexLocker lock(&mutex_);
    ArtNetInputStats result = stats_;
    const qint64 elapsed = rateTimer_.isValid() ? rateTimer_.elapsed() : 0;
    if (elapsed > 0) {
        result.packetsPerSecond =
            static_cast<double>(rateFrames_) * 1000.0 / static_cast<double>(elapsed);
    }
    return result;
}

void DmxSerialInput::onFrame(const unsigned char* channels, int count, void* user)
{
    auto* self = static_cast<DmxSerialInput*>(user);
    if (self == nullptr || channels == nullptr) {
        return;
    }
    const int size = qBound(0, count, kDmxChannels);
    QMutexLocker lock(&self->mutex_);
    self->cache_ = QByteArray(reinterpret_cast<const char*>(channels), size);
    if (size < kDmxChannels) {
        self->cache_.append(QByteArray(kDmxChannels - size, '\0'));
    }
    self->hasData_ = true;
    ++self->stats_.totalPackets;
    ++self->rateFrames_;
    self->stats_.lastPacketMs = QDateTime::currentMSecsSinceEpoch();
}

} // namespace syncplayer::lighting_ui
