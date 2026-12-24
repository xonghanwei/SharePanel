#pragma once

#include <QHash>
#include <QString>
#include <QVector>
#include <QWidget>

#include "syncplayer/lighting/LightingAssetStore.h"
#include "syncplayer/lighting_ui/LightingStudioController.h"

class QLabel;
class QTableWidget;

namespace syncplayer::lighting_ui {

class LightingStudioController;

// 服务端灯光库页：列出灯光库目录中的 .artrec，并维护一对一的素材关联。
class AssetLibraryPage final : public QWidget {
    Q_OBJECT

public:
    explicit AssetLibraryPage(LightingStudioController& controller,
                              QWidget* parent = nullptr);

    void reload(const QString& selectFileName = QString());
    // 录制产物的起播点：建立该文件的灯光条目时作为 timecodeOffsetUs。
    void setPendingTimecodeOffset(const QString& fileName, qint64 offsetUs);

signals:
    void replayRequested(const QString& filePath);
    void recordRequested();
    void statusMessage(const QString& text);

private slots:
    void addLightingFile();
    void addAssociation();
    void editAssociation();
    void removeAssociation();
    void deleteLightingFile();
    void replayLighting();
    void onSelectionChanged();

private:
    struct Row {
        lighting::LightingFileInfo file;
        bool hasEntry = false;
        lighting::LightingEntry entry;
    };

    void buildUi();
    void fillTable(const QString& selectFileName);
    int selectedRow() const;
    const Row* rowAt(int index) const;
    LightingMaterialOption chooseMaterial(const QString& currentId,
                                          bool* accepted);
    bool editAssociationDialog(const QString& fileName,
                               const QString& defaultName,
                               qint64 defaultOffsetMs,
                               QString* name,
                               qint64* offsetMs);

    LightingStudioController& controller_;
    QTableWidget* table_ = nullptr;
    QLabel* summaryLabel_ = nullptr;
    QVector<Row> rows_;
    QHash<QString, qint64> pendingOffsetsUs_;
};

} // namespace syncplayer::lighting_ui
