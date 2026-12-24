#include "audiowaveform.h"

#include <QMouseEvent>
#include <QPainter>
#include <QShowEvent>
#include <QWheelEvent>

#include <algorithm>
#include <cmath>

namespace {

// 最小缩放：允许长素材整段压缩进窄面板（4:35 素材在 300px 面板约需 1.1 px/s，
// 原来的 10 px/s 下限会把视图卡在前几十秒，看起来波形“只覆盖部分时长”）。
constexpr double kMinPixelsPerSecond = 0.01;
constexpr double kMaxPixelsPerSecond = 50000.0;

// 峰值桶数量上限（1 小时，1ms 桶）。仅用于防御异常 PTS/坏文件触发的
// 无限制扩容；正常素材 1 小时约 3.6M 桶（约 29MB）。
constexpr int kMaxPeakBuckets = 3600000;

// 峰值填充颜色：按幅度比例映射（和频谱/VU 保持一致的三段式）
static QColor fillColor(double amplitudeRatio)
{
    // amplitudeRatio = abs(min/max) 的最大值，0..1
    if (amplitudeRatio < 0.4) {
        const double t = amplitudeRatio / 0.4;
        return QColor(40, static_cast<int>(130 + 90 * t), 80);   // 暗绿 → 亮绿
    } else if (amplitudeRatio < 0.7) {
        const double t = (amplitudeRatio - 0.4) / 0.3;
        return QColor(static_cast<int>(120 + 130 * t),
                      static_cast<int>(220 - 40 * t), 50);      // 绿 → 黄绿
    } else {
        const double t = (amplitudeRatio - 0.7) / 0.3;
        return QColor(255, static_cast<int>(180 - 120 * t),
                      static_cast<int>(40 - 30 * t));           // 黄 → 红
    }
}

// 时间刻度：根据缩放级别选择刻度密度
// 主刻度间隔：从一组"好看"的档位里取第一个不小于理想值的档位，
// 保证长素材整段压缩显示时（pps 很小）也能出现多个时间刻度。
static double niceGridSeconds(double idealSec)
{
    static const double kSteps[] = {
        0.05, 0.1, 0.2, 0.5, 1.0, 2.0, 5.0, 10.0, 15.0, 30.0,
        60.0, 120.0, 300.0, 600.0, 1800.0, 3600.0, 7200.0
    };
    for (double step : kSteps) {
        if (step >= idealSec)
            return step;
    }
    return kSteps[sizeof(kSteps) / sizeof(kSteps[0]) - 1];
}

static void drawTimeGrid(QPainter& p, int w, int h, int midY,
                         double tStart, double tEnd, double pps,
                         const QColor& gridColor, const QColor& labelColor)
{
    if (pps <= 0.0 || w <= 0)
        return;

    // 主刻度约每 110px 一个；次刻度为主刻度的 1/5
    const double majorSec = niceGridSeconds(110.0 / pps);
    const double minorSec = majorSec / 5.0;

    // 次刻度：顶部短竖线
    p.setPen(QPen(gridColor, 1));
    const double firstMinor = std::floor(tStart / minorSec) * minorSec;
    for (double t = firstMinor; t <= tEnd; t += minorSec) {
        const int x = int((t - tStart) * pps);
        if (x < 0 || x >= w) continue;
        p.drawLine(x, 0, x, 6);
    }

    // 主刻度：全高虚线
    p.setPen(QPen(gridColor, 1, Qt::DashLine));
    const double firstMajor = std::floor(tStart / majorSec) * majorSec;
    for (double t = firstMajor; t <= tEnd; t += majorSec) {
        const int x = int((t - tStart) * pps);
        if (x < 0 || x >= w) continue;
        p.drawLine(x, 0, x, h);
    }

    // 时间标签（主刻度处）
    p.setPen(labelColor);
    QFont f = p.font();
    f.setPointSize(7);
    p.setFont(f);
    for (double t = firstMajor; t <= tEnd; t += majorSec) {
        const int x = int((t - tStart) * pps);
        if (x < 10 || x >= w - 50) continue;
        const int totalSec = int(std::lround(t));
        const int hh = totalSec / 3600;
        const int mm = (totalSec % 3600) / 60;
        const int ss = totalSec % 60;
        QString label;
        if (hh > 0) {
            label = QStringLiteral("%1:%2:%3")
                        .arg(hh)
                        .arg(mm, 2, 10, QChar('0'))
                        .arg(ss, 2, 10, QChar('0'));
        } else if (mm > 0) {
            label = QStringLiteral("%1:%2")
                        .arg(mm)
                        .arg(ss, 2, 10, QChar('0'));
        } else {
            label = QStringLiteral("%1s").arg(ss);
        }
        p.drawText(x + 2, 12, label);
    }

    // 零轴
    p.setPen(QPen(gridColor, 1));
    p.drawLine(0, midY, w, midY);
}

} // namespace

