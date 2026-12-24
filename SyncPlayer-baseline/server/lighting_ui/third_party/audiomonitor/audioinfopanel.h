#pragma once

#include <QColor>
#include <QWidget>

#include "levelmeter.h"

// AudioInfoPanel —— 独立音频参数文本面板
//
//   显示采样率 / 声道数 / L声道电平与峰值 / R声道电平与峰值
//
//   不处理 PCM 流，外部通过 setAudioInfo() 传入当前状态。
//   电平/峰值直接用 LevelMeter::ChannelLevel 暴露的 rmsSmoothed / peakHeld
//   数值（0..1 归一化 ratio），面板内部反算 dBFS 显示。
class AudioInfoPanel : public QWidget
{
    Q_OBJECT
    Q_PROPERTY(QColor backgroundColor READ backgroundColor WRITE setBackgroundColor)
    Q_PROPERTY(QColor borderColor READ borderColor WRITE setBorderColor)
    Q_PROPERTY(QColor labelColor READ labelColor WRITE setLabelColor)
    Q_PROPERTY(QColor valueColor READ valueColor WRITE setValueColor)
    Q_PROPERTY(QColor peakValueColor READ peakValueColor WRITE setPeakValueColor)
    Q_PROPERTY(QColor separatorColor READ separatorColor WRITE setSeparatorColor)
public:
    explicit AudioInfoPanel(QWidget* parent = nullptr);

    // 设置当前音频状态（每次 writePcm 后由 AudioMonitor 等外部组件调用）
    void setAudioInfo(int sampleRate, int channels,
                      const ChannelLevel& chL, const ChannelLevel& chR);

    QColor backgroundColor() const { return m_background; }
    void setBackgroundColor(const QColor& color);
    QColor borderColor() const { return m_border; }
    void setBorderColor(const QColor& color);
    QColor labelColor() const { return m_label; }
    void setLabelColor(const QColor& color);
    QColor valueColor() const { return m_value; }
    void setValueColor(const QColor& color);
    QColor peakValueColor() const { return m_peakValue; }
    void setPeakValueColor(const QColor& color);
    QColor separatorColor() const { return m_separator; }
    void setSeparatorColor(const QColor& color);

    QSize minimumSizeHint() const override;
    int heightForWidth(int w) const override;

protected:
    void paintEvent(QPaintEvent*) override;

private:
    int m_sampleRate = 0;
    int m_channels   = 0;
    ChannelLevel m_chL;
    ChannelLevel m_chR;

    QColor m_background;
    QColor m_border;
    QColor m_label;
    QColor m_value;
    QColor m_peakValue;
    QColor m_separator;
};
