#pragma once

#include <QDir>
#include <QFileInfo>
#include <QString>

#include <cstdint>
#include <string>

namespace spgs::control {

struct RoomMediaLayout {
    QString root;
    QString audioDir;
    QString videoDir;
    QString lightingDir;
    QString incomingDir;
    std::string error;

    bool ok() const { return error.empty(); }
};

// Creates <dataRoot>/<mediaBaseDir>/room-<roomId>-<groupId>/{音频,视频,灯光,incoming}.
// mediaBaseDir defaults to "media"; an empty value places room directories
// directly under dataRoot so an external FileServer store can be shared.
RoomMediaLayout ensureRoomMediaLayout(const QString& dataRoot,
                                      std::uint32_t roomId,
                                      std::uint32_t groupId,
                                      const QString& mediaBaseDir = QStringLiteral("media"));

// Canonical category name (音频 / 视频 / 灯光); empty on invalid input.
QString normalizeMediaCategory(const QString& category);

// Validates a relative path inside a room category; rejects "..", absolute
// paths, drive letters and escaped roots.
bool validateMediaRelativePath(const QString& category,
                               const QString& relativePath,
                               std::string* error = nullptr);

// Resolves a validated relative path under <roomRoot>/<category>/.
QString resolveMediaPath(const QString& roomRoot,
                         const QString& category,
                         const QString& relativePath);

} // namespace spgs::control
