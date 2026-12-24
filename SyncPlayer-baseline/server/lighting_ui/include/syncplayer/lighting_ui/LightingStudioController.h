#pragma once

#include <QObject>
#include <QString>
#include <QVector>

#include "syncplayer/lighting/LightingAssetStore.h"

namespace syncplayer::lighting_ui {

// 服务端可选素材（由 ServerWindow 注入）；未注入时界面允许手填素材 ID。
struct LightingMaterialOption {
    QString materialId;
    QString materialHash;
    QString mediaKind; // "video" / "audio"
    int frameRateX100 = 0;
    QString displayName;
};

class LightingStudioController final : public QObject {
    Q_OBJECT

public:
    explicit LightingStudioController(QString lightingDirectory,
                                      QObject* parent = nullptr);

    bool load(QString* detail = nullptr);

    const QString& lightingDirectory() const noexcept { return lightingDirectory_; }
    QString filesDirectory() const;

    QVector<lighting::LightingFileInfo> scanFiles(QString* detail = nullptr) const;
    const lighting::LightingEntry* associationForFile(const QString& fileName) const;

    lighting::LightingEntryResult associateFile(const QString& fileName,
                                                const QString& name,
                                                const LightingMaterialOption& material,
                                                qint64 timecodeOffsetUs);
    bool updateAssociation(const QString& entryId,
                           const QString& name,
                           qint64 timecodeOffsetUs,
                           QString* detail = nullptr);
    bool removeAssociation(const QString& entryId, QString* detail = nullptr);
    bool deleteFile(const QString& fileName, QString* detail = nullptr);

    // 把外部 .artrec 复制进灯光库目录；不建立关联，文件在列表中显示为“未关联”。
    QString copyIntoLibrary(const QString& sourcePath, QString* targetName, QString* detail);

    QString defaultRecordingPath() const;

    void setMaterialOptions(QVector<LightingMaterialOption> options);
    const QVector<LightingMaterialOption>& materialOptions() const noexcept
    {
        return materialOptions_;
    }

signals:
    void libraryChanged();

private:
    QString lightingDirectory_;
    lighting::LightingAssetStore store_;
    QVector<LightingMaterialOption> materialOptions_;
};

} // namespace syncplayer::lighting_ui
