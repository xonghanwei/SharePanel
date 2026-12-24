#include "syncplayer/lighting_ui/ReplayPage.h"

#include <QCheckBox>
#include <QComboBox>
#include <QElapsedTimer>
#include <QFileDialog>
#include <QFileInfo>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLibrary>
#include <QLineEdit>
#include <QMessageBox>
#include <QProgressBar>
#include <QPushButton>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QTimer>
#include <QVBoxLayout>

#include "syncplayer/lighting/LightingAssetStore.h"
#include "syncplayer/lighting_ui/LightingStudioController.h"

#if defined(SP_HAVE_ARTNET_SDK)
#  include <ArtNetSdk.h>
#endif

namespace syncplayer::lighting_ui {
namespace {

QString frameRateText(int frameRateX100)
{
    if (frameRateX100 == 2997) {
        return QStringLiteral("29.97");
    }
    return QString::number(frameRateX100 / 100);
}

QString universeText(int encoded)
{
    return QStringLiteral("%1:%2:%3")
        .arg((encoded >> 8) & 0x7F)
        .arg((encoded >> 4) & 0x0F)
        .arg(encoded & 0x0F);
}

#if defined(SP_HAVE_ARTNET_SDK)
using SetPlaybackUniverseFilterFn = int (*)(ArtNetSdk*, const int*, int);

SetPlaybackUniverseFilterFn resolveSetUniverseFilter()
{
    // 动态解析：旧版 DLL 没有该符号，静态导入会导致加载失败。
    static const auto function = [] {
        QLibrary library(QStringLiteral("artnet_sdk"));
        return reinterpret_cast<SetPlaybackUniverseFilterFn>(
            library.resolve("ans_set_playback_universe_filter"));
    }();
    return function;
}

bool supportsUniverseFilter()
{
    return ans_has_capability("playback-universe-filter") == 1
        && resolveSetUniverseFilter() != nullptr;
}
#endif

} // namespace

ReplayPage::ReplayPage(LightingStudioController& controller, QWidget* parent)
    : QWidget(parent)
    , controller_(controller)
    , timer_(new QTimer(this))
    , elapsed_(new QElapsedTimer())
{
    auto* root = new QVBoxLayout(this);

    auto* fileGroup = new QGroupBox(QStringLiteral("灯光文件"), this);
    auto* fileLayout = new QHBoxLayout(fileGroup);
    fileEdit_ = new QLineEdit(fileGroup);
    fileEdit_->setPlaceholderText(QStringLiteral("选择 .artrec"));
    auto* browseButton = new QPushButton(QStringLiteral("浏览"), fileGroup);
    auto* infoButton = new QPushButton(QStringLiteral("读取信息"), fileGroup);
    fileLayout->addWidget(fileEdit_, 1);
    fileLayout->addWidget(browseButton);
    fileLayout->addWidget(infoButton);
    root->addWidget(fileGroup);

    infoLabel_ = new QLabel(QStringLiteral("未打开文件"), this);
    infoLabel_->setWordWrap(true);
    root->addWidget(infoLabel_);

    auto* outputGroup = new QGroupBox(QStringLiteral("重演输出"), this);
    auto* outputLayout = new QVBoxLayout(outputGroup);
    auto* headRow = new QHBoxLayout();
    outputCheck_ = new QCheckBox(QStringLiteral("启用输出"), outputGroup);
    outputModeCombo_ = new QComboBox(outputGroup);
    outputModeCombo_->addItem(QStringLiteral("Art-Net"), 0);
    outputModeCombo_->addItem(QStringLiteral("DMX512 串口"), 1);
    headRow->addWidget(outputCheck_);
    headRow->addSpacing(12);
    headRow->addWidget(new QLabel(QStringLiteral("输出方式"), outputGroup));
    headRow->addWidget(outputModeCombo_);
    headRow->addStretch(1);
    outputLayout->addLayout(headRow);

    // 输出域：起始 + 数量，两种输出方式共用；域列表来自灯光文件，默认全选。
    auto* rangeRow = new QHBoxLayout();
    rangeRow->addWidget(new QLabel(QStringLiteral("输出域"), outputGroup));
    universeStartSpin_ = new QSpinBox(outputGroup);
    universeStartSpin_->setRange(0, 0x7FFF);
    universeStartSpin_->setFixedWidth(90);
    universeStartSpin_->setToolTip(QStringLiteral("输出起始 Universe（0-32767）"));
    rangeRow->addWidget(universeStartSpin_);
    universeCountSpin_ = new QSpinBox(outputGroup);
    universeCountSpin_->setRange(1, 512);
    universeCountSpin_->setValue(1);
    universeCountSpin_->setFixedWidth(90);
    universeCountSpin_->setToolTip(QStringLiteral("连续输出的 Universe 个数"));
    rangeRow->addWidget(new QLabel(QStringLiteral("数量"), outputGroup));
    rangeRow->addWidget(universeCountSpin_);
    universeRangeLabel_ = new QLabel(outputGroup);
    universeRangeLabel_->setWordWrap(true);
    rangeRow->addWidget(universeRangeLabel_, 1);
    outputLayout->addLayout(rangeRow);

    // Art-Net 目标参数。
    artnetParams_ = new QWidget(outputGroup);
    auto* artnetRow = new QHBoxLayout(artnetParams_);
    artnetRow->setContentsMargins(0, 0, 0, 0);
    artnetRow->setSpacing(6);
    artnetRow->addWidget(new QLabel(QStringLiteral("目标地址"), artnetParams_));
    ipEdit_ = new QLineEdit(QStringLiteral("127.0.0.1"), artnetParams_);
    portSpin_ = new QSpinBox(artnetParams_);
    portSpin_->setRange(1, 65535);
    portSpin_->setValue(6454);
    portSpin_->setFixedWidth(90);
    artnetRow->addWidget(ipEdit_, 1);
    artnetRow->addWidget(new QLabel(QStringLiteral("端口"), artnetParams_));
    artnetRow->addWidget(portSpin_);
    outputLayout->addWidget(artnetParams_);

    // DMX512 串口参数：一个串口一帧只能承载一个 Universe，绑定到“起始域”。
    dmxParams_ = new QWidget(outputGroup);
    auto* dmxRow = new QHBoxLayout(dmxParams_);
    dmxRow->setContentsMargins(0, 0, 0, 0);
    dmxRow->setSpacing(6);
    dmxRow->addWidget(new QLabel(QStringLiteral("串口"), dmxParams_));
    dmxPortEdit_ = new QLineEdit(QStringLiteral("COM3"), dmxParams_);
    dmxPortEdit_->setToolTip(QStringLiteral("DMX512 输出串口，例如 COM3"));
    dmxBaudSpin_ = new QSpinBox(dmxParams_);
    dmxBaudSpin_->setRange(9600, 1000000);
    dmxBaudSpin_->setSingleStep(1000);
    dmxBaudSpin_->setValue(250000);
    dmxBaudSpin_->setFixedWidth(110);
    dmxBindLabel_ = new QLabel(dmxParams_);
    dmxRow->addWidget(dmxPortEdit_, 1);
    dmxRow->addWidget(new QLabel(QStringLiteral("波特率"), dmxParams_));
    dmxRow->addWidget(dmxBaudSpin_);
    dmxRow->addWidget(dmxBindLabel_);
    outputLayout->addWidget(dmxParams_);

    root->addWidget(outputGroup);

    auto* controls = new QHBoxLayout();
    startButton_ = new QPushButton(QStringLiteral("开始重演"), this);
    progress_ = new QProgressBar(this);
    progress_->setRange(0, 0);
    progress_->setValue(0);
    progress_->setTextVisible(true);
    // 1 基帧号：沿用录制页「帧数 1 / N」的口径。
    progress_->setFormat(QStringLiteral("%v / %m"));
    controls->addWidget(startButton_);
    controls->addWidget(progress_, 1);
    root->addLayout(controls);

    auto* hint = new QLabel(
        QStringLiteral("默认不输出（仅读取文件）；勾选启用输出后按文件帧率推进时间码。"
                       "输出域按“起始域 + 数量”选择，默认取文件中的全部域；"
                       "DMX512 每个串口只输出绑定的起始域，多域请用 Art-Net 或多路串口。"),
        this);
    hint->setWordWrap(true);
    root->addWidget(hint);
    root->addStretch(1);

    connect(browseButton, &QPushButton::clicked, this, &ReplayPage::chooseFile);
    connect(infoButton, &QPushButton::clicked, this, &ReplayPage::refreshInfo);
    connect(startButton_, &QPushButton::clicked, this, &ReplayPage::togglePlayback);
    connect(universeStartSpin_, QOverload<int>::of(&QSpinBox::valueChanged),
            this, [this] { updateUniverseRange(); });
    connect(universeCountSpin_, QOverload<int>::of(&QSpinBox::valueChanged),
            this, [this] { updateUniverseRange(); });
    connect(outputModeCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, [this] { updateOutputModeUi(); });
    connect(outputCheck_, &QCheckBox::toggled, this, [this] { updateOutputModeUi(); });
    connect(timer_, &QTimer::timeout, this, &ReplayPage::onTimer);
    timer_->setInterval(20);

    updateUniverseRange();
    updateOutputModeUi();
    updateButtons();
}

ReplayPage::~ReplayPage()
{
    stopPlayback();
    delete elapsed_;
}

void ReplayPage::selectAsset(const QString& filePath)
{
    if (filePath.isEmpty()) {
        return;
    }
    fileEdit_->setText(filePath);
    refreshInfo();
}

void ReplayPage::chooseFile()
{
    const QString path = QFileDialog::getOpenFileName(
        this, QStringLiteral("选择灯光文件"),
        controller_.filesDirectory(),
        QStringLiteral("Art-Net 录制文件 (*.artrec);;所有文件 (*)"));
    if (path.isEmpty()) {
        return;
    }
    fileEdit_->setText(path);
    refreshInfo();
}

ReplayPage::Info ReplayPage::readInfo(const QString& path)
{
    Info info;
    if (path.isEmpty()) {
        info.detail = QStringLiteral("未选择文件");
        return info;
    }
#if defined(SP_HAVE_ARTNET_SDK)
    auto* sdk = ans_create();
    if (sdk == nullptr) {
        info.detail = QStringLiteral("artnet_sdk 实例创建失败");
        return info;
    }
    const QByteArray utf8Path = path.toUtf8();
    if (ans_open_recording(sdk, utf8Path.constData()) != 0) {
        info.detail = QString::fromUtf8(ans_last_error(sdk));
        ans_destroy(sdk);
        return info;
    }
    AnsPlaybackInfo playback{};
    if (ans_playback_info(sdk, &playback) != 0) {
        info.detail = QString::fromUtf8(ans_last_error(sdk));
        ans_destroy(sdk);
        return info;
    }
    info.frameRateX100 = playback.frameRateX100;
    info.totalFrames = playback.totalFrames;
    info.totalDurationUs = playback.totalDurationUs;
    info.universeCount = playback.universeCount;
    if (playback.universeCount > 0) {
        QVector<int> encoded(playback.universeCount);
        const int count =
            ans_playback_universes(sdk, encoded.data(), playback.universeCount);
        for (int index = 0; index < count && index < encoded.size(); ++index) {
            info.encodedUniverses.append(encoded.at(index));
        }
    }
    ans_destroy(sdk);
    info.ok = true;
#else
    info.detail = QStringLiteral("此构建未链接 artnet_sdk");
    Q_UNUSED(path);
#endif
    return info;
}

void ReplayPage::refreshInfo()
{
    if (sdk_ != nullptr) {
        stopPlayback();
    }
    const Info info = readInfo(fileEdit_->text());
    if (!info.ok) {
        infoLabel_->setText(QStringLiteral("读取失败: %1").arg(info.detail));
        totalDurationUs_ = 0;
        totalFrames_ = 0;
        frameRateX100_ = 0;
        progress_->setRange(0, 0);
        progress_->setValue(0);
        {
            QSignalBlocker startBlocker(universeStartSpin_);
            QSignalBlocker countBlocker(universeCountSpin_);
            universeStartSpin_->setValue(0);
            universeCountSpin_->setValue(1);
        }
        updateUniverseRange();
        updateButtons();
        return;
    }
    totalDurationUs_ = info.totalDurationUs;
    totalFrames_ = info.totalFrames;
    frameRateX100_ = info.frameRateX100;
    if (totalFrames_ > 0 && frameRateX100_ > 0) {
        progress_->setRange(1, totalFrames_);
        progress_->setValue(1);
    } else {
        progress_->setRange(0, 0);
        progress_->setValue(0);
    }
    QStringList universeNames;
    for (const int encoded : info.encodedUniverses) {
        universeNames.append(universeText(encoded));
    }
    infoLabel_->setText(
        QStringLiteral("帧率 %1 · %2 帧 · %3 秒 · %4 个 Universe（%5）")
            .arg(frameRateText(info.frameRateX100))
            .arg(info.totalFrames)
            .arg(info.totalDurationUs / 1000000.0, 0, 'f', 2)
            .arg(info.universeCount)
            .arg(universeNames.join(QStringLiteral(", "))));
    // 默认输出文件中的全部域（录制为连续区间）：起始取第一个域，数量取域个数。
    {
        QSignalBlocker startBlocker(universeStartSpin_);
        QSignalBlocker countBlocker(universeCountSpin_);
        universeStartSpin_->setValue(info.encodedUniverses.isEmpty()
                                         ? 0
                                         : info.encodedUniverses.first());
        universeCountSpin_->setValue(qMax(1, info.encodedUniverses.size()));
    }
    updateUniverseRange();
    updateButtons();
}

void ReplayPage::updateUniverseRange()
{
    if (universeStartSpin_ == nullptr || universeCountSpin_ == nullptr) {
        return;
    }
    // 起始域变化时同步收窄数量上限，避免 start+count-1 超出 0-32767。
    const int maxCount = qBound(1, 0x7FFF - universeStartSpin_->value() + 1, 512);
    if (universeCountSpin_->maximum() != maxCount) {
        QSignalBlocker blocker(universeCountSpin_);
        universeCountSpin_->setMaximum(maxCount);
        if (universeCountSpin_->value() > maxCount) {
            universeCountSpin_->setValue(maxCount);
        }
    }
    if (universeRangeLabel_ != nullptr) {
        const int start = universeStartSpin_->value();
        const int count = universeCountSpin_->value();
        QStringList names;
        names.reserve(count);
        for (int index = 0; index < count; ++index) {
            names.append(QString::number(start + index));
        }
        universeRangeLabel_->setText(
            QStringLiteral("输出 Universe：%1（%2 个）")
                .arg(names.join(QStringLiteral(", ")))
                .arg(count));
    }
    updateOutputModeUi();
}

void ReplayPage::updateOutputModeUi()
{
    const bool enabled = outputCheck_ != nullptr && outputCheck_->isChecked();
    const bool dmx =
        outputModeCombo_ != nullptr && outputModeCombo_->currentData().toInt() == 1;
    if (artnetParams_ != nullptr) {
        artnetParams_->setVisible(enabled && !dmx);
    }
    if (dmxParams_ != nullptr) {
        dmxParams_->setVisible(enabled && dmx);
    }
    if (dmxBindLabel_ != nullptr && universeStartSpin_ != nullptr) {
        dmxBindLabel_->setText(
            QStringLiteral("绑定 Universe：%1").arg(universeStartSpin_->value()));
    }
}

QList<int> ReplayPage::selectedUniverses() const
{
    QList<int> selected;
    if (universeStartSpin_ == nullptr || universeCountSpin_ == nullptr) {
        return selected;
    }
    const int start = universeStartSpin_->value();
    const int count = universeCountSpin_->value();
    selected.reserve(count);
    for (int index = 0; index < count; ++index) {
        selected.append(start + index);
    }
    return selected;
}

bool ReplayPage::applyUniverseFilter(void* sdk, const QList<int>& selected)
{
#if defined(SP_HAVE_ARTNET_SDK)
    const SetPlaybackUniverseFilterFn function = resolveSetUniverseFilter();
    if (function == nullptr) {
        return false;
    }
    QVector<int> encoded;
    encoded.reserve(selected.size());
    for (const int universe : selected) {
        encoded.append(universe);
    }
    return function(static_cast<ArtNetSdk*>(sdk), encoded.constData(), encoded.size()) == 0;
#else
    Q_UNUSED(sdk);
    Q_UNUSED(selected);
    return false;
#endif
}

void ReplayPage::togglePlayback()
{
    if (sdk_ != nullptr) {
        stopPlayback();
        return;
    }
#if !defined(SP_HAVE_ARTNET_SDK)
    QMessageBox::warning(this, QStringLiteral("重演"),
                         QStringLiteral("此构建未链接 artnet_sdk，无法重演。"));
    return;
#else
    const QString path = fileEdit_->text();
    const Info info = readInfo(path);
    if (!info.ok) {
        QMessageBox::warning(this, QStringLiteral("重演"), info.detail);
        return;
    }
    auto* sdk = ans_create();
    if (sdk == nullptr) {
        QMessageBox::warning(this, QStringLiteral("重演"),
                             QStringLiteral("artnet_sdk 实例创建失败"));
        return;
    }
    const QByteArray utf8Path = path.toUtf8();
    if (ans_open_recording(sdk, utf8Path.constData()) != 0) {
        QMessageBox::warning(this, QStringLiteral("重演"),
                             QString::fromUtf8(ans_last_error(sdk)));
        ans_destroy(sdk);
        return;
    }

    const QList<int> selected = selectedUniverses();
    if (selected.isEmpty()) {
        QMessageBox::warning(this, QStringLiteral("重演"),
                             QStringLiteral("请至少选择一个要输出的 Universe。"));
        ans_destroy(sdk);
        return;
    }
    if (!supportsUniverseFilter()) {
        QMessageBox::information(
            this, QStringLiteral("Universe 过滤"),
            QStringLiteral("当前 artnet_sdk 不支持按 Universe 过滤，"
                           "将继续输出文件内全部 Universe。"));
    } else if (!applyUniverseFilter(sdk, selected)) {
        QMessageBox::warning(
            this, QStringLiteral("Universe 过滤"),
            QStringLiteral("设置 Universe 过滤失败，将继续输出全部 Universe。"));
    }

    if (outputCheck_->isChecked()) {
        const bool dmx = outputModeCombo_->currentData().toInt() == 1;
        if (dmx) {
            const QByteArray port = dmxPortEdit_->text().trimmed().toUtf8();
            if (port.isEmpty()) {
                QMessageBox::warning(this, QStringLiteral("重演"),
                                     QStringLiteral("请填写 DMX512 输出串口。"));
                ans_destroy(sdk);
                return;
            }
            if (ans_add_dmx512_target_ex(sdk, port.constData(), dmxBaudSpin_->value(),
                                          universeStartSpin_->value()) <= 0) {
                QMessageBox::warning(this, QStringLiteral("重演"),
                                     QString::fromUtf8(ans_last_error(sdk)));
                ans_destroy(sdk);
                return;
            }
        } else {
            const QByteArray ip = ipEdit_->text().toUtf8();
            if (ans_add_artnet_target(sdk, ip.constData(), portSpin_->value()) < 0) {
                QMessageBox::warning(this, QStringLiteral("重演"),
                                     QString::fromUtf8(ans_last_error(sdk)));
                ans_destroy(sdk);
                return;
            }
        }
        if (ans_start_outputs(sdk) != 0) {
            QMessageBox::warning(this, QStringLiteral("重演"),
                                 QString::fromUtf8(ans_last_error(sdk)));
            ans_destroy(sdk);
            return;
        }
        if (dmx) {
            const int dmxMode = ans_dmx_output_mode(sdk);
            if (dmxMode == ANS_DMX_MODE_ARTNET_FALLBACK) {
                QMessageBox::information(
                    this, QStringLiteral("DMX512 输出"),
                    QStringLiteral("没有可用串口，已降级为 Art-Net:8000 广播输出。"));
            } else if (dmxMode == ANS_DMX_MODE_PARTIAL) {
                QMessageBox::information(
                    this, QStringLiteral("DMX512 输出"),
                    QStringLiteral("串口数量不足：只输出绑定到“%1”的域，其余域被丢弃。")
                        .arg(universeStartSpin_->value()));
            }
        }
    }

    sdk_ = sdk;
    totalDurationUs_ = info.totalDurationUs;
    progress_->setRange(totalFrames_ > 0 ? 1 : 0, qMax(1, totalFrames_));
    progress_->setValue(totalFrames_ > 0 ? 1 : 0);
    ans_set_timecode(sdk, 0, 0);
    elapsed_->start();
    timer_->start();
    updateButtons();
#endif
}

void ReplayPage::onTimer()
{
#if defined(SP_HAVE_ARTNET_SDK)
    if (sdk_ == nullptr) {
        return;
    }
    const qint64 positionUs = elapsed_->elapsed() * 1000;
    if (totalDurationUs_ > 0 && positionUs >= totalDurationUs_) {
        progress_->setValue(progress_->maximum());
        stopPlayback();
        return;
    }
    // 时间反推 1 基帧号：frame = round(positionUs * fps) + 1，钳在 1..总帧数。
    const qint64 frameIndex = frameRateX100_ > 0
        ? (positionUs * frameRateX100_ + 50000000LL) / 100000000LL + 1
        : 1;
    const int frameTotal = totalFrames_ > 0 ? totalFrames_ : 1;
    progress_->setValue(static_cast<int>(qBound<qint64>(1, frameIndex, frameTotal)));
    auto* sdk = static_cast<ArtNetSdk*>(sdk_);
    ans_set_timecode(sdk, positionUs, 0);
#else
    Q_UNUSED(elapsed_);
#endif
}

void ReplayPage::stopPlayback()
{
    timer_->stop();
#if defined(SP_HAVE_ARTNET_SDK)
    if (sdk_ != nullptr) {
        auto* sdk = static_cast<ArtNetSdk*>(sdk_);
        ans_blackout(sdk);
        ans_stop_outputs(sdk);
        ans_destroy(sdk);
        sdk_ = nullptr;
    }
#endif
    sdk_ = nullptr;
    updateButtons();
}

void ReplayPage::updateButtons()
{
    startButton_->setText(sdk_ != nullptr ? QStringLiteral("停止重演")
                                          : QStringLiteral("开始重演"));
    startButton_->setEnabled(!fileEdit_->text().isEmpty());
    if (universeStartSpin_ != nullptr) {
        universeStartSpin_->setEnabled(sdk_ == nullptr);
    }
    if (universeCountSpin_ != nullptr) {
        universeCountSpin_->setEnabled(sdk_ == nullptr);
    }
    if (outputModeCombo_ != nullptr) {
        outputModeCombo_->setEnabled(sdk_ == nullptr);
    }
    if (dmxPortEdit_ != nullptr) {
        dmxPortEdit_->setEnabled(sdk_ == nullptr);
    }
    if (dmxBaudSpin_ != nullptr) {
        dmxBaudSpin_->setEnabled(sdk_ == nullptr);
    }
}

} // namespace syncplayer::lighting_ui
