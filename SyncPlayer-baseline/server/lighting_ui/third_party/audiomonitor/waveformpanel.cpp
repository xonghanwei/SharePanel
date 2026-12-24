#include "waveformpanel.h"

#include <QDebug>
#include <QFileInfo>
#include <QHBoxLayout>
#include <QIcon>
#include <QLabel>
#include <QPainter>
#include <QPixmap>
#include <QResizeEvent>
#include <QSignalBlocker>
#include <QSlider>
#include <QThread>
#include <QToolButton>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>

#include "waveformextractor.h"

namespace {

// 缩放滑块上限：约每毫秒 2px，足够看清单个 1ms 峰值桶
constexpr double kZoomMaxPixelsPerSecond = 2000.0;

// 放大镜图标（自绘，避免依赖 emoji 字体）；颜色跟随当前皮肤
QIcon magnifierIcon(const QColor& color)
{
    QPixmap pm(16, 16);
    pm.fill(Qt::transparent);
    QPainter p(&pm);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setPen(QPen(color, 1.6));
    p.drawEllipse(QPointF(6.5, 6.5), 4.2, 4.2);
    p.drawLine(QPointF(9.8, 9.8), QPointF(13.6, 13.6));
    p.end();
    return QIcon(pm);
}

QString formatDuration(double seconds)
{
    if (seconds <= 0.0)
        return QStringLiteral("--:--");
    const int total = int(std::lround(seconds));
    const int hh = total / 3600;
    const int mm = (total % 3600) / 60;
    const int ss = total % 60;
    if (hh > 0) {
        return QStringLiteral("%1:%2:%3")
            .arg(hh)
            .arg(mm, 2, 10, QChar('0'))
            .arg(ss, 2, 10, QChar('0'));
    }
    return QStringLiteral("%1:%2")
        .arg(mm, 2, 10, QChar('0'))
        .arg(ss, 2, 10, QChar('0'));
}

} // namespace

WaveformPanel::WaveformPanel(QWidget* parent)
    : QGroupBox(QStringLiteral("音频波形"), parent)
{
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(5, 3, 5, 3);
    layout->setSpacing(2);

    // —— 第一行：文件名 + 放大镜 + 缩放滑块 + 左右平移 + 总时长 ——
    auto* topRow = new QHBoxLayout;
    topRow->setContentsMargins(0, 0, 0, 0);
    topRow->setSpacing(2);

    m_titleLabel = new QLabel(QStringLiteral("—"), this);
    m_titleLabel->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    m_titleLabel->setMinimumWidth(24);
    topRow->addWidget(m_titleLabel, 1);

    auto* zoomIcon = new QLabel(this);
    zoomIcon->setPixmap(magnifierIcon(palette().color(QPalette::WindowText))
                            .pixmap(16, 16));
    zoomIcon->setToolTip(QStringLiteral("波形缩放"));
    zoomIcon->setFixedSize(16, 16);
    topRow->addWidget(zoomIcon, 0);

    m_zoomSlider = new QSlider(Qt::Horizontal, this);
    m_zoomSlider->setRange(0, 1000);
    m_zoomSlider->setValue(0);
    m_zoomSlider->setFixedSize(110, 18);
    m_zoomSlider->setToolTip(QStringLiteral("缩放波形（滚轮同效）"));
    topRow->addWidget(m_zoomSlider, 0);

    // 平移按钮：去掉默认内边距，18px 紧凑尺寸
    const auto makeNavButton = [this](const QString& text, const QString& tip) {
        auto* btn = new QToolButton(this);
        btn->setText(text);
        btn->setToolTip(tip);
        btn->setAutoRaise(true);
        btn->setFixedSize(18, 18);
        btn->setStyleSheet(QStringLiteral(
            "QToolButton { padding: 0px; margin: 0px; }"));
        QFont f = btn->font();
        f.setPointSize(7);
        btn->setFont(f);
        return btn;
    };

    m_scrollLeftBtn = makeNavButton(QStringLiteral("◀"), QStringLiteral("向左平移"));
    topRow->addWidget(m_scrollLeftBtn, 0);

    m_scrollRightBtn = makeNavButton(QStringLiteral("▶"), QStringLiteral("向右平移"));
    topRow->addWidget(m_scrollRightBtn, 0);

    m_durationLabel = new QLabel(formatDuration(0.0), this);
    m_durationLabel->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
    topRow->addWidget(m_durationLabel, 0);

    layout->addLayout(topRow);

    // —— 第二行：波形（内部绘制时间刻度），随面板高度伸展，避免上下留白 ——
    m_waveform = new AudioWaveform(this);
    m_waveform->setMinimumHeight(90);
    m_waveform->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    layout->addWidget(m_waveform, 1);

    connect(m_waveform, &AudioWaveform::seekRequested,
            this, &WaveformPanel::seekRequested);
    connect(m_waveform, &AudioWaveform::viewChanged,
            this, &WaveformPanel::syncViewControls);
    connect(m_zoomSlider, &QSlider::valueChanged,
            this, &WaveformPanel::onZoomSliderChanged);
    connect(m_scrollLeftBtn, &QToolButton::clicked,
            this, &WaveformPanel::scrollViewLeft);
    connect(m_scrollRightBtn, &QToolButton::clicked,
            this, &WaveformPanel::scrollViewRight);

    // 峰值数组跨线程投递需要注册元类型（只注册一次即可，重复注册无副作用）
    qRegisterMetaType<QVector<AudioWaveform::Peak>>("QVector<AudioWaveform::Peak>");

    // 预提取器放在独立线程：文件加载后立即解码音频生成完整峰值，
    // 不依赖播放解码流程，也不阻塞主加载链路。
    m_thread = new QThread(this);
    m_extractor = new WaveformExtractor;
    m_extractor->moveToThread(m_thread);
    connect(m_extractor, &WaveformExtractor::peaksReady,
            this, &WaveformPanel::onPeaksReady);
    connect(m_extractor, &WaveformExtractor::failed,
            this, &WaveformPanel::onExtractFailed);
    connect(m_thread, &QThread::finished, m_extractor, &QObject::deleteLater);
    m_thread->start();

    syncViewControls();
}

