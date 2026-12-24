#pragma once

#include <QFileSystemWatcher>
#include <QObject>
#include <QString>

#include <string>
#include <vector>

#include "syncplayer/fileserver/FileTypes.h"
#include "syncplayer/fileserver/QtJsonManifestStore.h"

namespace syncplayer::servercore {

// 服务端只读素材库视图：直接读独立 sp_fileserver 写出的 catalog.json，
// 不再内嵌 FileServer、也不走文件通道协议。
class LocalMaterialLibrary final : public QObject {
    Q_OBJECT

public:
    explicit LocalMaterialLibrary(QString root, QObject* parent = nullptr);

    // 读取 catalog.json 与 lighting/catalog.json；文件暂不存在时返回空库。
    bool load(QString* error);

    const std::vector<fileserver::MaterialEntry>& materials() const noexcept
    {
        return materials_;
    }
    const std::vector<fileserver::MaterialEntry>& lightingMaterials() const noexcept
    {
        return lightingMaterials_;
    }
    std::uint64_t revision() const noexcept { return revision_; }
    std::uint64_t lightingRevision() const noexcept { return lightingRevision_; }

    const fileserver::MaterialEntry* find(const std::string& materialHash) const;
    const fileserver::MaterialEntry* findLighting(const std::string& materialHash) const;
    const fileserver::MaterialEntry* findAny(const std::string& materialHash) const;

    QString root() const { return root_; }

signals:
    // 清单文件变化并重新加载后发出，供房间目录刷新播放列表。
    void libraryChanged();

private:
    void onCatalogFileChanged(const QString& path);
    void watchFiles();

    QString root_;
    fileserver::QtJsonManifestStore materialStore_;
    fileserver::QtJsonManifestStore lightingStore_;
    QFileSystemWatcher watcher_;
    std::vector<fileserver::MaterialEntry> materials_;
    std::vector<fileserver::MaterialEntry> lightingMaterials_;
    std::uint64_t revision_ = 0;
    std::uint64_t lightingRevision_ = 0;
};

} // namespace syncplayer::servercore
