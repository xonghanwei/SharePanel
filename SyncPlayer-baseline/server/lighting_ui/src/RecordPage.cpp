#include "syncplayer/lighting_ui/RecordPage.h"

#include <QComboBox>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QFrame>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QSlider>
#include <QSpinBox>
#include <QStyle>
#include <QTimer>
#include <QToolButton>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

#include "mediacontainer.h"
#include "mediasource.h"
#include "logger.h"

#include "syncplayer/lighting_ui/ArtNetInput.h"
#include "syncplayer/lighting_ui/DmxSerialInput.h"
#include "syncplayer/lighting_ui/MediaMonitorWidgets.h"

#include "audiomonitor.h"
#include "waveformpanel.h"

#if defined(SP_HAVE_ARTNET_SDK)
#  include <ArtNetSdk.h>
#endif

namespace syncplayer::lighting_ui {
namespace {

constexpr int kDmxChannels = 512;
constexpr int kMaxCatchUpFrames = 240;

int rawFrameRate(int frameRateX100)
{
    switch (frameRateX100) {
    case 2400:
        return 24;
    case 2500:
        return 25;
    case 2997:
        return 2997;
    case 3000:
        return 30;
    case 6000:
        return 60;
    default:
        return 30;
    }
}

int normalizeFrameRateX100(double fps)
{
    if (fps <= 0.0) {
        return 0;
    }
    const int value = static_cast<int>(std::lround(fps * 100.0));
    const int candidates[] = {2400, 2500, 2997, 3000, 6000};
    int best = 0;
    int bestDiff = 0x7FFFFFFF;
    for (const int candidate : candidates) {
        const int diff = std::abs(candidate - value);
        if (diff < bestDiff) {
            bestDiff = diff;
            best = candidate;
        }
    }
    return bestDiff <= 1 ? best : 0;
}

QString formatTimeMs(qint64 ms)
{
    ms = std::max<qint64>(0, ms);
    const qint64 totalSeconds = ms / 1000;
    const qint64 millis = ms % 1000;
    return QStringLiteral("%1:%2:%3.%4")
        .arg(totalSeconds / 3600, 2, 10, QLatin1Char('0'))
        .arg((totalSeconds / 60) % 60, 2, 10, QLatin1Char('0'))
        .arg(totalSeconds % 60, 2, 10, QLatin1Char('0'))
        .arg(millis, 3, 10, QLatin1Char('0'));
}

} // namespace

RecordPage::RecordPage(QString lightingDirectory, QWidget* parent)
    : QWidget(parent)
    , lightingDirectory_(std::move(lightingDirectory))
    , player_(new MediaContainer(wallClock_, this))
    , input_(new ArtNetInput(this))
    , tickTimer_(new QTimer(this))
{
    setObjectName(QStringLiteral("RecordPage"));
    setAttribute(Qt::WA_StyledBackground, true);

    tickTimer_->setTimerType(Qt::PreciseTimer);
    connect(tickTimer_, &QTimer::timeout, this, &RecordPage::onTick);
    connect(player_, &MediaContainer::finished, this, [this] {
        if (recording_) {
            // 录制覆盖整段素材：素材提前结束时补齐剩余帧（区间外补黑场）后正常收尾。
            for (int frame = lastFrame_ + 1; frame < totalFrames_; ++frame) {
                QString error;
                if (!writeFrame(frame, &error)) {
                    stopRecording(false, error);
                    return;
                }
                lastFrame_ = frame;
            }
            stopRecording(true, QString());
            return;
        }
        if (armFirstFrame_) {
            armFirstFrame_ = false;
            statusLabel_->setText(
                QStringLiteral("已加载素材，但未能取到首帧；点击“预览播放”查看。"));
            updateUi();
            return;
        }
        previewing_ = false;
        statusLabel_->setText(QStringLiteral("预览结束，可以开始录制。"));
        updateUi();
    });

    // 内容较长（播放器 + 录制/输入/转发），放进滚动区，避免窗口变小时底部控件被裁掉。
    auto* outer = new QVBoxLayout(this);
    outer->setContentsMargins(0, 0, 0, 0);
    auto* scroll = new QScrollArea(this);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    // 视图口默认用调色板 Base 填充（浅色），这里改为透明，露出外层深色背景。
    scroll->setStyleSheet(QStringLiteral(
        "QScrollArea { background: transparent; border: none; }"
        "QScrollArea > QWidget > QWidget { background: transparent; }"));
    scroll->viewport()->setAutoFillBackground(false);
    auto* content = new QWidget(scroll);
    content->setAutoFillBackground(false);
    auto* layout = new QVBoxLayout(content);
    layout->setContentsMargins(6, 6, 6, 6);
    layout->setSpacing(6);

    // 分组 1：播放器（素材选择、预览、波形/电平监控、播放控制）。
    auto* playerGroup = new QGroupBox(QStringLiteral("播放器"), this);
    auto* playerLayout = new QVBoxLayout(playerGroup);
    playerLayout->setSpacing(4);
    auto* form = new QFormLayout();

    auto* videoRow = new QHBoxLayout();
    videoEdit_ = new QLineEdit(this);
    videoEdit_->setReadOnly(true);
    videoButton_ = new QPushButton(QStringLiteral("选择视频素材…"), this);
    videoRow->addWidget(videoEdit_, 1);
    videoRow->addWidget(videoButton_);
    form->addRow(QStringLiteral("视频素材"), videoRow);

    videoInfoLabel_ = new QLabel(QStringLiteral("未选择视频"), this);
    form->addRow(QStringLiteral("素材信息"), videoInfoLabel_);
    playerLayout->addLayout(form);

    auto* monitorColumn = new QVBoxLayout();
    // 视频与电平同一行，宽度按 6:4 分配，充分利用横向空间。
    auto* previewRow = new QHBoxLayout();
    preview_ = new VideoPreviewWidget(this);
    preview_->setPlaceholderText(QStringLiteral("未选择视频素材"));
    levelMonitor_ = new AudioMonitor(this);
    levelMonitor_->setMinimumHeight(110);
    levelMonitor_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    levelMonitor_->setToolTip(QStringLiteral("音频电平 / 频谱（仅监控）"));
    previewRow->addWidget(preview_, 6);
    previewRow->addWidget(levelMonitor_, 4);
    waveform_ = new WaveformPanel(this);
    waveform_->setMinimumHeight(100);
    waveform_->setToolTip(QStringLiteral("音频波形（仅监控，不录制音频）"));
    connect(waveform_, &WaveformPanel::seekRequested, this, [this](double seconds) {
        if (player_ == nullptr || mediaDurationSeconds_ <= 0.0) {
            return;
        }
        const double target = qBound(0.0, seconds, mediaDurationSeconds_);
        player_->seek(target);
        currentPositionMs_ = static_cast<qint64>(std::llround(target * 1000.0));
        updateSegmentLabel();
    });
    monitorColumn->addLayout(previewRow, 1);
    monitorColumn->addWidget(waveform_);
    playerLayout->addLayout(monitorColumn, 1);

    // 进度条 + 音量/静音 + 预览按钮共用一行，省一层纵向空间。
    auto* progressRow = new QHBoxLayout();
    progressSlider_ = new SegmentSlider(this);
    previewButton_ = new QPushButton(QStringLiteral("预览播放"), this);
    muteButton_ = new QToolButton(this);
    muteButton_->setAutoRaise(true);
    muteButton_->setIconSize(QSize(18, 18));
    muteButton_->setToolTip(QStringLiteral("静音"));
    volumeSlider_ = new QSlider(Qt::Horizontal, this);
    volumeSlider_->setRange(0, 100);
    volumeSlider_->setValue(100);
    volumeSlider_->setFixedWidth(90);
    volumeSlider_->setToolTip(QStringLiteral("音量"));
    progressRow->addWidget(progressSlider_, 1);
    progressRow->addWidget(muteButton_);
    progressRow->addWidget(volumeSlider_);
    progressRow->addWidget(previewButton_);
    playerLayout->addLayout(progressRow);

    connect(volumeSlider_, &QSlider::valueChanged, this, [this](int value) {
        player_->setVolume(value);
        // 拖动音量即视为取消静音（拖到 0 除外，图标仍显示静音态）
        if (value > 0 && player_->isMuted()) {
            player_->setMuted(false);
        }
        updateVolumeIcon();
    });
    connect(muteButton_, &QToolButton::clicked, this, [this] {
        player_->setMuted(!player_->isMuted());
        updateVolumeIcon();
    });
    updateVolumeIcon();

    // 起播/结束点属于时间轴操作，放进播放器组，不再放在录制组。
    auto* segmentRow = new QHBoxLayout();
    markStartButton_ = new QPushButton(QStringLiteral("设为起播点"), this);
    markEndButton_ = new QPushButton(QStringLiteral("设为结束点"), this);
    segmentLabel_ = new QLabel(this);
    segmentLabel_->setObjectName(QStringLiteral("LightingHint"));
    segmentRow->addWidget(markStartButton_);
    segmentRow->addWidget(markEndButton_);
    segmentRow->addWidget(segmentLabel_, 1);
    playerLayout->addLayout(segmentRow);

    layout->addWidget(playerGroup, 1);

    connect(player_, &MediaContainer::framePresented, this,
            [this](const VideoFrame& frame) {
                if (preview_ == nullptr) {
                    return;
                }
                if (armFirstFrame_ && !previewing_ && !recording_) {
                    // MediaContainer 只有播放时才通过 present 定时器吐帧。
                    // 加载后先起播取首帧：等到达到起播点的帧再暂停，停在该帧。
                    const double targetSeconds = segmentStartUs_ / 1e6;
                    if (frame.pts + 0.001 < targetSeconds) {
                        return;
                    }
                    armFirstFrame_ = false;
                    preview_->setFrame(frame.image);
                    if (player_->state() == MediaContainer::Playing) {
                        player_->pause();
                    }
                    statusLabel_->setText(
                        QStringLiteral("已停在起播点（首帧）。可预览或开始录制。"));
                    updateUi();
                    return;
                }
                preview_->setFrame(frame.image);
            });
    // 真实解码 PCM（S16 交错）：按 pts 写入对应时间桶，形成整段素材的峰值波形。
    connect(player_, &MediaContainer::audioData, this,
            [this](const QByteArray& data, int sampleRate, int channels, double pts,
                   double duration) {
                pushAudioSamples(data, sampleRate, channels, pts, duration);
            });
    connect(player_, &MediaContainer::positionChanged, this,
            [this](double position, double duration) {
                const qint64 positionMs = static_cast<qint64>(position * 1000.0);
                // 只有预览/录制/取首帧这种“我们在驱动播放”的阶段，才用播放器位置
                // 回写进度条；停住/暂停时进度条由用户拖动决定，不能被旧位置抢回。
                const bool drivingPlayback = previewing_ || recording_ || armFirstFrame_;
                if (waveform_ != nullptr) {
                    if (duration > 0.0) {
                        waveform_->setDuration(duration);
                    }
                    if (drivingPlayback) {
                        waveform_->setPosition(position);
                    }
                }
                if (drivingPlayback) {
                    updatePositionUi(positionMs);
                }
                if (!recording_ && previewing_
                    && static_cast<qint64>(position * 1e6) + 1000 >= segmentEndUs_) {
                    player_->stop();
                    previewing_ = false;
                    statusLabel_->setText(
                        QStringLiteral("预览已到结束点，可以开始录制。"));
                    updateUi();
                }
            });

    // 分组 2：录制与灯光输入（输出文件、输入模式及参数、区间标记、录制控制）。
    auto* recordGroup = new QGroupBox(QStringLiteral("录制与灯光输入"), this);
    auto* recordLayout = new QVBoxLayout(recordGroup);
    // 参数区改为每行 2~3 个字段，减少纵向占用。
    auto* recordForm = new QVBoxLayout();
    recordForm->setContentsMargins(0, 0, 0, 0);
    recordForm->setSpacing(4);
    const auto makeLabel = [](const QString& text) {
        auto* label = new QLabel(text);
        label->setMinimumWidth(52);
        return label;
    };

    auto* outputRow = new QHBoxLayout();
    outputRow->addWidget(makeLabel(QStringLiteral("输出文件")));
    outputEdit_ = new QLineEdit(this);
    outputButton_ = new QPushButton(QStringLiteral("浏览…"), this);
    outputRow->addWidget(outputEdit_, 1);
    outputRow->addWidget(outputButton_);
    recordForm->addLayout(outputRow);

    auto* inputRow = new QHBoxLayout();
    inputRow->addWidget(makeLabel(QStringLiteral("输入模式")));
    inputModeCombo_ = new QComboBox(this);
    inputModeCombo_->addItem(QStringLiteral("Art-Net (UDP)"), 0);
    inputModeCombo_->addItem(QStringLiteral("DMX512 (串口)"), 1);
    inputModeCombo_->setMinimumWidth(140);
    inputRow->addWidget(inputModeCombo_);
    inputRow->addStretch(1);
    recordForm->addLayout(inputRow);

    // Art-Net 参数：绑定地址 / 端口 / Universe 列表，同一行。
    artNetParams_ = new QWidget(this);
    auto* artNetRow = new QHBoxLayout(artNetParams_);
    artNetRow->setContentsMargins(0, 0, 0, 0);
    artNetRow->setSpacing(6);
    artNetRow->addWidget(makeLabel(QStringLiteral("绑定地址")));
    bindAddressEdit_ = new QLineEdit(QStringLiteral("0.0.0.0"), artNetParams_);
    bindAddressEdit_->setToolTip(QStringLiteral("Art-Net 监听地址，0.0.0.0 表示全部网卡"));
    portSpin_ = new QSpinBox(artNetParams_);
    portSpin_->setRange(1, 65535);
    portSpin_->setValue(6454);
    portSpin_->setFixedWidth(90);
    universeEdit_ = new QLineEdit(QStringLiteral("0"), artNetParams_);
    universeEdit_->setToolTip(QStringLiteral("逗号分隔，例如 0,1,2；范围 0-32767"));
    artNetRow->addWidget(bindAddressEdit_, 2);
    artNetRow->addWidget(makeLabel(QStringLiteral("端口")));
    artNetRow->addWidget(portSpin_);
    artNetRow->addWidget(makeLabel(QStringLiteral("Universe")));
    artNetRow->addWidget(universeEdit_, 1);
    recordForm->addWidget(artNetParams_);

    // DMX512 参数：串口 / 波特率 / Universe 同一行，提示另起一行。
    dmxParams_ = new QWidget(this);
    auto* dmxColumn = new QVBoxLayout(dmxParams_);
    dmxColumn->setContentsMargins(0, 0, 0, 0);
    dmxColumn->setSpacing(2);
    auto* dmxRow = new QHBoxLayout();
    dmxRow->setSpacing(6);
    dmxRow->addWidget(makeLabel(QStringLiteral("串口")));
    dmxPortEdit_ = new QLineEdit(QStringLiteral("COM3"), dmxParams_);
    dmxPortEdit_->setToolTip(QStringLiteral("DMX512 输入串口，例如 COM3"));
    dmxBaudSpin_ = new QSpinBox(dmxParams_);
    dmxBaudSpin_->setRange(9600, 1000000);
    dmxBaudSpin_->setSingleStep(1000);
    dmxBaudSpin_->setValue(250000);
    dmxBaudSpin_->setFixedWidth(110);
    dmxUniverseSpin_ = new QSpinBox(dmxParams_);
    dmxUniverseSpin_->setRange(0, 0x7FFF);
    dmxUniverseSpin_->setFixedWidth(90);
    dmxRow->addWidget(dmxPortEdit_, 1);
    dmxRow->addWidget(makeLabel(QStringLiteral("波特率")));
    dmxRow->addWidget(dmxBaudSpin_);
    dmxRow->addWidget(makeLabel(QStringLiteral("Universe")));
    dmxRow->addWidget(dmxUniverseSpin_);
    dmxColumn->addLayout(dmxRow);
    auto* dmxHint = new QLabel(
        QStringLiteral("DMX512 串口输入（250000 8N2）；发送口与输入口需硬件支持同时打开。"),
        dmxParams_);
    dmxHint->setObjectName(QStringLiteral("LightingHint"));
    dmxHint->setWordWrap(true);
    dmxColumn->addWidget(dmxHint);
    recordForm->addWidget(dmxParams_);

    // 转发输出：模式一行，目标参数各占一行（2~3 个字段并排）。
    auto* forwardRow = new QHBoxLayout();
    forwardRow->addWidget(makeLabel(QStringLiteral("转发输出")));
    forwardModeCombo_ = new QComboBox(this);
    forwardModeCombo_->addItem(QStringLiteral("不转发"), 0);
    forwardModeCombo_->addItem(QStringLiteral("Art-Net 转发"), 1);
    forwardModeCombo_->addItem(QStringLiteral("DMX512 串口转发"), 2);
    forwardModeCombo_->setMinimumWidth(140);
    forwardRow->addWidget(forwardModeCombo_);
    forwardRow->addStretch(1);
    recordForm->addLayout(forwardRow);

    artNetForwardParams_ = new QWidget(this);
    auto* artNetForwardRow = new QHBoxLayout(artNetForwardParams_);
    artNetForwardRow->setContentsMargins(0, 0, 0, 0);
    artNetForwardRow->setSpacing(6);
    artNetForwardRow->addWidget(makeLabel(QStringLiteral("目标 IP")));
    forwardIpEdit_ = new QLineEdit(QStringLiteral("127.0.0.1"), artNetForwardParams_);
    forwardIpEdit_->setToolTip(QStringLiteral("转发目标 Art-Net 节点地址"));
    forwardPortSpin_ = new QSpinBox(artNetForwardParams_);
    forwardPortSpin_->setRange(1, 65535);
    forwardPortSpin_->setValue(6454);
    forwardPortSpin_->setFixedWidth(90);
    artNetForwardRow->addWidget(forwardIpEdit_, 1);
    artNetForwardRow->addWidget(makeLabel(QStringLiteral("端口")));
    artNetForwardRow->addWidget(forwardPortSpin_);
    recordForm->addWidget(artNetForwardParams_);

    dmxForwardParams_ = new QWidget(this);
    auto* dmxForwardRow = new QHBoxLayout(dmxForwardParams_);
    dmxForwardRow->setContentsMargins(0, 0, 0, 0);
    dmxForwardRow->setSpacing(6);
    dmxForwardRow->addWidget(makeLabel(QStringLiteral("串口")));
    forwardDmxPortEdit_ = new QLineEdit(QStringLiteral("COM4"), dmxForwardParams_);
    forwardDmxPortEdit_->setToolTip(QStringLiteral("转发目标 DMX512 串口，例如 COM4"));
    forwardDmxBaudSpin_ = new QSpinBox(dmxForwardParams_);
    forwardDmxBaudSpin_->setRange(9600, 1000000);
    forwardDmxBaudSpin_->setSingleStep(1000);
    forwardDmxBaudSpin_->setValue(250000);
    forwardDmxBaudSpin_->setFixedWidth(110);
    forwardDmxUniverseSpin_ = new QSpinBox(dmxForwardParams_);
    forwardDmxUniverseSpin_->setRange(0, 0x7FFF);
    forwardDmxUniverseSpin_->setFixedWidth(90);
    dmxForwardRow->addWidget(forwardDmxPortEdit_, 1);
    dmxForwardRow->addWidget(makeLabel(QStringLiteral("波特率")));
    dmxForwardRow->addWidget(forwardDmxBaudSpin_);
    dmxForwardRow->addWidget(makeLabel(QStringLiteral("Universe")));
    dmxForwardRow->addWidget(forwardDmxUniverseSpin_);
    recordForm->addWidget(dmxForwardParams_);
    recordLayout->addLayout(recordForm);

    auto* actionRow = new QHBoxLayout();
    recordButton_ = new QPushButton(QStringLiteral("开始录制"), this);
    statsLabel_ = new QLabel(QStringLiteral("帧数 0 · 时长 0.000 s"), this);
    actionRow->addWidget(recordButton_);
    actionRow->addWidget(statsLabel_, 1);
    recordLayout->addLayout(actionRow);
    layout->addWidget(recordGroup);

    statusLabel_ = new QLabel(
        QStringLiteral("仅支持视频参考源；音频参考源暂不支持（见 docs/architecture/lighting-recording-ui.md）。"),
        this);
    statusLabel_->setObjectName(QStringLiteral("LightingHint"));
    statusLabel_->setWordWrap(true);
    layout->addWidget(statusLabel_);

    connect(videoButton_, &QPushButton::clicked, this, &RecordPage::chooseVideo);
    connect(outputButton_, &QPushButton::clicked, this, &RecordPage::chooseOutput);
    connect(previewButton_, &QPushButton::clicked, this, &RecordPage::togglePreview);
    connect(recordButton_, &QPushButton::clicked, this, &RecordPage::toggleRecording);
    connect(markStartButton_, &QPushButton::clicked, this, &RecordPage::setStartAtCurrent);
    connect(markEndButton_, &QPushButton::clicked, this, &RecordPage::setEndAtCurrent);
    connect(progressSlider_, &QSlider::valueChanged, this, &RecordPage::onSliderMoved);
    connect(progressSlider_, &QSlider::sliderPressed, this,
            [this] { sliderDragging_ = true; });
    connect(progressSlider_, &QSlider::sliderReleased, this,
            &RecordPage::onSliderReleased);
    connect(inputModeCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, &RecordPage::updateInputModeUi);
    connect(forwardModeCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, &RecordPage::updateForwardModeUi);

    outputEdit_->setText(QDir(lightingDirectory_).filePath(
        QStringLiteral("files/record_%1.artrec")
            .arg(QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd_HHmmss")))));
    updateInputModeUi();
    updateForwardModeUi();
    updateUi();

    scroll->setWidget(content);
    outer->addWidget(scroll);
}

RecordPage::~RecordPage()
{
    if (recording_) {
        stopRecording(true, QString());
    }
    if (player_ != nullptr) {
        player_->stop();
    }
    if (dmxInput_ != nullptr) {
        dmxInput_->stop();
        delete dmxInput_;
        dmxInput_ = nullptr;
    }
}

void RecordPage::chooseVideo()
{
    if (recording_) {
        return;
    }
    const QString path = QFileDialog::getOpenFileName(
        this, QStringLiteral("选择视频素材"), QString(),
        QStringLiteral("视频文件 (*.mp4 *.mov *.mkv *.avi *.mxf *.ts);;所有文件 (*.*)"));
    if (path.isEmpty()) {
        return;
    }
    QString detail;
    if (!loadVideo(path, &detail)) {
        QMessageBox::warning(this, QStringLiteral("选择视频素材"), detail);
        return;
    }
}

bool RecordPage::loadVideo(const QString& filePath, QString* detail)
{
    if (player_ == nullptr) {
        return false;
    }
    player_->stop();
    previewing_ = false;
    armFirstFrame_ = false;
    audioPacketLogged_ = false;
    clearSegmentState();
    if (preview_ != nullptr) {
        preview_->clearFrame();
        preview_->setPlaceholderText(
            QStringLiteral("正在加载素材…"));
    }
    if (waveform_ != nullptr) {
        waveform_->reset();
    }
    // 录制页只做小窗预览：让解码线程把大素材（4K）直接缩到 720p 再交给 UI，
    // 避免每帧把 3840x2160 的 RGB 图传过线程边界并在绘制时再缩一次。
    player_->setOutputBox(QSize(1280, 720));
    if (!player_->open(MediaSource::fromFile(filePath), true)) {
        if (detail != nullptr) {
            *detail = QStringLiteral("无法打开视频: %1").arg(filePath);
        }
        videoPath_.clear();
        frameRateX100_ = 0;
        clearSegmentState();
        videoInfoLabel_->setText(QStringLiteral("视频打开失败"));
        if (preview_ != nullptr) {
            preview_->setPlaceholderText(QStringLiteral("视频打开失败"));
        }
        if (waveform_ != nullptr) {
            waveform_->reset();
        }
        updateUi();
        return false;
    }

    videoPath_ = filePath;
    videoEdit_->setText(filePath);
    frameRateX100_ = normalizeFrameRateX100(player_->frameRate());
    const double duration = player_->duration();

    if (!player_->hasVideo() || player_->frameRate() <= 0.0) {
        player_->stop();
        videoInfoLabel_->setText(
            QStringLiteral("该素材没有视频轨：音频参考源暂不支持，请选择视频素材。"));
        frameRateX100_ = 0;
        clearSegmentState();
        if (waveform_ != nullptr) {
            waveform_->reset();
        }
        updateUi();
        return false;
    }
    if (frameRateX100_ == 0) {
        player_->stop();
        videoInfoLabel_->setText(
            QStringLiteral("不支持的视频帧率 %1 fps；仅支持 24 / 25 / 29.97 / 30 / 60。")
                .arg(player_->frameRate(), 0, 'f', 3));
        clearSegmentState();
        if (waveform_ != nullptr) {
            waveform_->reset();
        }
        updateUi();
        return false;
    }

    videoInfoLabel_->setText(
        QStringLiteral("%1 fps · %2 s · %3")
            .arg(frameRateX100_ / 100.0, 0, 'f', 2)
            .arg(duration, 0, 'f', 3)
            .arg(player_->hasAudioTrack() ? QStringLiteral("含音轨（仅监控波形，录制不写音频）")
                                          : QStringLiteral("无音轨（波形区显示“无音频”）")));

    // 加载只读元数据：停在起点，等用户点“预览播放”或“开始录制”才真正播放。
    mediaDurationSeconds_ = duration;
    mediaDurationMs_ = std::max<qint64>(0, static_cast<qint64>(std::llround(duration * 1000.0)));
    totalFrames_ = std::max(1, static_cast<int>(
        std::lround(duration * frameRateX100_ / 100.0)));
    startFrame_ = 0;
    endFrame_ = totalFrames_;
    currentPositionMs_ = 0;
    if (progressSlider_ != nullptr) {
        progressSlider_->setRange(0, static_cast<int>(mediaDurationMs_));
        QSignalBlocker blocker(progressSlider_);
        progressSlider_->setValue(0);
    }
    updateSegmentFromFrames();
    resetWaveform();
    // 后台线程解码整段音频生成峰值，完成后一次性显示完整波形（不阻塞加载）。
    waveform_->extractFromFile(filePath);
    previewing_ = false;
    // MediaContainer 仅在播放状态才会呈现帧：加载后短暂起播取首帧，取到后立即暂停。
    armFirstFrame_ = true;
    if (preview_ != nullptr) {
        preview_->setPlaceholderText(QStringLiteral("正在读取首帧…"));
    }
    player_->stop();
    player_->playAt(segmentStartUs_ / 1e6);
    statusLabel_->setText(
        QStringLiteral("已加载视频素材，正在取首帧…"));
    updateUi();
    return true;
}

void RecordPage::togglePreview()
{
    if (recording_) {
        return;
    }
    if (previewing_) {
        player_->stop();
        previewing_ = false;
        statusLabel_->setText(QStringLiteral("预览已停止。"));
        updateUi();
        return;
    }
    if (videoPath_.isEmpty() || frameRateX100_ == 0 || endFrame_ <= startFrame_) {
        statusLabel_->setText(QStringLiteral("请先选择素材并设置有效的起播/结束点。"));
        return;
    }

    resetWaveform(true);
    if (preview_ != nullptr) {
        preview_->clearFrame();
        preview_->setPlaceholderText(QStringLiteral("正在读取画面…"));
    }
    armFirstFrame_ = false;
    audioPacketLogged_ = false;
    // 预览从起播点开始，播到结束点自动停。
    player_->stop();
    player_->playAt(segmentStartUs_ / 1e6);
    previewing_ = true;
    statusLabel_->setText(
        QStringLiteral("预览中（%1 → %2）… 再次点击“停止预览”，或直接开始录制。")
            .arg(formatTimeMs(segmentStartUs_ / 1000))
            .arg(formatTimeMs(segmentEndUs_ / 1000)));
    updateUi();
}

void RecordPage::resetWaveform(bool keepExtractedPeaks)
{
    if (waveform_ == nullptr) {
        return;
    }
    // 已拿到整段预提取峰值、或提取仍在后台进行时，预览/录制都不要清掉波形：
    // 提取未完成就 reset 会取消任务，只能退化成“播到哪里画到哪里”的半截波形。
    const bool hasFullWaveform = waveform_->hasPreExtractedPeaks() ||
        waveform_->isExtracting();
    if (!keepExtractedPeaks || !hasFullWaveform) {
        waveform_->reset();
    }
    if (levelMonitor_ != nullptr) {
        levelMonitor_->clear();
    }
    if (mediaDurationSeconds_ > 0.0) {
        waveform_->setDuration(mediaDurationSeconds_);
    }
}

void RecordPage::updateVolumeIcon()
{
    if (muteButton_ == nullptr || volumeSlider_ == nullptr) {
        return;
    }
    const bool silent = player_->isMuted() || volumeSlider_->value() == 0;
    muteButton_->setIcon(style()->standardIcon(
        silent ? QStyle::SP_MediaVolumeMuted : QStyle::SP_MediaVolume));
    muteButton_->setToolTip(silent ? QStringLiteral("取消静音") : QStringLiteral("静音"));
}

void RecordPage::pushAudioSamples(const QByteArray& data, int sampleRate, int channels,
                                  double pts, double duration)
{
    if (data.isEmpty() || sampleRate <= 0) {
        return;
    }
    const int channelCount = channels > 0 ? channels : 2;
    if (!audioPacketLogged_) {
        // 首个音频包打一条日志：便于区分“解码没给音频”和“界面没画出来”。
        audioPacketLogged_ = true;
        spInfo(QStringLiteral("Media"),
               QStringLiteral("录制页收到音频 PCM：%1 Hz · %2 ch · %3 字节 · pts=%4")
                   .arg(sampleRate)
                   .arg(channelCount)
                   .arg(data.size())
                   .arg(pts, 0, 'f', 3));
    }
    if (levelMonitor_ != nullptr) {
        levelMonitor_->writePcm(data, channelCount, sampleRate);
    }
    // WaveformPanel 内部处理预提取完成后的写入抑制，这里直接喂实时 PCM。
    if (waveform_ != nullptr) {
        waveform_->appendPcm(data, sampleRate, channelCount, pts, duration);
    }
}

void RecordPage::clearSegmentState()
{
    mediaDurationSeconds_ = 0.0;
    mediaDurationMs_ = 0;
    currentPositionMs_ = 0;
    totalFrames_ = 0;
    startFrame_ = 0;
    endFrame_ = 0;
    segmentStartUs_ = 0;
    segmentEndUs_ = 0;
    if (progressSlider_ != nullptr) {
        progressSlider_->setRange(0, 0);
        QSignalBlocker blocker(progressSlider_);
        progressSlider_->setValue(0);
        progressSlider_->setSegment(0, 0);
    }
    updateSegmentLabel();
}

void RecordPage::updateSegmentFromFrames()
{
    if (frameRateX100_ <= 0 || totalFrames_ <= 0) {
        segmentStartUs_ = 0;
        segmentEndUs_ = 0;
        if (progressSlider_ != nullptr) {
            progressSlider_->setSegment(0, 0);
        }
        updateSegmentLabel();
        return;
    }
    startFrame_ = qBound(0, startFrame_, std::max(0, totalFrames_ - 1));
    endFrame_ = qBound(startFrame_ + 1, endFrame_, totalFrames_);

    segmentStartUs_ = timestampForFrame(frameRateX100_, startFrame_);
    segmentEndUs_ = timestampForFrame(frameRateX100_, endFrame_);
    const qint64 durationUs =
        static_cast<qint64>(std::llround(mediaDurationSeconds_ * 1e6));
    if (durationUs > 0 && segmentEndUs_ > durationUs) {
        segmentEndUs_ = durationUs;
    }
    if (progressSlider_ != nullptr) {
        progressSlider_->setSegment(static_cast<int>(segmentStartUs_ / 1000),
                                    static_cast<int>(segmentEndUs_ / 1000));
    }
    updateSegmentLabel();
}

void RecordPage::updateSegmentLabel()
{
    if (segmentLabel_ == nullptr) {
        return;
    }
    if (totalFrames_ <= 0) {
        segmentLabel_->setText(QStringLiteral("未加载素材"));
        return;
    }
    const int segmentFrames = endFrame_ - startFrame_;
    const qint64 segmentDurationUs = std::max<qint64>(0, segmentEndUs_ - segmentStartUs_);
    segmentLabel_->setText(
        QStringLiteral("当前 %1 · 起播 %2（帧 %3）· 结束 %4（帧 %5）· 区间 %6 s / %7 帧")
            .arg(formatTimeMs(currentPositionMs_))
            .arg(formatTimeMs(segmentStartUs_ / 1000))
            .arg(startFrame_)
            .arg(formatTimeMs(segmentEndUs_ / 1000))
            .arg(endFrame_)
            .arg(segmentDurationUs / 1e6, 0, 'f', 3)
            .arg(segmentFrames));
}

int RecordPage::frameForTimeMs(qint64 ms) const
{
    if (frameRateX100_ <= 0) {
        return 0;
    }
    const double frame = static_cast<double>(ms) / 1000.0 * frameRateX100_ / 100.0;
    return qBound(0, static_cast<int>(std::lround(frame)), totalFrames_);
}

void RecordPage::updatePositionUi(qint64 positionMs)
{
    qint64 target =
        qBound<qint64>(0, positionMs, std::max<qint64>(0, mediaDurationMs_));
    // 起播点之前 / 结束点之后是禁止读取区，播放不会经过；
    // 播放器回报的位置（如停止后归零）统一夹到区间内，滑块不会跑到灰色区。
    if (segmentEndUs_ > segmentStartUs_) {
        target = qBound<qint64>(segmentStartUs_ / 1000, target, segmentEndUs_ / 1000);
    }
    currentPositionMs_ = target;
    if (progressSlider_ != nullptr && !sliderDragging_) {
        QSignalBlocker blocker(progressSlider_);
        progressSlider_->setValue(static_cast<int>(currentPositionMs_));
    }
    updateSegmentLabel();
}

void RecordPage::onSliderMoved(int valueMs)
{
    if (recording_ || videoPath_.isEmpty()) {
        return;
    }
    currentPositionMs_ = qBound<qint64>(0, valueMs, std::max<qint64>(0, mediaDurationMs_));
    updateSegmentLabel();
    if (waveform_ != nullptr) {
        waveform_->setPosition(currentPositionMs_ / 1000.0);
    }
    if (!previewing_) {
        // 未播放时只记录目标位置，真正 seek 放到松开时做，避免拖动过程中反复重开解码器。
        return;
    }
    double seconds = currentPositionMs_ / 1000.0;
    // 预览期间只在选中区间内定位，避免越过结束点还在播。
    seconds = qBound(segmentStartUs_ / 1e6,
                     seconds,
                     std::max(segmentStartUs_, segmentEndUs_ - 1000) / 1e6);
    player_->seek(seconds);
}

void RecordPage::onSliderReleased()
{
    sliderDragging_ = false;
    if (recording_ || videoPath_.isEmpty()) {
        return;
    }
    currentPositionMs_ = qBound<qint64>(0, progressSlider_->value(),
                                       std::max<qint64>(0, mediaDurationMs_));
    updateSegmentLabel();
    double seconds = currentPositionMs_ / 1000.0;
    if (previewing_) {
        seconds = qBound(segmentStartUs_ / 1e6,
                         seconds,
                         std::max(segmentStartUs_, segmentEndUs_ - 1000) / 1e6);
    } else {
        statusLabel_->setText(
            QStringLiteral("已定位到 %1（帧 %2），可设为起播点/结束点。")
                .arg(formatTimeMs(currentPositionMs_))
                .arg(frameForTimeMs(currentPositionMs_)));
    }
    // 松开后做一次精确寻址：拖到非关键帧时由解码层丢弃目标点之前的帧。
    player_->seekExact(seconds);
}

void RecordPage::setStartAtCurrent()
{
    if (recording_ || totalFrames_ <= 0) {
        return;
    }
    const qint64 positionMs =
        progressSlider_ != nullptr ? progressSlider_->value() : currentPositionMs_;
    currentPositionMs_ = qBound<qint64>(0, positionMs,
                                       std::max<qint64>(0, mediaDurationMs_));
    const int frame = qBound(0, frameForTimeMs(currentPositionMs_),
                             std::max(0, endFrame_ - 1));
    startFrame_ = frame;
    updateSegmentFromFrames();
    if (previewing_) {
        player_->stop();
        previewing_ = false;
    }
    statusLabel_->setText(
        QStringLiteral("起播点已设为 %1（帧 %2）。")
            .arg(formatTimeMs(segmentStartUs_ / 1000))
            .arg(startFrame_));
    updateUi();
}

void RecordPage::setEndAtCurrent()
{
    if (recording_ || totalFrames_ <= 0) {
        return;
    }
    const qint64 positionMs =
        progressSlider_ != nullptr ? progressSlider_->value() : currentPositionMs_;
    currentPositionMs_ = qBound<qint64>(0, positionMs,
                                       std::max<qint64>(0, mediaDurationMs_));
    const int frame = qBound(startFrame_ + 1, frameForTimeMs(currentPositionMs_),
                             totalFrames_);
    endFrame_ = frame;
    updateSegmentFromFrames();
    if (previewing_) {
        player_->stop();
        previewing_ = false;
    }
    statusLabel_->setText(
        QStringLiteral("结束点已设为 %1（帧 %2）。")
            .arg(formatTimeMs(segmentEndUs_ / 1000))
            .arg(endFrame_));
    updateUi();
}

void RecordPage::chooseOutput()
{
    if (recording_) {
        return;
    }
    const QString path = QFileDialog::getSaveFileName(
        this, QStringLiteral("输出 .artrec"), outputEdit_->text(),
        QStringLiteral("ArtRec 灯光文件 (*.artrec)"));
    if (!path.isEmpty()) {
        outputEdit_->setText(path);
    }
}

QList<int> RecordPage::recordUniverses() const
{
    if (dmxInputActive_) {
        return {dmxUniverseSpin_ != nullptr ? dmxUniverseSpin_->value() : 0};
    }
    return parseUniverses(nullptr);
}

QList<int> RecordPage::parseUniverses(QString* detail) const
{
    QList<int> universes;
    QString text = universeEdit_->text().trimmed();
    text.replace(QLatin1Char(';'), QLatin1Char(','));
    text.replace(QLatin1Char(' '), QLatin1Char(','));
    const QStringList parts = text.split(QLatin1Char(','), Qt::SkipEmptyParts);
    for (const QString& part : parts) {
        bool ok = false;
        const int universe = part.trimmed().toInt(&ok);
        if (!ok || universe < 0 || universe > 0x7FFF) {
            if (detail != nullptr) {
                *detail = QStringLiteral("Universe 必须是 0-32767 的整数：%1").arg(part);
            }
            return {};
        }
        if (universes.contains(universe)) {
            if (detail != nullptr) {
                *detail = QStringLiteral("Universe 重复：%1").arg(universe);
            }
            return {};
        }
        universes.append(universe);
    }
    if (universes.isEmpty() && detail != nullptr) {
        *detail = QStringLiteral("至少需要一个 Universe");
    }
    return universes;
}

void RecordPage::toggleRecording()
{
    if (recording_) {
        stopRecording(true, QString());
        return;
    }
    QString detail;
    if (!startRecording(&detail)) {
        QMessageBox::warning(this, QStringLiteral("开始录制"), detail);
        statusLabel_->setText(detail);
    }
}

bool RecordPage::startRecording(QString* detail)
{
#if !defined(SP_HAVE_ARTNET_SDK)
    if (detail != nullptr) {
        *detail = QStringLiteral("artnet_sdk 录制接口不可用（未链接组件库）");
    }
    return false;
#else
    if (videoPath_.isEmpty() || frameRateX100_ == 0) {
        if (detail != nullptr) {
            *detail = QStringLiteral("请先选择帧率受支持的视频素材");
        }
        return false;
    }
    if (endFrame_ <= startFrame_) {
        if (detail != nullptr) {
            *detail = QStringLiteral("结束点必须晚于起播点");
        }
        return false;
    }
    dmxInputActive_ =
        inputModeCombo_ != nullptr && inputModeCombo_->currentData().toInt() == 1;
    QList<int> universes;
    if (dmxInputActive_) {
        universes.append(dmxUniverseSpin_ != nullptr ? dmxUniverseSpin_->value() : 0);
    } else {
        universes = parseUniverses(detail);
        if (universes.isEmpty()) {
            return false;
        }
    }
    const QString outputPath = outputEdit_->text().trimmed();
    if (outputPath.isEmpty()) {
        if (detail != nullptr) {
            *detail = QStringLiteral("输出路径为空");
        }
        return false;
    }
    if (QFile::exists(outputPath)) {
        if (detail != nullptr) {
            *detail = QStringLiteral("输出文件已存在，请更换文件名: %1").arg(outputPath);
        }
        return false;
    }
    const QFileInfo outputInfo(outputPath);
    if (!QDir().mkpath(outputInfo.absolutePath())) {
        if (detail != nullptr) {
            *detail = QStringLiteral("无法创建输出目录: %1").arg(outputInfo.absolutePath());
        }
        return false;
    }

    sdk_ = ans_create();
    if (sdk_ == nullptr) {
        if (detail != nullptr) {
            *detail = QStringLiteral("artnet_sdk 实例创建失败");
        }
        return false;
    }

    // 转发输出：按配置添加目标并启动输出，tick 时把输入 DMX 原样转发。
    forwarding_ = false;
    const int forwardMode =
        forwardModeCombo_ != nullptr ? forwardModeCombo_->currentData().toInt() : 0;
    if (forwardMode != 0) {
        QString forwardError;
        bool forwardOk = false;
        const auto lastErrorText = [this]() {
            return QString::fromUtf8(ans_last_error(sdk_) != nullptr ? ans_last_error(sdk_) : "");
        };
        if (forwardMode == 1) {
            const QString ip =
                forwardIpEdit_ != nullptr ? forwardIpEdit_->text().trimmed() : QString();
            const int port = forwardPortSpin_ != nullptr ? forwardPortSpin_->value() : 6454;
            if (ip.isEmpty()) {
                forwardError = QStringLiteral("转发目标 IP 为空");
            } else {
                forwardOk =
                    ans_add_artnet_target(sdk_, ip.toUtf8().constData(), port) > 0;
                if (!forwardOk) {
                    forwardError =
                        QStringLiteral("添加 Art-Net 转发目标失败: %1").arg(lastErrorText());
                }
            }
        } else {
            const QString portName =
                forwardDmxPortEdit_ != nullptr ? forwardDmxPortEdit_->text().trimmed()
                                               : QString();
            const int baud =
                forwardDmxBaudSpin_ != nullptr ? forwardDmxBaudSpin_->value() : 250000;
            const int universe =
                forwardDmxUniverseSpin_ != nullptr ? forwardDmxUniverseSpin_->value() : 0;
            if (portName.isEmpty()) {
                forwardError = QStringLiteral("转发串口为空");
            } else {
                forwardOk = ans_add_dmx512_target_ex(sdk_, portName.toUtf8().constData(),
                                                     baud, universe) > 0;
                if (!forwardOk) {
                    forwardError =
                        QStringLiteral("添加 DMX512 转发目标失败: %1").arg(lastErrorText());
                }
            }
        }
        if (forwardOk && ans_start_outputs(sdk_) != 0) {
            forwardOk = false;
            forwardError = QStringLiteral("启动转发输出失败: %1").arg(lastErrorText());
        }
        if (!forwardOk) {
            ans_destroy(sdk_);
            sdk_ = nullptr;
            if (detail != nullptr) {
                *detail = forwardError;
            }
            return false;
        }
        forwarding_ = true;
    }

    std::vector<int> encoded;
    encoded.reserve(static_cast<std::size_t>(universes.size()));
    for (const int universe : universes) {
        encoded.push_back(universe);
    }
    const QByteArray utf8Path = outputPath.toUtf8();
    if (ans_start_recording(sdk_, utf8Path.constData(), rawFrameRate(frameRateX100_),
                            encoded.data(), static_cast<int>(encoded.size())) != 0) {
        if (detail != nullptr) {
            *detail = QStringLiteral("开始录制失败: %1").arg(
                QString::fromUtf8(ans_last_error(sdk_) != nullptr ? ans_last_error(sdk_) : ""));
        }
        ans_destroy(sdk_);
        sdk_ = nullptr;
        return false;
    }

    QString inputError;
    bool inputStarted = false;
    if (dmxInputActive_) {
        if (dmxInput_ == nullptr) {
            dmxInput_ = new DmxSerialInput();
        }
        inputStarted = dmxInput_->start(
            dmxPortEdit_ != nullptr ? dmxPortEdit_->text().trimmed() : QString(),
            dmxBaudSpin_ != nullptr ? dmxBaudSpin_->value() : 0,
            static_cast<quint16>(dmxUniverseSpin_ != nullptr ? dmxUniverseSpin_->value() : 0),
            &inputError);
    } else {
        QList<quint16> inputUniverses;
        inputUniverses.reserve(universes.size());
        for (const int universe : universes) {
            inputUniverses.append(static_cast<quint16>(universe));
        }
        const QString bindAddress = bindAddressEdit_ != nullptr
                && !bindAddressEdit_->text().trimmed().isEmpty()
            ? bindAddressEdit_->text().trimmed()
            : QStringLiteral("0.0.0.0");
        const quint16 bindPort = portSpin_ != nullptr
            ? static_cast<quint16>(portSpin_->value())
            : static_cast<quint16>(6454);
        inputStarted = input_->start(bindAddress, bindPort, inputUniverses, &inputError);
    }
    if (!inputStarted) {
        ans_stop_recording(sdk_);
        ans_destroy(sdk_);
        sdk_ = nullptr;
        if (detail != nullptr) {
            *detail = inputError;
        }
        return false;
    }

    recording_ = true;
    lastFrame_ = -1;
    previewing_ = false;
    armFirstFrame_ = false;
    sliderDragging_ = false;
    resetWaveform(true);
    if (preview_ != nullptr) {
        preview_->clearFrame();
        preview_->setPlaceholderText(QStringLiteral("录制中…"));
    }
    // 录制覆盖整段素材：从素材 0 点起播；起播点前/停播点后都写黑场。
    player_->stop();
    player_->playAt(0.0);
    writeFrame(0, detail);
    lastFrame_ = 0;
    const int intervalMs = std::max(1, 100000 / frameRateX100_);
    tickTimer_->start(intervalMs);
    statsLabel_->setText(
        QStringLiteral("帧数 1 / %1 · 时长 %2 s")
            .arg(totalFrames_)
            .arg(timestampForFrame(frameRateX100_, 1) / 1e6, 0, 'f', 3));
    statusLabel_->setText(
        QStringLiteral("录制中（整段 %1 帧；采样 %2 → %3，区间外补黑场）…")
            .arg(totalFrames_)
            .arg(formatTimeMs(segmentStartUs_ / 1000))
            .arg(formatTimeMs(segmentEndUs_ / 1000)));
    updateUi();
    emit statusMessage(QStringLiteral("开始录制：%1").arg(outputPath));
    return true;
#endif
}

bool RecordPage::writeFrame(int frameIndex, QString* detail)
{
#if !defined(SP_HAVE_ARTNET_SDK)
    Q_UNUSED(frameIndex);
    Q_UNUSED(detail);
    return false;
#else
    if (sdk_ == nullptr || input_ == nullptr) {
        return false;
    }
    const QList<int> universes = recordUniverses();
    if (universes.isEmpty()) {
        return false;
    }

    std::vector<int> encoded;
    encoded.reserve(static_cast<std::size_t>(universes.size()));
    std::vector<QByteArray> channels;
    channels.reserve(static_cast<std::size_t>(universes.size()));
    // 只有 [起播点, 停播点) 内采样监听端口；区间外一律写全 0 黑场，
    // 即使监听端当时有数据也不采用。转发输出与录制内容保持一致。
    const bool sampling = frameIndex >= startFrame_ && frameIndex < endFrame_;
    for (const int universe : universes) {
        encoded.push_back(universe);
        QByteArray data;
        if (sampling) {
            if (dmxInputActive_ && dmxInput_ != nullptr) {
                data = dmxInput_->latest(static_cast<quint16>(universe));
            } else {
                data = input_->latest(static_cast<quint16>(universe));
            }
        }
        if (data.size() < kDmxChannels) {
            data.append(QByteArray(kDmxChannels - data.size(), '\0'));
        }
        channels.push_back(std::move(data));
        if (forwarding_) {
            const QByteArray& current = channels.back();
            ans_send_dmx(sdk_, universe,
                         reinterpret_cast<const unsigned char*>(current.constData()),
                         std::min(current.size(), kDmxChannels));
        }
    }

    std::vector<const unsigned char*> pointers(channels.size());
    std::vector<int> lengths(channels.size());
    for (std::size_t index = 0; index < channels.size(); ++index) {
        pointers[index] = reinterpret_cast<const unsigned char*>(channels[index].constData());
        lengths[index] = std::min(channels[index].size(), kDmxChannels);
    }

    const qint64 timestampUs = timestampForFrame(frameRateX100_, frameIndex);
    if (ans_record_frame(sdk_, timestampUs, encoded.data(), pointers.data(),
                         lengths.data(), static_cast<int>(encoded.size())) != 0) {
        if (detail != nullptr) {
            *detail = QStringLiteral("写入帧失败: %1").arg(
                QString::fromUtf8(ans_last_error(sdk_) != nullptr ? ans_last_error(sdk_) : ""));
        }
        return false;
    }
    return true;
#endif
}

void RecordPage::onTick()
{
    if (!recording_ || player_ == nullptr) {
        return;
    }
    const int materialFrames = totalFrames_;
    if (materialFrames <= 0) {
        stopRecording(false, QStringLiteral("素材总帧数无效"));
        return;
    }
    const qint64 positionUs =
        static_cast<qint64>(std::llround(player_->position() * 1e6));
    // 录制覆盖整段素材：位置从素材 0 点算起，到素材末帧收尾。
    const qint64 materialEndUs = timestampForFrame(frameRateX100_, materialFrames);
    const bool reachedEnd = positionUs >= materialEndUs;
    qint64 targetExclusive = 0;
    if (reachedEnd) {
        targetExclusive = materialFrames;
    } else if (positionUs > 0) {
        targetExclusive =
            (positionUs * static_cast<qint64>(frameRateX100_)) / 100000000LL;
    }
    targetExclusive = qBound<qint64>(0, targetExclusive, materialFrames);

    if (!reachedEnd && targetExclusive > lastFrame_ + 1 + kMaxCatchUpFrames) {
        stopRecording(false, QStringLiteral("写入跟不上视频播放（落后 %1 帧），已中止录制")
                                 .arg(targetExclusive - lastFrame_ - 1));
        return;
    }
    for (qint64 frame = lastFrame_ + 1; frame < targetExclusive; ++frame) {
        QString detail;
        if (!writeFrame(static_cast<int>(frame), &detail)) {
            stopRecording(false, detail);
            return;
        }
    }
    if (targetExclusive - 1 > lastFrame_) {
        lastFrame_ = static_cast<int>(targetExclusive - 1);
    }
    const qint64 frames = lastFrame_ + 1;
    const qint64 durationUs = timestampForFrame(frameRateX100_, frames);
    statsLabel_->setText(QStringLiteral("帧数 %1 / %2 · 时长 %3 s")
                             .arg(frames)
                             .arg(materialFrames)
                             .arg(durationUs / 1e6, 0, 'f', 3));
    if (reachedEnd) {
        stopRecording(true, QString());
    }
}

void RecordPage::stopRecording(bool ok, const QString& detail)
{
    if (!recording_ && sdk_ == nullptr) {
        return;
    }
    recording_ = false;
    previewing_ = false;
    armFirstFrame_ = false;
    tickTimer_->stop();
    if (player_ != nullptr) {
        player_->stop();
    }
    if (input_ != nullptr) {
        input_->stop();
    }
    if (dmxInput_ != nullptr) {
        dmxInput_->stop();
    }
    dmxInputActive_ = false;

    QString failure = detail;
    if (sdk_ != nullptr) {
        if (forwarding_) {
            ans_stop_outputs(sdk_);
            forwarding_ = false;
        }
        if (ans_stop_recording(sdk_) != 0 && ok) {
            ok = false;
            failure = QStringLiteral("停止录制失败: %1").arg(
                QString::fromUtf8(ans_last_error(sdk_) != nullptr ? ans_last_error(sdk_) : ""));
        }
        ans_destroy(sdk_);
        sdk_ = nullptr;
    }

    const QString outputPath = outputEdit_->text().trimmed();
    if (ok) {
        const qint64 writtenUs =
            timestampForFrame(frameRateX100_, std::max(0, lastFrame_ + 1));
        statusLabel_->setText(
            QStringLiteral("录制完成：%1（整段 %2 s，采样区间 %3 → %4）")
                .arg(outputPath)
                .arg(writtenUs / 1e6, 0, 'f', 3)
                .arg(formatTimeMs(segmentStartUs_ / 1000))
                .arg(formatTimeMs(segmentEndUs_ / 1000)));
        emit statusMessage(
            QStringLiteral("录制完成：%1（整段 %2 s，采样区间 %3 → %4）")
                .arg(outputPath)
                .arg(writtenUs / 1e6, 0, 'f', 3)
                .arg(formatTimeMs(segmentStartUs_ / 1000))
                .arg(formatTimeMs(segmentEndUs_ / 1000)));
        // 文件第 0 帧对应素材 0 点，播放端不需要时间码偏移。
        emit recordingSaved(outputPath, 0);
    } else {
        statusLabel_->setText(failure.isEmpty() ? QStringLiteral("录制失败") : failure);
    }
    updateUi();
}

qint64 RecordPage::timestampForFrame(int frameRateX100, qint64 frameIndex) const
{
    if (frameIndex <= 0 || frameRateX100 <= 0) {
        return 0;
    }
    if (frameRateX100 == 2997) {
        return (frameIndex * 1001000LL + 15) / 30;
    }
    return (frameIndex * 100000000LL + frameRateX100 / 2) / frameRateX100;
}

void RecordPage::updateUi()
{
    if (recordButton_ != nullptr) {
        recordButton_->setText(recording_ ? QStringLiteral("停止录制")
                                          : QStringLiteral("开始录制"));
    }
    if (previewButton_ != nullptr) {
        previewButton_->setText(previewing_ ? QStringLiteral("停止预览")
                                            : QStringLiteral("预览播放"));
        previewButton_->setEnabled(!recording_ && !videoPath_.isEmpty());
    }
    if (videoEdit_ != nullptr) {
        videoEdit_->setEnabled(!recording_);
    }
    if (outputEdit_ != nullptr) {
        outputEdit_->setEnabled(!recording_);
    }
    if (universeEdit_ != nullptr) {
        universeEdit_->setEnabled(!recording_);
    }
    if (inputModeCombo_ != nullptr) {
        inputModeCombo_->setEnabled(!recording_);
    }
    if (artNetParams_ != nullptr) {
        artNetParams_->setEnabled(!recording_);
    }
    if (dmxParams_ != nullptr) {
        dmxParams_->setEnabled(!recording_);
    }
    if (forwardModeCombo_ != nullptr) {
        forwardModeCombo_->setEnabled(!recording_);
    }
    if (artNetForwardParams_ != nullptr) {
        artNetForwardParams_->setEnabled(!recording_);
    }
    if (dmxForwardParams_ != nullptr) {
        dmxForwardParams_->setEnabled(!recording_);
    }
    if (videoButton_ != nullptr) {
        videoButton_->setEnabled(!recording_);
    }
    if (outputButton_ != nullptr) {
        outputButton_->setEnabled(!recording_);
    }
    const bool timelineEnabled =
        !recording_ && !videoPath_.isEmpty() && mediaDurationMs_ > 0;
    if (progressSlider_ != nullptr) {
        progressSlider_->setEnabled(timelineEnabled);
    }
    if (markStartButton_ != nullptr) {
        markStartButton_->setEnabled(timelineEnabled);
    }
    if (markEndButton_ != nullptr) {
        markEndButton_->setEnabled(timelineEnabled);
    }
}

void RecordPage::updateInputModeUi()
{
    const bool dmxMode =
        inputModeCombo_ != nullptr && inputModeCombo_->currentData().toInt() == 1;
    if (artNetParams_ != nullptr) {
        artNetParams_->setVisible(!dmxMode);
    }
    if (dmxParams_ != nullptr) {
        dmxParams_->setVisible(dmxMode);
    }
}

void RecordPage::updateForwardModeUi()
{
    const int mode =
        forwardModeCombo_ != nullptr ? forwardModeCombo_->currentData().toInt() : 0;
    if (artNetForwardParams_ != nullptr) {
        artNetForwardParams_->setVisible(mode == 1);
    }
    if (dmxForwardParams_ != nullptr) {
        dmxForwardParams_->setVisible(mode == 2);
    }
}

} // namespace syncplayer::lighting_ui