AudioWaveform::AudioWaveform(QWidget* parent)
    : QWidget(parent)
{
    setMinimumHeight(120);
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    setMouseTracking(true);
    setAttribute(Qt::WA_OpaquePaintEvent, true);
    setObjectName(QStringLiteral("LightingAudioWaveform"));
    m_background = palette().color(QPalette::Base);
    m_grid = palette().color(QPalette::Mid);
    m_label = palette().color(QPalette::Mid);
    m_playhead = palette().color(QPalette::Highlight);
    m_hint = palette().color(QPalette::Mid);
}

void AudioWaveform::setBackgroundColor(const QColor& color)
{
    m_background = color;
    update();
}

void AudioWaveform::setGridColor(const QColor& color)
{
    m_grid = color;
    update();
}

void AudioWaveform::setLabelColor(const QColor& color)
{
    m_label = color;
    update();
}

void AudioWaveform::setPlayheadColor(const QColor& color)
{
    m_playhead = color;
    update();
}

void AudioWaveform::setHintColor(const QColor& color)
{
    m_hint = color;
    update();
}

void AudioWaveform::setDuration(double seconds)
{
    m_durationSec = seconds;
    update();
    emit viewChanged();
}

void AudioWaveform::setPixelsPerSecond(double pps)
{
    const double clamped = std::clamp(pps, kMinPixelsPerSecond, kMaxPixelsPerSecond);
    if (std::fabs(clamped - m_pixelsPerSecond) < 1e-9)
        return;
    m_pixelsPerSecond = clamped;
    clampOffset();
    update();
    emit viewChanged();
}

void AudioWaveform::setOffsetSeconds(double seconds)
{
    m_offsetSec = seconds;
    clampOffset();
    update();
    emit viewChanged();
}

double AudioWaveform::fitPixelsPerSecond() const
{
    if (m_durationSec <= 0.0 || width() <= 0)
        return 0.0;
    return std::clamp(double(width()) / m_durationSec,
                      kMinPixelsPerSecond, kMaxPixelsPerSecond);
}

void AudioWaveform::setPeaks(const QVector<Peak>& peaks, double duration,
                              double peaksPerSecond)
{
    m_peaks = peaks;
    m_durationSec = duration > 0.0 ? duration
                                   : (peaksPerSecond > 0
                                          ? peaks.size() / peaksPerSecond
                                          : peaks.size() / 1000.0);
    m_peaksPerSec = peaksPerSecond > 0 ? peaksPerSecond : 1000.0;
    m_peakAbsMax = 0.0f;
    for (const Peak& peak : m_peaks) {
        m_peakAbsMax = std::max({m_peakAbsMax, std::fabs(peak.min), std::fabs(peak.max)});
    }
    fitToView();
    update();
}

void AudioWaveform::clear()
{
    m_peaks.clear();
    m_peakAbsMax = 0.0f;
    m_durationSec = 0.0;
    m_positionSec = 0.0;
    m_offsetSec = 0.0;
    update();
}

// ========== appendPcm: 1ms 桶（Audacity 同款细粒度） ==========
void AudioWaveform::appendPcm(const QByteArray& data, int sampleRate, int channels,
                              double pts, double /*duration*/)
{
    if (sampleRate <= 0 || channels <= 0 || data.isEmpty())
        return;

    constexpr double kBucketSec = 0.001;  // 1ms 一桶（1000 桶/秒）
    m_peaksPerSec = 1000.0;

    const short* samples = reinterpret_cast<const short*>(data.constData());
    const int totalSamples = data.size() / int(sizeof(short));
    const int frames = totalSamples / channels;
    if (frames <= 0)
        return;

    int lastBucket = -1;
    Peak accum{0.0f, 0.0f};
    bool accumValid = false;

    for (int i = 0; i < frames; ++i) {
        const double t = pts + double(i) / double(sampleRate);
        const int bucket = int(std::floor(t / kBucketSec));
        if (bucket < 0 || bucket >= kMaxPeakBuckets) continue;

        float mixed = 0.0f;
        for (int ch = 0; ch < channels; ++ch)
            mixed += float(samples[i * channels + ch]);
        mixed /= float(channels);
        const float norm = mixed / 32768.0f;
        m_peakAbsMax = std::max(m_peakAbsMax, std::fabs(norm));

        if (bucket != lastBucket && lastBucket >= 0) {
            if (lastBucket < m_peaks.size()) {
                Peak& p = m_peaks[lastBucket];
                if (accum.min < p.min) p.min = accum.min;
                if (accum.max > p.max) p.max = accum.max;
            }
            accum = Peak{0.0f, 0.0f};
            accumValid = false;
        }

        if (bucket >= m_peaks.size())
            m_peaks.resize(std::min(kMaxPeakBuckets, bucket + 256));

        if (!accumValid) {
            accum.min = norm;
            accum.max = norm;
            accumValid = true;
        } else {
            if (norm < accum.min) accum.min = norm;
            if (norm > accum.max) accum.max = norm;
        }
        lastBucket = bucket;
    }

    if (accumValid && lastBucket >= 0 && lastBucket < m_peaks.size()) {
        Peak& p = m_peaks[lastBucket];
        if (accum.min < p.min) p.min = accum.min;
        if (accum.max > p.max) p.max = accum.max;
    }

    m_durationSec = std::max(m_durationSec, pts + double(frames) / double(sampleRate));
    update();
}

