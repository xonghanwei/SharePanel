#include "syncplayer/lighting_ui/ReplayDialog.h"

#include <QFileInfo>
#include <QVBoxLayout>

#include "syncplayer/lighting_ui/LightingStudioController.h"
#include "syncplayer/lighting_ui/ReplayPage.h"

namespace syncplayer::lighting_ui {

ReplayDialog::ReplayDialog(LightingStudioController& controller, QWidget* parent)
    : QDialog(parent)
{
    setWindowTitle(QStringLiteral("试演灯光节目"));
    setMinimumSize(640, 560);
    auto* layout = new QVBoxLayout(this);
    page_ = new ReplayPage(controller, this);
    layout->addWidget(page_);
}

void ReplayDialog::openAsset(const QString& filePath)
{
    setWindowTitle(QStringLiteral("试演 - %1").arg(QFileInfo(filePath).fileName()));
    page_->selectAsset(filePath);
    exec();
}

} // namespace syncplayer::lighting_ui
