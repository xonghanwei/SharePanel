#pragma once

#include <QWidget>

class SpectrumAnalyzer;
class AudioVuMeter;
class AudioInfoPanel;

// AudioMonitor —— 三合一音频监控组合组件
//
//   左：SpectrumAnalyzer（FFT 频谱柱，独立组件）
//   中：AudioInfoPanel  （采样率/声道/LR电平/LR峰值，独立组件）
//   右：AudioVuMeter   （L/R LED 块 VU 表，独立组件）
//
//   只负责把 PCM 流同时喂给三个子组件，不需要知道它们怎么画。
class AudioMonitor : public QWidget
{
    Q_OBJECT
public:
    explicit AudioMonitor(QWidget* parent = nullptr);

    void writePcm(const QByteArray& data, int channels, int sampleRate);
    void clear();

    SpectrumAnalyzer* spectrum() const { return m_spectrum; }
    AudioVuMeter* vu() const { return m_vu; }
    AudioInfoPanel* info() const { return m_info; }

    QSize minimumSizeHint() const override;

private:
    SpectrumAnalyzer* m_spectrum = nullptr;
    AudioInfoPanel*   m_info     = nullptr;
    AudioVuMeter*     m_vu       = nullptr;
};
