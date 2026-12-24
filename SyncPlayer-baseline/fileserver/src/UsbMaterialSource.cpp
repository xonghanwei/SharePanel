#include "syncplayer/fileserver/UsbMaterialSource.h"

#include <QDir>
#include <QDirIterator>
#include <QFileInfo>
#include <QStorageInfo>

#if defined(_WIN32)
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

namespace syncplayer::fileserver {
namespace {

bool isMediaFile(const QString& path)
{
    static const QStringList extensions{
        QStringLiteral("mp4"), QStringLiteral("mkv"), QStringLiteral("mov"),
        QStringLiteral("avi"), QStringLiteral("mp3"), QStringLiteral("wav"),
        QStringLiteral("jpg"), QStringLiteral("jpeg"), QStringLiteral("png"),
        QStringLiteral("m4v"), QStringLiteral("flac"), QStringLiteral("aac"),
    };
    return extensions.contains(QFileInfo(path).suffix().toLower());
}

bool isRemovableVolume(const QStorageInfo& storage)
{
#if defined(_WIN32)
    const QString root = QDir::toNativeSeparators(storage.rootPath());
    return GetDriveTypeW(reinterpret_cast<LPCWSTR>(root.utf16())) == DRIVE_REMOVABLE;
#else
    (void)storage;
    return false;
#endif
}

} // namespace

QStringList findUsbMaterialFiles()
{
    QStringList files;
    const QList<QStorageInfo> volumes = QStorageInfo::mountedVolumes();
    for (const QStorageInfo& storage : volumes) {
        if (!storage.isValid() || !storage.isReady() || !isRemovableVolume(storage)) {
            continue;
        }
        const QString directory = QDir(storage.rootPath()).filePath(QStringLiteral("files"));
        if (!QDir(directory).exists()) {
            continue;
        }
        QDirIterator iterator(directory, QDir::Files | QDir::NoSymLinks,
                              QDirIterator::Subdirectories);
        while (iterator.hasNext()) {
            const QString path = iterator.next();
            if (isMediaFile(path)) {
                files.push_back(path);
            }
        }
    }
    files.removeDuplicates();
    return files;
}

} // namespace syncplayer::fileserver