// ========== computePeaksRange: Audacity 同款区间聚合 ==========
QVector<AudioWaveform::Peak>
AudioWaveform::computePeaksRange(double tStart, double tEnd, int columns) const
{
    QVector<Peak> result(columns);
    if (m_peaks.isEmpty() || columns <= 0) return result;

    const double srcStart = std::max(0.0, tStart);
    const double srcEnd = std::min(m_durationSec, tEnd);
    if (srcEnd <= srcStart) return result;

    const int totalBuckets = m_peaks.size();
    const int startIdx = int(srcStart * m_peaksPerSec);
    const int endIdx = std::min(totalBuckets, int(srcEnd * m_peaksPerSec));
    if (endIdx <= startIdx) return result;

    // 把源 [startIdx, endIdx) 均匀切成 columns 段
    const double binSize = double(endIdx - startIdx) / double(columns);
    for (int c = 0; c < columns; ++c) {
        const int s = startIdx + int(c * binSize);
        const int e = startIdx + int((c + 1) * binSize);
        if (c == columns - 1 || e >= endIdx) {
            // 最后一列吃剩余，或 binSize 取整导致 e 越界
            const int e2 = std::min(endIdx, s + int(binSize) + 1);
            if (s >= e2) { result[c] = {0.0f, 0.0f}; continue; }
            double mn = 1.0, mx = -1.0;
            for (int i = s; i < e2; ++i) {
                const Peak& pk = m_peaks[i];
                if (pk.min < mn) mn = pk.min;
                if (pk.max > mx) mx = pk.max;
            }
            result[c] = {float(mn), float(mx)};
        } else {
            if (s >= e) { result[c] = {0.0f, 0.0f}; continue; }
            double mn = 1.0, mx = -1.0;
            for (int i = s; i < e; ++i) {
                const Peak& pk = m_peaks[i];
                if (pk.min < mn) mn = pk.min;
                if (pk.max > mx) mx = pk.max;
            }
            result[c] = {float(mn), float(mx)};
        }
    }
    return result;
}

void AudioWaveform::setPosition(double seconds)
{
    if (std::fabs(m_positionSec - seconds) < 0.005) return;
    m_positionSec = seconds;
    update();
}

double AudioWaveform::timeAtX(int x) const
{
    return m_offsetSec + double(x) / m_pixelsPerSecond;
}

int AudioWaveform::xAtTime(double t) const
{
    return int((t - m_offsetSec) * m_pixelsPerSecond);
}

void AudioWaveform::clampOffset()
{
    const double visibleSec = double(width()) / m_pixelsPerSecond;
    const double maxOffset = std::max(0.0, m_durationSec - visibleSec);
    if (m_offsetSec < 0.0) m_offsetSec = 0.0;
    if (m_offsetSec > maxOffset) m_offsetSec = maxOffset;
}

