#include "audiovumeter.h"

#include <QPainter>
#include <QtMath>

#include <algorithm>
#include <cmath>

namespace {

// 三段颜色：绿区(0~0.7) → 黄区(0.7~0.85) → 红区(0.85~1.0)
static QColor segmentColor(double ratio)
{
    if (ratio < 0.70) {
        const double t = ratio / 0.70;
        return QColor(40, static_cast<int>(120 + 100 * t), 60);
    } else if (ratio < 0.85) {
        const double t = (ratio - 0.70) / 0.15;
        return QColor(static_cast<int>(140 + 115 * t),
                      static_cast<int>(220 - 60 * t), 40);
    } else {
        const double t = (ratio - 0.85) / 0.15;
        return QColor(255, static_cast<int>(160 - 130 * t),
                      static_cast<int>(30 - 20 * t));
    }
}

// dBFS 颜色（绿≥-12 / 黄-12~-6 / 红≥-6）
static QColor dbColor(double db)
{
    if (db <= -12) return QColor(120, 220, 140);
    if (db <= -6)  return QColor(240, 200, 90);
    return QColor(255, 110, 90);
}

// ratio 0..1 反算 dBFS
static double ratioToDb(double ratio)
{
    if (ratio <= 0.005) return -60.0;
    return ratio * 60.0 - 60.0;
}

} // namespace

AudioVuMeter::AudioVuMeter(QWidget* parent)
    : QWidget(parent)
{
    setMinimumHeight(80);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    setAttribute(Qt::WA_OpaquePaintEvent, true);
    setObjectName(QStringLiteral("LightingAudioVu"));
    m_background = palette().color(QPalette::Base);
    m_column = palette().color(QPalette::AlternateBase);
    m_offLed = palette().color(QPalette::Mid);
    m_peak = palette().color(QPalette::Highlight);
    m_label = palette().color(QPalette::Mid);
    m_number = palette().color(QPalette::WindowText);
}

void AudioVuMeter::setBackgroundColor(const QColor& color)
{
    m_background = color;
    update();
}

void AudioVuMeter::setColumnColor(const QColor& color)
{
    m_column = color;
    update();
}

void AudioVuMeter::setOffLedColor(const QColor& color)
{
    m_offLed = color;
    update();
}

void AudioVuMeter::setPeakColor(const QColor& color)
{
    m_peak = color;
    update();
}

void AudioVuMeter::setLabelColor(const QColor& color)
{
    m_label = color;
    update();
}

void AudioVuMeter::setNumberColor(const QColor& color)
{
    m_number = color;
    update();
}

QSize AudioVuMeter::minimumSizeHint() const
{
    return QSize(80, 180);
}

void AudioVuMeter::clear()
{
    m_chL = ChannelLevel{};
    m_chR = ChannelLevel{};
    m_buffer.clear();
    update();
}

void AudioVuMeter::writePcm(const QByteArray& data, int channels)
{
    if (data.isEmpty() || channels < 1) return;
    m_channels = channels;

    const int16_t* samples = reinterpret_cast<const int16_t*>(data.constData());
    const int total = data.size() / sizeof(int16_t);
    for (int i = 0; i < total; ++i)
        m_buffer.append(samples[i]);

    processFrame();
    update();
}

void AudioVuMeter::processFrame()
{
    const int stride = m_channels;
    while (static_cast<std::size_t>(m_buffer.size()) >= FRAME_SIZE * stride) {
        std::vector<double> l(FRAME_SIZE), r(FRAME_SIZE);
        for (std::size_t i = 0; i < FRAME_SIZE; ++i) {
            if (m_channels >= 2) {
                l[i] = double(m_buffer[i * 2]) / 32768.0;
                r[i] = double(m_buffer[i * 2 + 1]) / 32768.0;
            } else {
                l[i] = r[i] = double(m_buffer[i]) / 32768.0;
            }
        }
        m_buffer.remove(0, FRAME_SIZE * stride);

        // L
        {
            double rms, peak;
            LevelMeter::computeChannel(l, rms, peak);
            double rmsDb = (rms > 1e-12) ? 20.0 * std::log10(rms) : DB_FLOOR;
            double pkDb  = (peak > 1e-12) ? 20.0 * std::log10(peak) : DB_FLOOR;
            double rmsT = std::clamp((rmsDb - DB_FLOOR) / (0.0 - DB_FLOOR), 0.0, 1.0);
            double pkT  = std::clamp((pkDb  - DB_FLOOR) / (0.0 - DB_FLOOR), 0.0, 1.0);

            LevelMeter::smooth(m_chL.rmsSmoothed, rmsT, ATTACK, RELEASE);
            LevelMeter::holdPeak(m_chL.peakHeld, pkT, PEAK_DECAY);
            m_chL.rms = rms;
            m_chL.peak = peak;
        }
        // R
        {
            double rms, peak;
            LevelMeter::computeChannel(r, rms, peak);
            double rmsDb = (rms > 1e-12) ? 20.0 * std::log10(rms) : DB_FLOOR;
            double pkDb  = (peak > 1e-12) ? 20.0 * std::log10(peak) : DB_FLOOR;
            double rmsT = std::clamp((rmsDb - DB_FLOOR) / (0.0 - DB_FLOOR), 0.0, 1.0);
            double pkT  = std::clamp((pkDb  - DB_FLOOR) / (0.0 - DB_FLOOR), 0.0, 1.0);

            LevelMeter::smooth(m_chR.rmsSmoothed, rmsT, ATTACK, RELEASE);
            LevelMeter::holdPeak(m_chR.peakHeld, pkT, PEAK_DECAY);
            m_chR.rms = rms;
            m_chR.peak = peak;
        }
    }
}

