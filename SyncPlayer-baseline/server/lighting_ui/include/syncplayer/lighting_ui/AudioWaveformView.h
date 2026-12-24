// AudioWaveformView.h — 音频波形显示（峰值柱 + 播放进度线）
//
// 复用自 Light_Artnet_Record/tests/ui/demos/AudioWaveformView.{h,cpp}。
// 原组件依赖仅 Qt Widgets；此处唯一改动是把原先写死的颜色改成 QSS 可注入的
// qproperty-*，以便跟随 SyncPlayer 当前皮肤。
#pragma once

#include <QColor>
#include <QString>
#include <QVector>
#include <QWidget>

class AudioWaveformView : public QWidget {
    Q_OBJECT
    Q_PROPERTY(QColor backgroundColor READ backgroundColor WRITE setBackgroundColor)
    Q_PROPERTY(QColor gridColor READ gridColor WRITE setGridColor)
    Q_PROPERTY(QColor waveColor READ waveColor WRITE setWaveColor)
    Q_PROPERTY(QColor playedColor READ playedColor WRITE setPlayedColor)
    Q_PROPERTY(QColor playheadColor READ playheadColor WRITE setPlayheadColor)
    Q_PROPERTY(QColor hintColor READ hintColor WRITE setHintColor)

public:
    explicit AudioWaveformView(QWidget* parent = nullptr);

    // 设置归一化峰值（0..1），每项对应文件中的一段采样
    void setPeaks(const QVector<float>& peaks);
    void clearPeaks();
    bool hasPeaks() const { return !m_peaks.isEmpty(); }

    void setDurationMs(qint64 ms);
    void setPositionMs(qint64 ms);
    qint64 positionMs() const { return m_posMs; }

    // 无波形数据时居中显示的提示文字
    void setHintText(const QString& text);

    QColor backgroundColor() const { return m_background; }
    void setBackgroundColor(const QColor& color);
    QColor gridColor() const { return m_grid; }
    void setGridColor(const QColor& color);
    QColor waveColor() const { return m_wave; }
    void setWaveColor(const QColor& color);
    QColor playedColor() const { return m_played; }
    void setPlayedColor(const QColor& color);
    QColor playheadColor() const { return m_playhead; }
    void setPlayheadColor(const QColor& color);
    QColor hintColor() const { return m_hintColor; }
    void setHintColor(const QColor& color);

    QSize sizeHint() const override { return QSize(640, 90); }
    QSize minimumSizeHint() const override { return QSize(240, 60); }

signals:
    // 用户在波形上点击/拖动要求定位（毫秒）
    void seekRequested(qint64 ms);

protected:
    void paintEvent(QPaintEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    void leaveEvent(QEvent* event) override;

private:
    QRectF waveRect() const;
    void seekToX(int x);

    QVector<float> m_peaks;
    qint64 m_posMs = 0;
    qint64 m_durMs = 0;
    QString m_hint;
    bool m_dragging = false;
    bool m_hover = false;

    QColor m_background;
    QColor m_grid;
    QColor m_wave;
    QColor m_played;
    QColor m_playhead;
    QColor m_hintColor;
};
