#pragma once

#include <QByteArray>
#include <QList>
#include <QString>
#include <QVector>
#include <QWidget>

#include "GlobalClockWallClock.h"

class QLabel;
class QLineEdit;
class QPushButton;
class QSlider;
class QToolButton;
class QTimer;
class QComboBox;
class QSpinBox;
class MediaContainer;
class AudioMonitor;
class WaveformPanel;

struct ArtNetSdk;

namespace syncplayer::lighting_ui {

class ArtNetInput;
class DmxSerialInput;
class SegmentSlider;
class VideoPreviewWidget;

// 服务端灯光录制页：只支持视频参考源。
// 选择视频素材 → 探测帧率 → 设定起播/结束点 → 预览 → 开始/停止 → 帧数/时长。
// 文件直接写入灯光库目录 files/，不入注册表、不建关联。
class RecordPage final : public QWidget {
    Q_OBJECT

public:
    explicit RecordPage(QString lightingDirectory, QWidget* parent = nullptr);
    ~RecordPage() override;

    // 当前加载的视频素材路径与帧率；录制完成后用于自动建立灯光关联。
    QString videoPath() const { return videoPath_; }
    int videoFrameRateX100() const { return frameRateX100_; }

signals:
    // timecodeOffsetUs：本次录制区间在素材里的起播时间，建立灯光条目时写入。
    void recordingSaved(const QString& filePath, qint64 timecodeOffsetUs);
    void statusMessage(const QString& text);

private slots:
    void chooseVideo();
    void chooseOutput();
    void toggleRecording();
    void togglePreview();
    void setStartAtCurrent();
    void setEndAtCurrent();
    void onSliderMoved(int valueMs);
    void onSliderReleased();
    void onTick();

private:
    bool loadVideo(const QString& filePath, QString* detail);
    bool startRecording(QString* detail);
    void stopRecording(bool ok, const QString& detail);
    bool writeFrame(int frameIndex, QString* detail);
    qint64 timestampForFrame(int frameRateX100, qint64 frameIndex) const;
    QList<int> parseUniverses(QString* detail) const;
    void updatePositionUi(qint64 positionMs);
    void updateSegmentFromFrames();
    void updateSegmentLabel();
    void clearSegmentState();
    int frameForTimeMs(qint64 ms) const;
    void updateUi();
    // 音频波形：按整段素材分桶累积峰值，播放/录制时用真实 PCM 填充。
    // keepExtractedPeaks=true 时保留已完成的整段预提取波形（预览/录制不重算）
    void resetWaveform(bool keepExtractedPeaks = false);
    // 按当前音量/静音状态刷新喇叭图标
    void updateVolumeIcon();
    void pushAudioSamples(const QByteArray& data, int sampleRate, int channels,
                          double pts, double duration);
    // 输入模式切换：Art-Net 与 DMX512 各自的参数面板互斥显示。
    void updateInputModeUi();
    // 转发模式切换：不转发 / Art-Net / DMX512 串口。
    void updateForwardModeUi();
    // 当前录制使用的 Universe 列表：Art-Net 读列表，DMX512 读单 Universe。
    QList<int> recordUniverses() const;

    QString lightingDirectory_;
    GlobalClockWallClock wallClock_;
    MediaContainer* player_ = nullptr;
    ArtNetInput* input_ = nullptr;
    DmxSerialInput* dmxInput_ = nullptr;
    bool dmxInputActive_ = false;
    // 每个素材只记录一次“已收到音频 PCM”，避免刷屏
    bool audioPacketLogged_ = false;
    QTimer* tickTimer_ = nullptr;
    ArtNetSdk* sdk_ = nullptr;

    QLineEdit* videoEdit_ = nullptr;
    QLabel* videoInfoLabel_ = nullptr;
    QLineEdit* outputEdit_ = nullptr;
    QLineEdit* universeEdit_ = nullptr;
    QComboBox* inputModeCombo_ = nullptr;
    QWidget* artNetParams_ = nullptr;
    QWidget* dmxParams_ = nullptr;
    QLineEdit* bindAddressEdit_ = nullptr;
    QSpinBox* portSpin_ = nullptr;
    QLineEdit* dmxPortEdit_ = nullptr;
    QSpinBox* dmxBaudSpin_ = nullptr;
    QSpinBox* dmxUniverseSpin_ = nullptr;
    QComboBox* forwardModeCombo_ = nullptr;
    QWidget* artNetForwardParams_ = nullptr;
    QWidget* dmxForwardParams_ = nullptr;
    QLineEdit* forwardIpEdit_ = nullptr;
    QSpinBox* forwardPortSpin_ = nullptr;
    QLineEdit* forwardDmxPortEdit_ = nullptr;
    QSpinBox* forwardDmxBaudSpin_ = nullptr;
    QSpinBox* forwardDmxUniverseSpin_ = nullptr;
    bool forwarding_ = false;
    QPushButton* videoButton_ = nullptr;
    QPushButton* outputButton_ = nullptr;
    QPushButton* previewButton_ = nullptr;
    QPushButton* recordButton_ = nullptr;
    QPushButton* markStartButton_ = nullptr;
    QPushButton* markEndButton_ = nullptr;
    QLabel* statsLabel_ = nullptr;
    QLabel* statusLabel_ = nullptr;
    QLabel* segmentLabel_ = nullptr;
    SegmentSlider* progressSlider_ = nullptr;
    QToolButton* muteButton_ = nullptr;
    QSlider* volumeSlider_ = nullptr;
    VideoPreviewWidget* preview_ = nullptr;
    WaveformPanel* waveform_ = nullptr;
    AudioMonitor* levelMonitor_ = nullptr;

    QString videoPath_;
    int frameRateX100_ = 0;
    int lastFrame_ = -1;
    bool recording_ = false;
    bool previewing_ = false;
    bool armFirstFrame_ = false;
    bool sliderDragging_ = false;
    double mediaDurationSeconds_ = 0.0;
    qint64 mediaDurationMs_ = 0;
    qint64 currentPositionMs_ = 0;
    int totalFrames_ = 0;
    int startFrame_ = 0;
    int endFrame_ = 0;
    qint64 segmentStartUs_ = 0;
    qint64 segmentEndUs_ = 0;
};

} // namespace syncplayer::lighting_ui
