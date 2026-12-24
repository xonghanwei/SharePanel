#pragma once

#include <QColor>
#include <QWidget>
#include <QVector>

#include <memory>

#include "levelmeter.h"

// 基于 LevelMeter 核心的 FFT 频谱柱 Qt 组件：
//   - 内部持有 LevelMeter（纯算法核心，FFT + 对数频带 + 包络 + peak hold）
//   - 接收交错 int16 PCM → 混合为单声道 → 50% 重叠滑动窗口喂给 LevelMeter
//   - 频带划分 / attack / release / peakDecay / dbFloor 全部构造可调
//   - 颜色：青蓝 → 青绿 → 黄绿 → 黄 → 红（5 段线性插值）
class SpectrumAnalyzer : public QWidget
{
    Q_OBJECT
    Q_PROPERTY(QColor backgroundColor READ backgroundColor WRITE setBackgroundColor)
    Q_PROPERTY(QColor barBackgroundColor READ barBackgroundColor WRITE setBarBackgroundColor)
    Q_PROPERTY(QColor peakColor READ peakColor WRITE setPeakColor)
public:
    explicit SpectrumAnalyzer(std::size_t fftSize = 1024,
                              std::size_t bandCount = 32,
                              double fMin = 20.0,
                              double fMax = 16000.0,
                              QWidget* parent = nullptr);
    ~SpectrumAnalyzer() override;

    // 写入交错 int16 PCM；channels=1 时单声道直接用
    void writePcm(const QByteArray& data, int channels, int sampleRate);
    void clear();

    QColor backgroundColor() const { return m_background; }
    void setBackgroundColor(const QColor& color);
    QColor barBackgroundColor() const { return m_barBackground; }
    void setBarBackgroundColor(const QColor& color);
    QColor peakColor() const { return m_peak; }
    void setPeakColor(const QColor& color);

    QSize minimumSizeHint() const override;

protected:
    void paintEvent(QPaintEvent*) override;

private:
    // 一个 LevelMeter 对应一个声道（频谱柱我们用 L+R 混音的单声道）
    std::unique_ptr<LevelMeter> m_meter;

    // PCM 缓冲（累积交错 int16 样本，混合后喂给 LevelMeter）
    QVector<int16_t> m_buffer;
    int m_sampleRate = 44100;
    int m_channels   = 2;

    std::size_t m_fftSize;
    std::size_t m_hop;   // 50% 重叠步长

    QColor m_background;
    QColor m_barBackground;
    QColor m_peak;

    void processFrames();
};
