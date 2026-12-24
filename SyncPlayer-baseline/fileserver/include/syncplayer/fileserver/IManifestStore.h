#pragma once

#include <string>

#include "syncplayer/fileserver/FileTypes.h"

namespace syncplayer::fileserver {

class IManifestStore {
public:
    virtual ~IManifestStore() = default;

    virtual bool load(ManifestData& data, std::string& error) = 0;
    virtual bool save(const ManifestData& data, std::string& error) = 0;
};

} // namespace syncplayer::fileserver