void AudioVuMeter::paintEvent(QPaintEvent*)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, false);

    const int W = width();
    const int H = height();
    if (W < 30 || H < 40) return;

    p.fillRect(rect(), m_background);

    static constexpr int LED_COUNT = 32;
    static constexpr int LED_GAP   = 2;

    const int padding = 6;
    const int colGap  = 4;

    // 数值/通道标签字号随组件高度缩放；上下留白按字号计算，放大后不会被裁切
    const int labelPx = std::clamp(int(std::lround(H * 0.06)), 9, 16);
    const int topPad  = labelPx + 7;   // 11px 字号时等于原来的 18
    const int botPad  = labelPx + 3;   // 11px 字号时等于原来的 14

    const int areaW   = W - padding * 2;
    const int areaH   = H - padding * 2;
    const int colW    = std::max(14, (areaW - colGap) / 2);
    const int colLeft = padding;
    const int colBottom = padding + areaH - botPad;
    const int ledTop    = padding + topPad;
    const int ledAreaH  = colBottom - ledTop;
    const int ledH      = std::max(1, ledAreaH / LED_COUNT - LED_GAP);

    auto drawCol = [&](int x, const ChannelLevel& ch, const QString& label) {
        p.fillRect(x, padding + 2, colW, areaH - 4, m_column);

        const int lit = static_cast<int>(ch.rmsSmoothed * LED_COUNT);
        for (int i = 0; i < LED_COUNT; ++i) {
            const bool on = i < lit;
            const double posRatio = double(i) / double(LED_COUNT - 1);
            const int y = colBottom - 1 - i * (ledH + LED_GAP) - ledH;
            const QRect led(x + 2, y, colW - 4, ledH);
            if (on) {
                p.fillRect(led, segmentColor(posRatio));
                p.fillRect(led.adjusted(0, 0, 0, -(ledH - 1)),
                           QColor(255, 255, 255, 40));
            } else {
                p.fillRect(led, m_offLed);
            }
        }

        if (ch.peakHeld > 0.005) {
            const int peakIdx = static_cast<int>(ch.peakHeld * LED_COUNT);
            const int peakI = std::clamp(peakIdx, 0, LED_COUNT - 1);
            const int peakY = colBottom - 1 - peakI * (ledH + LED_GAP) - ledH - 1;
            p.fillRect(x + 1, std::max(ledTop - 2, std::min(colBottom - 1, peakY)),
                       colW - 2, 2, m_peak);
        }

        QFont numFont = p.font();
        numFont.setFamily(QStringLiteral("Consolas"));
        numFont.setPixelSize(labelPx);
        numFont.setBold(true);
        p.setFont(numFont);
        const double db = ratioToDb(ch.rmsSmoothed);
        p.setPen(lit > 0 ? dbColor(db) : m_number);
        p.drawText(QRect(x, padding, colW, topPad - 2), Qt::AlignCenter,
                   db <= -59.95 ? QStringLiteral("—")
                                : QStringLiteral("%1").arg(int(-db)));

        QFont lblFont = p.font();
        lblFont.setPixelSize(labelPx);
        lblFont.setBold(true);
        p.setFont(lblFont);
        p.setPen(m_label);
        p.drawText(QRect(x, colBottom + 2, colW, botPad - 2),
                   Qt::AlignCenter, label);
    };

    drawCol(colLeft, m_chL, QStringLiteral("L"));
    drawCol(colLeft + colW + colGap, m_chR, QStringLiteral("R"));
}
