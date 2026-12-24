#include "control/RoomMediaLayout.h"

#include <QRegularExpression>
#include <QStringList>

namespace spgs::control {

namespace {

constexpr const char* kAudio = "音频";
constexpr const char* kVideo = "视频";
constexpr const char* kLighting = "灯光";
constexpr const char* kIncoming = "incoming";

QString joinPath(const QString& base, const QString& name)
{
    return QDir(base).filePath(name);
}

bool ensureDir(const QString& path, std::string* error)
{
    QDir dir(path);
    if (!dir.exists() && !QDir().mkpath(path)) {
        if (error) {
            *error = "cannot create directory " + path.toStdString();
        }
        return false;
    }
    return true;
}

} // namespace

QString normalizeMediaCategory(const QString& category)
{
    const QString trimmed = category.trimmed();
    if (trimmed == QString::fromUtf8(kAudio) ||
        trimmed.compare(QStringLiteral("audio"), Qt::CaseInsensitive) == 0) {
        return QString::fromUtf8(kAudio);
    }
    if (trimmed == QString::fromUtf8(kVideo) ||
        trimmed.compare(QStringLiteral("video"), Qt::CaseInsensitive) == 0) {
        return QString::fromUtf8(kVideo);
    }
    if (trimmed == QString::fromUtf8(kLighting) ||
        trimmed.compare(QStringLiteral("lighting"), Qt::CaseInsensitive) == 0 ||
        trimmed.compare(QStringLiteral("light"), Qt::CaseInsensitive) == 0) {
        return QString::fromUtf8(kLighting);
    }
    return {};
}

bool validateMediaRelativePath(const QString& category,
                               const QString& relativePath,
                               std::string* error)
{
    if (normalizeMediaCategory(category).isEmpty()) {
        if (error) *error = "category must be one of 音频/视频/灯光";
        return false;
    }
    const QString path = relativePath.trimmed();
    if (path.isEmpty() || path.contains(QChar('\0')) ||
        path.startsWith('/') || path.startsWith('\\') ||
        (path.size() >= 2 && path.at(1) == QChar(':'))) {
        if (error) *error = "invalid relative path";
        return false;
    }
    const QStringList segments = path.split(QRegularExpression(QStringLiteral("[/\\\\]")));
    for (const QString& segment : segments) {
        if (segment.isEmpty() || segment == QStringLiteral(".") ||
            segment == QStringLiteral("..")) {
            if (error) *error = "path traversal is not allowed";
            return false;
        }
    }
    return true;
}

QString resolveMediaPath(const QString& roomRoot,
                         const QString& category,
                         const QString& relativePath)
{
    const QString normalized = normalizeMediaCategory(category);
    if (normalized.isEmpty() ||
        !validateMediaRelativePath(normalized, relativePath, nullptr)) {
        return {};
    }
    const QString base = QDir::cleanPath(joinPath(joinPath(roomRoot, normalized),
                                                  QStringLiteral(".")));
    const QString resolved = QDir::cleanPath(joinPath(base, relativePath.trimmed()));
    if (!resolved.startsWith(base + QStringLiteral("/"))) {
        return {};
    }
    return resolved;
}

RoomMediaLayout ensureRoomMediaLayout(const QString& dataRoot,
                                      std::uint32_t roomId,
                                      std::uint32_t groupId,
                                      const QString& mediaBaseDir)
{
    RoomMediaLayout out;
    const QString base = mediaBaseDir.trimmed().isEmpty()
        ? dataRoot
        : joinPath(dataRoot, mediaBaseDir.trimmed());
    out.root = joinPath(base,
                        QStringLiteral("room-%1-%2").arg(roomId).arg(groupId));
    out.audioDir = joinPath(out.root, QString::fromUtf8(kAudio));
    out.videoDir = joinPath(out.root, QString::fromUtf8(kVideo));
    out.lightingDir = joinPath(out.root, QString::fromUtf8(kLighting));
    out.incomingDir = joinPath(out.root, QString::fromUtf8(kIncoming));
    if (!ensureDir(out.root, &out.error) ||
        !ensureDir(out.audioDir, &out.error) ||
        !ensureDir(out.videoDir, &out.error) ||
        !ensureDir(out.lightingDir, &out.error) ||
        !ensureDir(out.incomingDir, &out.error)) {
        return out;
    }
    return out;
}

} // namespace spgs::control