WaveformPanel::~WaveformPanel()
{
    // 先让解码循环退出，再回收线程，避免回调访问已销毁的组件
    if (m_extractor)
        m_extractor->cancel();
    if (m_thread) {
        m_thread->quit();
        m_thread->wait();
    }
}

void WaveformPanel::setMediaTitle(const QString& title)
{
    m_titleText = title;
    m_titleLabel->setToolTip(title);
    updateTitleElide();
}

void WaveformPanel::updateTitleElide()
{
    const QString shown = m_titleText.isEmpty()
                              ? QStringLiteral("—")
                              : m_titleLabel->fontMetrics().elidedText(
                                    m_titleText, Qt::ElideMiddle,
                                    std::max(m_titleLabel->width(), 24));
    m_titleLabel->setText(shown);
}

void WaveformPanel::resizeEvent(QResizeEvent* event)
{
    QGroupBox::resizeEvent(event);
    // 先让布局按新宽度重排，再按标签实际宽度重新省略文件名
    if (layout())
        layout()->activate();
    updateTitleElide();
}

void WaveformPanel::setDuration(double seconds)
{
    m_waveform->setDuration(seconds);
    m_durationLabel->setText(formatDuration(seconds));
    syncViewControls();
}

void WaveformPanel::setWaveformHeight(int pixels)
{
    const int h = std::max(40, pixels);
    if (m_waveform->minimumHeight() == h && m_waveform->maximumHeight() == h)
        return;
    m_waveform->setFixedHeight(h);
}

void WaveformPanel::extractFromFile(const QString& path)
{
    if (path.isEmpty())
        return;
    setMediaTitle(QFileInfo(path).fileName());
    // 先自增代次再投递：即使上一个文件的任务还在队列里等待，
    // 它带回的过期代次结果也会被丢弃。
    const quint64 requestId = ++m_requestId;
    m_extracting = true;
    WaveformExtractor* extractor = m_extractor;
    QMetaObject::invokeMethod(extractor, [extractor, path, requestId]() {
        extractor->extract(path, requestId);
    }, Qt::QueuedConnection);
}

void WaveformPanel::reset()
{
    // 代次自增让进行中/排队中的旧任务结果全部作废
    ++m_requestId;
    if (m_extractor)
        m_extractor->cancel();
    m_extracting = false;
    m_preExtracted = false;
    m_waveform->clear();
    setMediaTitle(QString());
    m_durationLabel->setText(formatDuration(0.0));
    syncViewControls();
}

