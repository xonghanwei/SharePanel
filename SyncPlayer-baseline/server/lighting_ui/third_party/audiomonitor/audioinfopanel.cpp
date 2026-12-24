#include "audioinfopanel.h"

#include <QPainter>
#include <QStringList>
#include <QtMath>

#include <algorithm>
#include <cmath>

namespace {

static QColor dbColor(double db)
{
    if (db <= -12) return QColor(120, 220, 140);
    if (db <= -6)  return QColor(240, 200, 90);
    return QColor(255, 110, 90);
}

static double ratioToDb(double ratio)
{
    if (ratio <= 0.005) return -60.0;
    return ratio * 60.0 - 60.0;
}

static QString fmtDb(double db)
{
    if (db <= -59.95) return QStringLiteral(" -∞");
    return QStringLiteral("%1dB").arg(db, 0, 'f', 1);
}

} // namespace

AudioInfoPanel::AudioInfoPanel(QWidget* parent)
    : QWidget(parent)
{
    setMinimumHeight(180);
    setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    setFixedWidth(110);
    setObjectName(QStringLiteral("LightingAudioInfo"));
    m_background = palette().color(QPalette::Base);
    m_border = palette().color(QPalette::Mid);
    m_label = palette().color(QPalette::Mid);
    m_value = palette().color(QPalette::WindowText);
    m_peakValue = palette().color(QPalette::Highlight);
    m_separator = palette().color(QPalette::Mid);
}

void AudioInfoPanel::setBackgroundColor(const QColor& color)
{
    m_background = color;
    update();
}

void AudioInfoPanel::setBorderColor(const QColor& color)
{
    m_border = color;
    update();
}

void AudioInfoPanel::setLabelColor(const QColor& color)
{
    m_label = color;
    update();
}

void AudioInfoPanel::setValueColor(const QColor& color)
{
    m_value = color;
    update();
}

void AudioInfoPanel::setPeakValueColor(const QColor& color)
{
    m_peakValue = color;
    update();
}

void AudioInfoPanel::setSeparatorColor(const QColor& color)
{
    m_separator = color;
    update();
}

void AudioInfoPanel::setAudioInfo(int sampleRate, int channels,
                                  const ChannelLevel& chL, const ChannelLevel& chR)
{
    m_sampleRate = sampleRate;
    m_channels   = channels;
    m_chL = chL;
    m_chR = chR;
    update();
}

QSize AudioInfoPanel::minimumSizeHint() const
{
    return QSize(110, 180);
}

int AudioInfoPanel::heightForWidth(int w) const
{
    Q_UNUSED(w);
    return 180;
}

void AudioInfoPanel::paintEvent(QPaintEvent*)
{
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, false);

    const int W = width();
    const int H = height();
    if (W < 40 || H < 60) return;

    // 面板背景 + 边框
    QRect rect(2, 2, W - 4, H - 4);
    p.fillRect(rect, m_background);
    p.setPen(QPen(m_border, 1));
    p.drawRect(rect.adjusted(0, 0, -1, -1));

    // 字号随组件高度等比缩放（180px 高约 13px），限制 10~18px；
    // 组件被布局拉高（窗口放大）时文字同步变大。
    const int fontPx = std::clamp(int(std::lround(H * 0.072)), 10, 18);
    QFont font = p.font();
    font.setFamily(QStringLiteral("Consolas"));
    font.setPixelSize(fontPx);
    p.setFont(font);

    const QFontMetrics fm(font);
    const int lineH = fm.height();

    // 标签列宽按实际字体测量（原来用固定 6px/字符，中文标签更宽就会与数值重叠）
    const QStringList names = {
        QStringLiteral("采样率"), QStringLiteral("声道"),
        QStringLiteral("L 电平"), QStringLiteral("L 峰值"),
        QStringLiteral("R 电平"), QStringLiteral("R 峰值")
    };
    int labelW = 0;
    for (const QString& n : names)
        labelW = std::max(labelW, fm.horizontalAdvance(n));

    const int textX = 8;
    const int gap = std::max(6, fontPx / 2);
    const int valueX = textX + labelW + gap;

    // 按固定参考值（-60.0dB，最宽情况）估算数值列宽度，避免数值变化导致宽度抖动
    const int valueW = fm.horizontalAdvance(QStringLiteral("-60.0dB"));
    const int needW = valueX + valueW + textX;
    // 只在内容超出时加宽，常规宽度保持原样（110px），不主动收缩
    if (needW > width())
        setFixedWidth(needW);

    const int rowGap = std::max(2, fontPx / 5);
    const int sepGap = std::max(3, fontPx / 4);
    // 内容整体垂直居中，组件被拉高时不至于全部堆在顶部
    const int contentH = 6 * lineH + 6 * rowGap + 2 * sepGap;
    int y = std::max(8, (H - contentH) / 2) + fm.ascent();

    auto drawRow = [&](const QString& name, const QString& val,
                       const QColor& valColor = QColor()) {
        p.setPen(m_label);
        p.drawText(textX, y, name);
        p.setPen(valColor.isValid() ? valColor : m_value);
        p.drawText(valueX, y, val);
        y += lineH + rowGap;
    };

    auto drawSep = [&]() {
        p.setPen(m_separator);
        p.drawLine(textX, y - 1, W - textX, y - 1);
        y += sepGap;
    };

    drawRow(QStringLiteral("采样率"),
            m_sampleRate > 0
                ? QStringLiteral("%1k").arg(m_sampleRate / 1000.0, 0, 'f', 1)
                : QStringLiteral("--"));

    drawRow(QStringLiteral("声道"),
            m_channels > 0
                ? QStringLiteral("%1ch").arg(m_channels)
                : QStringLiteral("--"));

    drawSep();

    // L 两行
    const double lvlL = ratioToDb(m_chL.rmsSmoothed);
    const double pkL  = ratioToDb(m_chL.peakHeld);
    drawRow(QStringLiteral("L 电平"), fmtDb(lvlL), dbColor(lvlL));
    drawRow(QStringLiteral("L 峰值"), fmtDb(pkL), m_peakValue);

    drawSep();

    // R 两行
    const double lvlR = ratioToDb(m_chR.rmsSmoothed);
    const double pkR  = ratioToDb(m_chR.peakHeld);
    drawRow(QStringLiteral("R 电平"), fmtDb(lvlR), dbColor(lvlR));
    drawRow(QStringLiteral("R 峰值"), fmtDb(pkR), m_peakValue);
}
