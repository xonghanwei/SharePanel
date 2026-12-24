#pragma once

#include <QGroupBox>
#include <QVector>

#include "audiowaveform.h"

class QLabel;
class QSlider;
class QThread;
class QToolButton;
class WaveformExtractor;

// 音频波形基础组件：文件名 + 总时长 + 时间刻度波形 + 缩放滑块 + 左右平移。
// 与主窗口业务解耦：外部只负责把"时长/文件路径/播放位置/PCM"喂进来，
// 组件自己管理预提取线程、数据来源切换与视图缩放。
class WaveformPanel : public QGroupBox
{
    Q_OBJECT
public:
    explicit WaveformPanel(QWidget* parent = nullptr);
    ~WaveformPanel() override;

    AudioWaveform* waveform() const { return m_waveform; }

    // 显示的文件名（取不到时显示占位符）
    void setMediaTitle(const QString& title);
    // 设置总时长（秒），同时更新时长标签与缩放范围
    void setDuration(double seconds);
    // 波形区域高度（随宿主面板高度按比例调整）
    void setWaveformHeight(int pixels);
    // 启动后台预提取（本地文件），完成后整段峰值一次性替换波形
    void extractFromFile(const QString& path);
    // 是否已经拿到整段预提取峰值（此时波形是完整静态图，不随播放增量绘制）
    bool hasPreExtractedPeaks() const { return m_preExtracted; }
    // 后台预提取是否仍在进行（此时不应因为开始预览而取消它）
    bool isExtracting() const { return m_extracting; }
    // 取消进行中的预提取并清空波形（切换素材时）
    void reset();
    // 实时播放 PCM 追加（设备/网络流，或预提取完成前的过渡显示）
    void appendPcm(const QByteArray& data, int sampleRate, int channels,
                   double pts, double duration);
    // 播放位置指针（秒）
    void setPosition(double seconds);

signals:
    // 用户点击/拖动波形请求跳转
    void seekRequested(double seconds);
    // 预提取完成：peakCount 个时间桶、duration 秒
    void peaksReady(int peakCount, double duration);
    // 预提取失败（此时回退实时 PCM 绘制）
    void extractFailed(const QString& reason);

protected:
    void resizeEvent(QResizeEvent* event) override;

private slots:
    void onPeaksReady(quint64 requestId, const QVector<AudioWaveform::Peak>& peaks,
                      double duration);
    void onExtractFailed(quint64 requestId, const QString& reason);
    // 缩放滑块 ↔ 波形视图单向驱动
    void onZoomSliderChanged(int value);
    // 波形视图变化（滚轮/拖动/尺寸变化）→ 回写滑块与平移按钮状态
    void syncViewControls();
    void scrollViewLeft();
    void scrollViewRight();

private:
    void scrollView(int direction);
    // 按标签当前宽度重新省略文件名（中间省略，完整名走 ToolTip）
    void updateTitleElide();

    AudioWaveform* m_waveform = nullptr;
    QLabel* m_titleLabel = nullptr;
    QLabel* m_durationLabel = nullptr;
    QString m_titleText;
    QSlider* m_zoomSlider = nullptr;
    QToolButton* m_scrollLeftBtn = nullptr;
    QToolButton* m_scrollRightBtn = nullptr;

    QThread* m_thread = nullptr;
    WaveformExtractor* m_extractor = nullptr;
    // 请求代次：每次提取/清空自增，只接受最新代次的结果，
    // 避免切素材时旧任务迟到的峰值覆盖新素材。
    quint64 m_requestId = 0;
    // 预提取已完成：实时 PCM 不再写入，避免与整段峰值叠加
    bool m_preExtracted = false;
    bool m_extracting = false;
};