void WaveformPanel::appendPcm(const QByteArray& data, int sampleRate, int channels,
                              double pts, double duration)
{
    if (m_preExtracted)
        return;
    m_waveform->appendPcm(data, sampleRate, channels, pts, duration);
}

void WaveformPanel::setPosition(double seconds)
{
    m_waveform->setPosition(seconds);
}

void WaveformPanel::onPeaksReady(quint64 requestId,
                                 const QVector<AudioWaveform::Peak>& peaks,
                                 double duration)
{
    // 过期结果（已切换素材/已重置）：直接丢弃
    if (requestId != m_requestId)
        return;
    m_extracting = false;
    m_preExtracted = true;
    // peaksPerSecond = 1000.0：WaveformExtractor 使用 1ms 桶
    m_waveform->setPeaks(peaks, duration, 1000.0);
    m_durationLabel->setText(formatDuration(duration));
    qInfo().noquote() << QStringLiteral("[Waveform] 预提取完成: %1 个峰值桶, %2 秒")
                             .arg(peaks.size())
                             .arg(duration, 0, 'f', 2);
    emit peaksReady(peaks.size(), duration);
}

void WaveformPanel::onExtractFailed(quint64 requestId, const QString& reason)
{
    // 过期结果不提示，也不改编当前数据源状态
    if (requestId != m_requestId)
        return;
    m_extracting = false;
    qWarning().noquote() << QStringLiteral("[Waveform] 预提取失败: %1").arg(reason);
    // 预提取失败：m_preExtracted 保持 false，由实时 PCM 路径继续绘制
    emit extractFailed(reason);
}

// ============================================================================
// 视图控制：缩放滑块 + 左右平移（与波形双向同步）
// ============================================================================
void WaveformPanel::onZoomSliderChanged(int value)
{
    const double lo = m_waveform->fitPixelsPerSecond();
    if (lo <= 0.0)
        return;
    const double hi = std::max(kZoomMaxPixelsPerSecond, lo * 10.0);

    const int w = m_waveform->width();
    const double oldPps = m_waveform->pixelsPerSecond();
    // 以视口中心为基准缩放，避免缩放时内容整体跑向左边
    const double centerSec = m_waveform->offsetSeconds()
                             + (w > 0 && oldPps > 0.0 ? double(w) / oldPps / 2.0 : 0.0);

    const double pps = lo * std::pow(hi / lo, double(value) / 1000.0);
    m_waveform->setPixelsPerSecond(pps);
    if (w > 0 && pps > 0.0)
        m_waveform->setOffsetSeconds(centerSec - double(w) / pps / 2.0);
}

void WaveformPanel::syncViewControls()
{
    const double fit = m_waveform->fitPixelsPerSecond();
    const double duration = m_waveform->durationSeconds();
    const int w = m_waveform->width();
    const bool valid = fit > 0.0 && duration > 0.0 && w > 0;

    m_zoomSlider->setEnabled(valid);
    m_scrollLeftBtn->setEnabled(false);
    m_scrollRightBtn->setEnabled(false);
    if (!valid) {
        QSignalBlocker blocker(m_zoomSlider);
        m_zoomSlider->setValue(0);
        return;
    }

    const double lo = fit;
    const double hi = std::max(kZoomMaxPixelsPerSecond, lo * 10.0);
    const double pps = std::clamp(m_waveform->pixelsPerSecond(), lo, hi);
    const int value = int(std::lround(1000.0 * std::log(pps / lo) / std::log(hi / lo)));
    {
        // 回写滑块时不触发 onZoomSliderChanged，避免递归
        QSignalBlocker blocker(m_zoomSlider);
        m_zoomSlider->setValue(std::clamp(value, 0, 1000));
    }

    const double visibleSec = double(w) / std::max(pps, 1e-9);
    const double offset = m_waveform->offsetSeconds();
    m_scrollLeftBtn->setEnabled(offset > 0.001);
    m_scrollRightBtn->setEnabled(offset + visibleSec < duration - 0.001);
}

void WaveformPanel::scrollViewLeft()
{
    scrollView(-1);
}

void WaveformPanel::scrollViewRight()
{
    scrollView(1);
}

void WaveformPanel::scrollView(int direction)
{
    const double pps = m_waveform->pixelsPerSecond();
    if (pps <= 0.0)
        return;
    // 每次平移半个视口
    const double step = double(m_waveform->width()) / pps * 0.5;
    m_waveform->setOffsetSeconds(m_waveform->offsetSeconds() + direction * step);
}
