#pragma once

#include <QList>
#include <QString>
#include <QVector>
#include <QWidget>

class QCheckBox;
class QComboBox;
class QElapsedTimer;
class QLabel;
class QLineEdit;
class QProgressBar;
class QPushButton;
class QSpinBox;
class QTimer;
class QWidget;

namespace syncplayer::lighting_ui {

class LightingStudioController;

class ReplayPage final : public QWidget {
    Q_OBJECT

public:
    explicit ReplayPage(LightingStudioController& controller,
                        QWidget* parent = nullptr);
    ~ReplayPage() override;

    void selectAsset(const QString& filePath);

private slots:
    void chooseFile();
    void refreshInfo();
    void togglePlayback();
    void onTimer();

private:
    struct Info {
        bool ok = false;
        int frameRateX100 = 0;
        int totalFrames = 0;
        qint64 totalDurationUs = 0;
        int universeCount = 0;
        QVector<int> encodedUniverses;
        QString detail;
    };

    Info readInfo(const QString& path);
    // 按“起始域 + 数量”刷新范围提示，并收窄数量上限
    void updateUniverseRange();
    // 按输出方式（Art-Net / DMX512）切换参数区显示
    void updateOutputModeUi();
    QList<int> selectedUniverses() const;
    bool applyUniverseFilter(void* sdk, const QList<int>& selected);
    void stopPlayback();
    void updateButtons();

    LightingStudioController& controller_;
    QLineEdit* fileEdit_ = nullptr;
    QLabel* infoLabel_ = nullptr;
    QSpinBox* universeStartSpin_ = nullptr;
    QSpinBox* universeCountSpin_ = nullptr;
    QLabel* universeRangeLabel_ = nullptr;
    QCheckBox* outputCheck_ = nullptr;
    QComboBox* outputModeCombo_ = nullptr;
    QWidget* artnetParams_ = nullptr;
    QWidget* dmxParams_ = nullptr;
    QLabel* dmxBindLabel_ = nullptr;
    QLineEdit* dmxPortEdit_ = nullptr;
    QSpinBox* dmxBaudSpin_ = nullptr;
    QLineEdit* ipEdit_ = nullptr;
    QSpinBox* portSpin_ = nullptr;
    QPushButton* startButton_ = nullptr;
    QProgressBar* progress_ = nullptr;
    QTimer* timer_ = nullptr;
    QElapsedTimer* elapsed_ = nullptr;
    void* sdk_ = nullptr;
    qint64 totalDurationUs_ = 0;
    int totalFrames_ = 0;
    int frameRateX100_ = 0;
};

} // namespace syncplayer::lighting_ui
