#include "syncplayer/lighting_ui/LightingStudioController.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>

#include <utility>

namespace syncplayer::lighting_ui {
namespace {

lighting::LightingMediaKind mediaKindFromText(const QString& text)
{
    return text.compare(QStringLiteral("audio"), Qt::CaseInsensitive) == 0
        ? lighting::LightingMediaKind::Audio
        : lighting::LightingMediaKind::Video;
}

} // namespace

LightingStudioController::LightingStudioController(QString lightingDirectory,
                                                   QObject* parent)
    : QObject(parent)
    , lightingDirectory_(std::move(lightingDirectory))
    , store_(lightingDirectory_.toStdString())
{
}

bool LightingStudioController::load(QString* detail)
{
    std::string error;
    if (!store_.load(&error)) {
        if (detail != nullptr) {
            *detail = QString::fromStdString(error);
        }
        return false;
    }

    const QString bindingsPath = QDir(lightingDirectory_).filePath(QStringLiteral("bindings.json"));
    if (QFile::exists(bindingsPath)) {
        std::string migrationDetail;
        if (!store_.migrateBindings(bindingsPath.toStdString(), &migrationDetail)) {
            if (detail != nullptr) {
                *detail = QString::fromStdString(migrationDetail);
            }
            return false;
        }
    }
    return true;
}

QString LightingStudioController::filesDirectory() const
{
    return QDir(lightingDirectory_).filePath(QStringLiteral("files"));
}

QVector<lighting::LightingFileInfo> LightingStudioController::scanFiles(QString* detail) const
{
    std::string error;
    std::vector<lighting::LightingFileInfo> files = store_.scanFiles(&error);
    if (!error.empty() && detail != nullptr) {
        *detail = QString::fromStdString(error);
    }
    QVector<lighting::LightingFileInfo> result;
    result.reserve(static_cast<int>(files.size()));
    for (lighting::LightingFileInfo& file : files) {
        result.push_back(std::move(file));
    }
    return result;
}

const lighting::LightingEntry* LightingStudioController::associationForFile(
    const QString& fileName) const
{
    return store_.findByFileName(fileName.toStdString());
}

lighting::LightingEntryResult LightingStudioController::associateFile(
    const QString& fileName,
    const QString& name,
    const LightingMaterialOption& material,
    qint64 timecodeOffsetUs)
{
    lighting::LightingEntryResult result = store_.associateFile(
        fileName.toStdString(),
        name.toStdString(),
        material.materialId.toStdString(),
        material.materialHash.toStdString(),
        static_cast<std::uint16_t>(material.frameRateX100),
        mediaKindFromText(material.mediaKind),
        static_cast<std::int64_t>(timecodeOffsetUs));
    if (result.ok) {
        emit libraryChanged();
    }
    return result;
}

bool LightingStudioController::updateAssociation(const QString& entryId,
                                                 const QString& name,
                                                 qint64 timecodeOffsetUs,
                                                 QString* detail)
{
    std::string error;
    if (!store_.updateEntry(entryId.toStdString(), name.toStdString(),
                            static_cast<std::int64_t>(timecodeOffsetUs), &error)) {
        if (detail != nullptr) {
            *detail = QString::fromStdString(error);
        }
        return false;
    }
    emit libraryChanged();
    return true;
}

bool LightingStudioController::removeAssociation(const QString& entryId, QString* detail)
{
    std::string error;
    if (!store_.removeEntry(entryId.toStdString(), &error)) {
        if (detail != nullptr) {
            *detail = QString::fromStdString(error);
        }
        return false;
    }
    emit libraryChanged();
    return true;
}

bool LightingStudioController::deleteFile(const QString& fileName, QString* detail)
{
    std::string error;
    if (!store_.deleteFile(fileName.toStdString(), &error)) {
        if (detail != nullptr) {
            *detail = QString::fromStdString(error);
        }
        return false;
    }
    emit libraryChanged();
    return true;
}

QString LightingStudioController::copyIntoLibrary(const QString& sourcePath,
                                                  QString* targetName,
                                                  QString* detail)
{
    QDir().mkpath(filesDirectory());
    const QFileInfo source(sourcePath);
    if (!source.exists() || !source.isFile()) {
        if (detail != nullptr) {
            *detail = QStringLiteral("文件不存在: %1").arg(sourcePath);
        }
        return {};
    }

    QString name = source.fileName();
    if (!name.endsWith(QStringLiteral(".artrec"), Qt::CaseInsensitive)) {
        name += QStringLiteral(".artrec");
    }
    QString candidate = name;
    int suffix = 1;
    while (QFile::exists(QDir(filesDirectory()).filePath(candidate))) {
        const QString stem = QFileInfo(name).completeBaseName();
        candidate = QStringLiteral("%1_%2.artrec").arg(stem).arg(suffix++);
    }

    const QString target = QDir(filesDirectory()).filePath(candidate);
    if (!QFile::copy(sourcePath, target)) {
        if (detail != nullptr) {
            *detail = QStringLiteral("复制到灯光库失败: %1").arg(target);
        }
        return {};
    }
    if (targetName != nullptr) {
        *targetName = candidate;
    }
    return target;
}

QString LightingStudioController::defaultRecordingPath() const
{
    QDir().mkpath(filesDirectory());
    const QString stamp =
        QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd_HHmmss"));
    QString candidate = QStringLiteral("record_%1.artrec").arg(stamp);
    int suffix = 1;
    while (QFile::exists(QDir(filesDirectory()).filePath(candidate))) {
        candidate = QStringLiteral("record_%1_%2.artrec").arg(stamp).arg(suffix++);
    }
    return QDir(filesDirectory()).filePath(candidate);
}

void LightingStudioController::setMaterialOptions(QVector<LightingMaterialOption> options)
{
    materialOptions_ = std::move(options);
}

} // namespace syncplayer::lighting_ui
