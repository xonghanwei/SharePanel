#pragma once

#include <QDialog>
#include <QString>

namespace syncplayer::lighting_ui {

class LightingStudioController;
class ReplayPage;

// 试演小窗：内嵌现有 ReplayPage（Universe 勾选 + 输出过滤）。
class ReplayDialog final : public QDialog {
    Q_OBJECT

public:
    explicit ReplayDialog(LightingStudioController& controller,
                          QWidget* parent = nullptr);

    void openAsset(const QString& filePath);

private:
    ReplayPage* page_ = nullptr;
};

} // namespace syncplayer::lighting_ui
