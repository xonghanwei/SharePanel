#pragma once

#include <QColor>
#include <QImage>
#include <QPixmap>
#include <QSlider>
#include <QString>
#include <QWidget>

namespace syncplayer::lighting_ui {

// 录制页视频预览：只负责画 MediaPlayer 送来的帧，不持有播放器。
class VideoPreviewWidget final : public QWidget {
    Q_OBJECT

public:
    explicit VideoPreviewWidget(QWidget* parent = nullptr);

    void setFrame(const QImage& frame);
    void clearFrame();
    // 无帧时居中显示的文字（例如“已加载素材，点击预览播放”）。
    void setPlaceholderText(const QString& text);

    QSize minimumSizeHint() const override;

protected:
    void paintEvent(QPaintEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;

private:
    QImage frame_;
    // 缓存按当前窗口尺寸缩放后的画面：4K 素材每帧全尺寸平滑缩放会拖垮预览。
    QPixmap display_;
    QSize displayTarget_;
    QString placeholder_;
};

// 录制进度条：在普通 QSlider 上叠加起播点 / 结束点标记与选中区间。
class SegmentSlider final : public QSlider {
    Q_OBJECT
    Q_PROPERTY(QColor startMarkerColor READ startMarkerColor WRITE setStartMarkerColor)
    Q_PROPERTY(QColor endMarkerColor READ endMarkerColor WRITE setEndMarkerColor)
    Q_PROPERTY(QColor bandColor READ bandColor WRITE setBandColor)
    // 已播放进度颜色：与选区高亮分开，手柄进入区间后用手柄左侧这段表示进度
    Q_PROPERTY(QColor progressColor READ progressColor WRITE setProgressColor)
    // 开关：手柄落在起播点之前/结束点之后（禁止区）时，不画高亮带并把灰手画成灰色
    Q_PROPERTY(bool forbiddenZoneGray READ forbiddenZoneGray WRITE setForbiddenZoneGray)

public:
    explicit SegmentSlider(QWidget* parent = nullptr);

    void setSegment(int startMs, int endMs);

    QColor startMarkerColor() const { return startMarkerColor_; }
    void setStartMarkerColor(const QColor& color);
    QColor endMarkerColor() const { return endMarkerColor_; }
    void setEndMarkerColor(const QColor& color);
    QColor bandColor() const { return bandColor_; }
    void setBandColor(const QColor& color);
    QColor progressColor() const { return progressColor_; }
    void setProgressColor(const QColor& color);
    bool forbiddenZoneGray() const { return forbiddenZoneGray_; }
    void setForbiddenZoneGray(bool enabled);

    QSize sizeHint() const override;

protected:
    void paintEvent(QPaintEvent* event) override;

private:
    int startMs_ = 0;
    int endMs_ = 0;
    QColor startMarkerColor_;
    QColor endMarkerColor_;
    QColor bandColor_;
    QColor progressColor_;
    bool forbiddenZoneGray_ = true;
};

} // namespace syncplayer::lighting_ui
