#pragma once

#include <QObject>
#include <QString>
#include <QVector>
#include <atomic>

#include "audiowaveform.h"

// 音频波形预提取器：在文件加载阶段、播放解码启动前，
// 单独打开媒体文件并仅解码音频流，按 10ms 时间桶计算归一化 min/max 峰值。
// 运行于独立工作线程，不阻塞主加载链路；仅适用于本地文件（设备/网络流不预提取）。
class WaveformExtractor : public QObject
{
    Q_OBJECT
public:
    explicit WaveformExtractor(QObject* parent = nullptr);

public slots:
    // 启动提取：在工作线程中执行 FFmpeg 音频解码与峰值计算。
    // requestId 由调用方按请求递增，结果原样带回，供调用方丢弃过期结果。
    void extract(const QString& filePath, quint64 requestId);
    // 取消正在进行的提取（切换素材时调用）
    void cancel();

signals:
    // 提取完成：peaks 为按时间顺序排列的峰值桶，duration 为媒体总时长（秒）
    void peaksReady(quint64 requestId, const QVector<AudioWaveform::Peak>& peaks,
                    double duration);
    // 提取失败或无音频流
    void failed(quint64 requestId, const QString& reason);

private:
    std::atomic<bool> m_cancelled{false};
};
