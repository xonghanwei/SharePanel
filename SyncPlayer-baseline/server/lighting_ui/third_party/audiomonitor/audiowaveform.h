#pragma once

#include <QColor>
#include <QWidget>
#include <QVector>

// AudioWaveform —— Audacity 同款音频波形可视化组件
//
// 核心算法：min-max 聚合（与参考项目 waveform_cpp 同源）。
// 存储细粒度峰值桶（默认 1ms），渲染时按当前视口像素列数做区间聚合，
// 保证任意缩放级别下都是"一像素列一个 [min, max]"，永不丢失瞬态峰值。
//
// 两种填充模式：
//   1) appendPcm() —— 实时播放路径，边播边累计 1ms 峰值桶
//   2) setPeaks()  —— 文件预解码路径，一次性灌入完整峰值数组
//      (WaveformExtractor 配合：按 1ms 桶预解码整文件)
//
// 纯 QWidget，零外部依赖，可单独丢进任意窗口。
class AudioWaveform : public QWidget
{
    Q_OBJECT
    Q_PROPERTY(QColor backgroundColor READ backgroundColor WRITE setBackgroundColor)
    Q_PROPERTY(QColor gridColor READ gridColor WRITE setGridColor)
    Q_PROPERTY(QColor labelColor READ labelColor WRITE setLabelColor)
    Q_PROPERTY(QColor playheadColor READ playheadColor WRITE setPlayheadColor)
    Q_PROPERTY(QColor hintColor READ hintColor WRITE setHintColor)
public:
    // 单个时间桶的峰值（归一化到 [-1, 1]），与参考项目 WavePeak 同源
    struct Peak {
        float min = 0.0f;  // 负向峰值
        float max = 0.0f;  // 正向峰值
    };

    // 立体声分栏模式（默认自动：多声道音频 = 分栏，单声道 = 居中）
    enum class ChannelMode { Auto, Mixed, SplitStereo };

    explicit AudioWaveform(QWidget* parent = nullptr);

    // 实时追加一段 PCM（S16 交错）
    void appendPcm(const QByteArray& data, int sampleRate, int channels,
                   double pts, double duration);
    // 一次性设置预提取的完整峰值数组（WaveformExtractor 配合）
    // 传入 peaks_per_sec = peaks.size() / duration，用于桶尺寸推断
    void setPeaks(const QVector<Peak>& peaks, double duration,
                  double peaksPerSecond = 1000.0);
    // 设置总时长（秒）
    void setDuration(double seconds);
    // 设置当前播放位置（秒），驱动红色指针
    void setPosition(double seconds);
    // 清空
    void clear();

    QColor backgroundColor() const { return m_background; }
    void setBackgroundColor(const QColor& color);
    QColor gridColor() const { return m_grid; }
    void setGridColor(const QColor& color);
    QColor labelColor() const { return m_label; }
    void setLabelColor(const QColor& color);
    QColor playheadColor() const { return m_playhead; }
    void setPlayheadColor(const QColor& color);
    QColor hintColor() const { return m_hint; }
    void setHintColor(const QColor& color);

    // 立体声模式设置
    void setChannelMode(ChannelMode m) { m_channelMode = m; update(); }

    double pixelsPerSecond() const { return m_pixelsPerSecond; }
    double offsetSeconds()   const { return m_offsetSec; }
    double durationSeconds() const { return m_durationSec; }

    // 视图控制（供外部缩放滑块 / 左右平移按钮使用）
    void setPixelsPerSecond(double pps);
    void setOffsetSeconds(double seconds);
    // 整段铺满所需的 px/s（时长或宽度无效时返回 0）
    double fitPixelsPerSecond() const;

signals:
    // 点击波形请求跳转到指定时间（秒）
    void seekRequested(double seconds);
    // 缩放或平移发生变化（滚轮缩放、拖动平移、外部调用、尺寸变化）
    void viewChanged();

protected:
    void paintEvent(QPaintEvent* event) override;
    void wheelEvent(QWheelEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    void showEvent(QShowEvent* event) override;

private:
    double timeAtX(int x) const;
    int xAtTime(double t) const;
    void clampOffset();
    void fitToView();

    // 从源 peaks 中按时间区间聚合出 N 列峰值（Audacity computePeaksRange 同款）
    QVector<Peak> computePeaksRange(double tStart, double tEnd, int columns) const;

    // 源峰值存储（细粒度桶，默认 1ms 一桶）
    QVector<Peak> m_peaks;
    double m_peaksPerSec = 1000.0;  // 源桶密度（每秒多少个 peak）
    double m_durationSec = 0.0;
    double m_positionSec = 0.0;
    double m_pixelsPerSecond = 100.0;
    double m_offsetSec = 0.0;
    ChannelMode m_channelMode = ChannelMode::Auto;
    // 整段峰值绝对值上限（0..1），用于自动增益，让低声压素材也能铺满波形区
    float m_peakAbsMax = 0.0f;

    bool   m_dragging = false;
    QPoint m_lastMousePos;
    double m_dragStartOffset = 0.0;

    QColor m_background;
    QColor m_grid;
    QColor m_label;
    QColor m_playhead;
    QColor m_hint;
};