// ========== paintEvent: 自适应列聚合 + fillRect 渐变填充 ==========
void AudioWaveform::paintEvent(QPaintEvent*)
{
    QPainter p(this);
    p.fillRect(rect(), m_background);

    const int w = width();
    const int h = height();
    if (w < 10 || h < 20) return;

    const bool splitStereo =
        (m_channelMode == ChannelMode::SplitStereo)
        || (m_channelMode == ChannelMode::Auto && m_peaksPerSec > 0
            && m_peaks.size() > 0);  // 简化：Auto 始终混单声道

    const int midY = splitStereo ? h / 4 : h / 2;
    const int halfH = h - 2 * midY;
    const int topArea = splitStereo ? midY + halfH / 2 : midY;

    if (m_peaks.isEmpty() || m_durationSec <= 0.0) {
        p.setPen(m_hint);
        p.drawText(rect(), Qt::AlignCenter,
                   QStringLiteral("加载视频后将显示音频波形"));
        return;
    }

    const double startSec = m_offsetSec;
    const double endSec = m_offsetSec + double(w) / m_pixelsPerSecond;

    // ★ Audacity 同款：按当前视口像素列数聚合源峰值
    QVector<Peak> cols = computePeaksRange(startSec, endSec, w);

    // 时间网格
    drawTimeGrid(p, w, h, splitStereo ? topArea : midY,
                 startSec, endSec, m_pixelsPerSecond, m_grid, m_label);

    // 自动增益：以整段最大峰值为 92% 满幅归一化，最多放大 8 倍，
    // 避免素材音量偏低时波形只占中间很窄一条。
    const double gain = m_peakAbsMax > 1e-4f
                            ? std::clamp(0.92 / double(m_peakAbsMax), 1.0, 8.0)
                            : 1.0;

    // ★ 对称 fillRect 填充（min → 零轴下方，max → 零轴上方）
    for (int col = 0; col < cols.size(); ++col) {
        const Peak& pk = cols[col];
        if (pk.min == 0.0f && pk.max == 0.0f) continue;

        const int centerY = splitStereo ? topArea : midY;
        const int clipH = splitStereo ? halfH / 2 : (midY - 4);

        // 增益后限制在可视半高内，防止爆框
        const int up = std::clamp(int(double(pk.max) * gain * clipH), 0, clipH);
        const int down = std::clamp(int(-double(pk.min) * gain * clipH), 0, clipH);

        const double amp = std::max(std::fabs(pk.min), std::fabs(pk.max));
        p.fillRect(col, centerY - up, 1, up, fillColor(amp));
        p.fillRect(col, centerY, 1, down, fillColor(amp));
    }

    // 播放指针（竖线 + 顶部三角 + 底部刻度）
    const int px = xAtTime(m_positionSec);
    if (px >= 0 && px < w) {
        p.setPen(QPen(m_playhead, 2));
        p.drawLine(px, 0, px, h);
        p.fillRect(px - 3, 0, 7, 6, m_playhead);
        p.fillRect(px - 2, h - 6, 5, 6, m_playhead);
    }
}

void AudioWaveform::wheelEvent(QWheelEvent* event)
{
    const int degrees = event->angleDelta().y() / 8;
    const double factor = std::pow(1.0015, degrees);
    const double mouseT = timeAtX(event->position().x());

    m_pixelsPerSecond = std::clamp(m_pixelsPerSecond * factor,
                                   kMinPixelsPerSecond, kMaxPixelsPerSecond);
    m_offsetSec = mouseT - double(event->position().x()) / m_pixelsPerSecond;
    clampOffset();
    update();
    emit viewChanged();
}

void AudioWaveform::mousePressEvent(QMouseEvent* event)
{
    if (event->button() == Qt::LeftButton) {
        m_dragging = true;
        m_lastMousePos = event->pos();
        m_dragStartOffset = m_offsetSec;
        setCursor(Qt::ClosedHandCursor);
    }
}

void AudioWaveform::mouseMoveEvent(QMouseEvent* event)
{
    if (m_dragging) {
        const int dx = event->pos().x() - m_lastMousePos.x();
        m_offsetSec = m_dragStartOffset - double(dx) / m_pixelsPerSecond;
        clampOffset();
        update();
        emit viewChanged();
    }
}

void AudioWaveform::mouseReleaseEvent(QMouseEvent* event)
{
    if (event->button() == Qt::LeftButton) {
        const bool wasDragging = m_dragging;
        m_dragging = false;
        setCursor(Qt::ArrowCursor);
        const int dx = std::abs(event->pos().x() - m_lastMousePos.x());
        if (wasDragging && dx < 4) {
            const double t = timeAtX(event->pos().x());
            if (t >= 0.0 && (m_durationSec <= 0.0 || t <= m_durationSec))
                emit seekRequested(t);
        }
    }
}

void AudioWaveform::resizeEvent(QResizeEvent* event)
{
    QWidget::resizeEvent(event);
    // 保持当前可见时间范围：宽度变化时按比例缩放 px/s，
    // 否则面板变宽后波形仍按旧宽度绘制，只能占满一部分（视觉上“不完整”）。
    const int oldW = event->oldSize().width();
    const int newW = event->size().width();
    if (oldW > 0 && newW > 0 && m_pixelsPerSecond > 0.0) {
        const double visibleSec = double(oldW) / m_pixelsPerSecond;
        if (visibleSec > 0.0) {
            m_pixelsPerSecond = std::clamp(double(newW) / visibleSec,
                                           kMinPixelsPerSecond, kMaxPixelsPerSecond);
        }
    }
    clampOffset();
    update();
    emit viewChanged();
}

void AudioWaveform::showEvent(QShowEvent* event)
{
    QWidget::showEvent(event);
    fitToView();
}

void AudioWaveform::fitToView()
{
    if (m_durationSec <= 0.0 || width() <= 0) return;
    m_offsetSec = 0.0;
    m_pixelsPerSecond = std::clamp(double(width()) / m_durationSec,
                                   kMinPixelsPerSecond, kMaxPixelsPerSecond);
    update();
    emit viewChanged();
}
