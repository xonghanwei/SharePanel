#include "spectrumanalyzer.h"

#include <QPainter>
#include <QPen>
#include <QPolygonF>
#include <QtMath>

#include <algorithm>

namespace {

// 5 段线性插值颜色（从低到高：青蓝 → 青绿 → 黄绿 → 黄 → 红）
static QColor levelColor(double t)
{
    t = std::clamp(t, 0.0, 1.0);
    struct RGB { int r, g, b; };
    static const RGB stops[5] = {
        {  0, 200, 255},  // 青蓝
        {  0, 255, 160},  // 青绿
        {120, 255,   0},  // 黄绿
        {255, 220,   0},  // 黄
        {255,  60,  40},  // 红
    };
    double x = t * 4.0;
    int i = std::min(int(x), 3);
    double f = x - i;
    int r = int(stops[i].r + (stops[i + 1].r - stops[i].r) * f);
    int g = int(stops[i].g + (stops[i + 1].g - stops[i].g) * f);
    int b = int(stops[i].b + (stops[i + 1].b - stops[i].b) * f);
    return QColor(r, g, b);
}

} // namespace

SpectrumAnalyzer::SpectrumAnalyzer(std::size_t fftSize, std::size_t bandCount,
                                   double fMin, double fMax, QWidget* parent)
    : QWidget(parent),
      m_fftSize(fftSize),
      m_hop(fftSize / 2)
{
    setMinimumHeight(100);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    setAttribute(Qt::WA_OpaquePaintEvent, true);
    setObjectName(QStringLiteral("LightingSpectrum"));

    m_background = palette().color(QPalette::Base);
    m_barBackground = palette().color(QPalette::AlternateBase);
    m_peak = palette().color(QPalette::WindowText);

    // LevelMeter 核心：参数全可调，默认 1024 点 / 32 柱 / 20Hz-16kHz
    m_meter = std::make_unique<LevelMeter>(
        fftSize, 44100.0, bandCount, fMin, fMax,
        /*attack=*/0.55, /*release=*/0.18, /*peakDecay=*/0.012, /*dbFloor=*/-60.0);
}

SpectrumAnalyzer::~SpectrumAnalyzer() = default;

void SpectrumAnalyzer::setBackgroundColor(const QColor& color)
{
    m_background = color;
    update();
}

void SpectrumAnalyzer::setBarBackgroundColor(const QColor& color)
{
    m_barBackground = color;
    update();
}

void SpectrumAnalyzer::setPeakColor(const QColor& color)
{
    m_peak = color;
    update();
}

QSize SpectrumAnalyzer::minimumSizeHint() const
{
    return QSize(120, 100);
}

void SpectrumAnalyzer::clear()
{
    m_buffer.clear();
    // LevelMeter 内部状态没有 reset API——送一帧静音即可
    std::vector<double> silence(m_fftSize, 0.0);
    for (int i = 0; i < 6; ++i) m_meter->pushFrame(silence);
    update();
}

void SpectrumAnalyzer::writePcm(const QByteArray& data, int channels, int sampleRate)
{
    if (data.isEmpty() || channels < 1) return;
    m_channels = channels;
    // 采样率变了要重建 LevelMeter（窗函数长度不变，但 fMax 上限可能变）
    if (sampleRate != m_sampleRate) {
        m_sampleRate = sampleRate;
        double fMax = m_meter->fftSize() ?
                          std::min(16000.0, double(sampleRate) * 0.5) : 16000.0;
        // 保持原 bandCount / fMin / fMax 不变，只换 sampleRate
        const auto bandCount = m_meter->bandCount();
        const auto fMin = 20.0;
        m_meter = std::make_unique<LevelMeter>(
            m_fftSize, double(sampleRate), bandCount, fMin, fMax);
    }

    const int total = data.size() / sizeof(int16_t);
    const int16_t* samples = reinterpret_cast<const int16_t*>(data.constData());

    for (int i = 0; i < total; ++i)
        m_buffer.append(samples[i]);

    processFrames();
    update();
}

void SpectrumAnalyzer::processFrames()
{
    const int stride = m_channels;
    while (static_cast<std::size_t>(m_buffer.size()) >= m_fftSize * stride) {
        // 取 fftSize * stride 个交错样本，混合为单声道 [-1, 1]
        std::vector<double> frame(m_fftSize);
        for (std::size_t i = 0; i < m_fftSize; ++i) {
            double mix = 0.0;
            if (m_channels >= 2) {
                mix = (double(m_buffer[i * 2]) + double(m_buffer[i * 2 + 1])) / 2.0;
            } else {
                mix = double(m_buffer[i]);
            }
            frame[i] = mix / 32768.0;
        }
        m_meter->pushFrame(frame);

        // 滑窗：丢掉前 hop * stride 个样本（50% 重叠）
        m_buffer.remove(0, m_hop * stride);
    }
}

void SpectrumAnalyzer::paintEvent(QPaintEvent*)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, false);

    const int W = width();
    const int H = height();
    if (W < 30 || H < 30) return;

    // 背景
    p.fillRect(rect(), m_background);

    const int padding = 4;
    const int gap = 2;
    const auto& bars = m_meter->bars();
    const int N = static_cast<int>(bars.size());
    if (N == 0) return;

    const int barAreaW = W - padding * 2;
    const int barW = std::max(2, (barAreaW - gap * (N - 1)) / N);
    const int colH = H - padding * 2;
    const int bottom = padding + colH;

    for (int bi = 0; bi < N; ++bi) {
        const int x = padding + bi * (barW + gap);

        // 背景暗条
        p.fillRect(x, padding, barW, colH, m_barBackground);

        const double level = bars[bi].level;   // 0..1

        // 当前电平填充（从下往上）
        const int filledH = static_cast<int>(colH * level);
        if (filledH > 0) {
            for (int y = 0; y < filledH; ++y) {
                const int screenY = bottom - 1 - y;
                // posRatio=1.0 在顶部，=0 在底部
                const double posRatio = 1.0 - static_cast<double>(y) / std::max(1, filledH);
                p.setPen(levelColor(posRatio));
                p.drawLine(x + 1, screenY, x + barW - 1, screenY);
            }
        }

        // 峰值保持：由下方虚线包络统一绘制
    }

    // 峰值保持虚线包络：连接各频带峰值顶端
    QPolygonF envelope;
    for (int bi = 0; bi < N; ++bi) {
        const double peak = bars[bi].peak;
        if (peak <= 0.005) {
            continue;
        }
        const int x = padding + bi * (barW + gap) + barW / 2;
        const int peakY = bottom - static_cast<int>(colH * peak);
        envelope << QPointF(x, std::max(padding, std::min(bottom - 1, peakY)));
    }
    if (envelope.size() >= 2) {
        QPen peakPen(m_peak, 1, Qt::DashLine);
        p.setPen(peakPen);
        p.setBrush(Qt::NoBrush);
        p.drawPolyline(envelope);
    }
}
