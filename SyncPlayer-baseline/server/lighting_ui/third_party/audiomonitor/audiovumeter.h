#pragma once

#include <QColor>
#include <QWidget>
#include <QVector>

#include "levelmeter.h"

// 立体声音频电平表（VU Meter）：
//   - 左右声道两列竖直 LED 条（从下往上填）
//   - 绿(-60~-12dB) → 黄(-12~-6dB) → 红(-6~0dB) 三段渐变
//   - 带峰值保持线（holdPeak 可配置衰减速率）
//   - 内部算法全部复用 LevelMeter::computeChannel / smooth / holdPeak
class AudioVuMeter : public QWidget
{
    Q_OBJECT
    Q_PROPERTY(QColor backgroundColor READ backgroundColor WRITE setBackgroundColor)
    Q_PROPERTY(QColor columnColor READ columnColor WRITE setColumnColor)
    Q_PROPERTY(QColor offLedColor READ offLedColor WRITE setOffLedColor)
    Q_PROPERTY(QColor peakColor READ peakColor WRITE setPeakColor)
    Q_PROPERTY(QColor labelColor READ labelColor WRITE setLabelColor)
    Q_PROPERTY(QColor numberColor READ numberColor WRITE setNumberColor)
public:
    explicit AudioVuMeter(QWidget* parent = nullptr);

    // 写入交错 int16 PCM 样本；channels=1 时电平复制到 L/R 两列
    void writePcm(const QByteArray& data, int channels);

    void clear();

    // 暴露内部 L/R 状态，供 AudioMonitor 等复合组件读取电平数值
    const ChannelLevel& channelL() const { return m_chL; }
    const ChannelLevel& channelR() const { return m_chR; }

    QColor backgroundColor() const { return m_background; }
    void setBackgroundColor(const QColor& color);
    QColor columnColor() const { return m_column; }
    void setColumnColor(const QColor& color);
    QColor offLedColor() const { return m_offLed; }
    void setOffLedColor(const QColor& color);
    QColor peakColor() const { return m_peak; }
    void setPeakColor(const QColor& color);
    QColor labelColor() const { return m_label; }
    void setLabelColor(const QColor& color);
    QColor numberColor() const { return m_number; }
    void setNumberColor(const QColor& color);

    QSize minimumSizeHint() const override;

protected:
    void paintEvent(QPaintEvent*) override;

private:
    // L/R 当前状态（线性幅度 0..1，LevelMeter 统一归一化）
    ChannelLevel m_chL;
    ChannelLevel m_chR;

    // 内部累积缓冲（交错 int16）
    QVector<int16_t> m_buffer;
    int m_channels = 2;

    // 参数（与 LevelMeter 默认值对齐）
    static constexpr std::size_t FRAME_SIZE = 256;     // 每帧 256 样本，反应更快
    static constexpr double ATTACK   = 0.55;
    static constexpr double RELEASE  = 0.18;
    static constexpr double PEAK_DECAY = 0.012;        // 每帧衰减 1.2%
    static constexpr double DB_FLOOR = -60.0;

    QColor m_background;
    QColor m_column;
    QColor m_offLed;
    QColor m_peak;
    QColor m_label;
    QColor m_number;

    void processFrame();
};
