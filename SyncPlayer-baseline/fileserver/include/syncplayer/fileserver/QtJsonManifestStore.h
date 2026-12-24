#pragma once

#include <QString>

#include "syncplayer/fileserver/IManifestStore.h"

namespace syncplayer::fileserver {

class QtJsonManifestStore final : public IManifestStore {
public:
    explicit QtJsonManifestStore(QString path);

    bool load(ManifestData& data, std::string& error) override;
    bool save(const ManifestData& data, std::string& error) override;
    const QString& path() const noexcept { return path_; }

private:
    QString path_;
};

} // namespace syncplayer::fileserver
