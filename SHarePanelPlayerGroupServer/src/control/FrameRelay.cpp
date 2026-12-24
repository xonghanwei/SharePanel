#include "control/FrameRelay.h"

#include <QCryptographicHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>

#include <algorithm>

#include "control/PlayerFrameModel.h"
#include "syncplayer/transport/MonoClock.h"

namespace spgs::control {

namespace {

constexpr std::uint64_t kAssemblyTtlUs = 15ull * 1000ull * 1000ull;

QByteArray sha256Hex(const QByteArray& data)
{
    return QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex();
}

} // namespace

FrameRelay::FrameRelay(std::size_t maxAssemblies,
                       std::size_t maxFrameBytes)
    : maxAssemblies_(std::max<std::size_t>(1, maxAssemblies)),
      maxFrameBytes_(std::max<std::size_t>(4096, maxFrameBytes))
{
}

void FrameRelay::pruneAssemblies()
{
    const std::uint64_t nowUs = syncplayer::transport::steadyNowMonoUs();
    QString expiredKey;
    for (auto it = assemblies_.constBegin(); it != assemblies_.constEnd(); ++it) {
        if (nowUs > it->createdUs &&
            nowUs - it->createdUs > kAssemblyTtlUs) {
            expiredKey = it.key();
            break;
        }
    }
    if (!expiredKey.isEmpty()) {
        assemblies_.remove(expiredKey);
    }
    while (static_cast<std::size_t>(assemblies_.size()) > maxAssemblies_) {
        QString oldestKey;
        std::uint64_t oldestUs = UINT64_MAX;
        for (auto it = assemblies_.constBegin(); it != assemblies_.constEnd(); ++it) {
            if (it->createdUs < oldestUs) {
                oldestUs = it->createdUs;
                oldestKey = it.key();
            }
        }
        if (oldestKey.isEmpty()) {
            break;
        }
        assemblies_.remove(oldestKey);
    }
}

void FrameRelay::recordComplete(RelayFrame frame)
{
    latest_.insert(frame.guid, std::move(frame));
    while (static_cast<std::size_t>(latest_.size()) > maxAssemblies_) {
        QString oldestGuid;
        std::int64_t oldestTs = INT64_MAX;
        for (auto it = latest_.constBegin(); it != latest_.constEnd(); ++it) {
            if (it->timestampUs < oldestTs) {
                oldestTs = it->timestampUs;
                oldestGuid = it.key();
            }
        }
        if (oldestGuid.isEmpty()) {
            break;
        }
        latest_.remove(oldestGuid);
    }
}

bool FrameRelay::handlePayload(const QByteArray& json, std::string* error)
{
    QJsonParseError parseError{};
    const QJsonDocument doc = QJsonDocument::fromJson(json, &parseError);
    if (!doc.isObject()) {
        if (error) *error = "frame payload is not a JSON object";
        return false;
    }
    const QJsonObject object = doc.object();
    const std::string kind =
        object.value(QStringLiteral("kind")).toString().toStdString();
    pruneAssemblies();

    // 播放器没有真实视频帧时主动清帧，电视墙显示“无信号”而不是残留画面。
    if (kind == kKindFrameClear) {
        const QString guid = object.value(QStringLiteral("guid")).toString();
        if (guid.isEmpty()) {
            if (error) *error = "frame clear requires guid";
            return false;
        }
        latest_.remove(guid);
        for (auto it = assemblies_.begin(); it != assemblies_.end();) {
            if (it.value().frame.guid == guid) {
                it = assemblies_.erase(it);
            } else {
                ++it;
            }
        }
        return true;
    }

    if (kind == kKindFrameOffer) {
        PlayerFrameOffer offer;
        if (!decodeFrameOffer(json, &offer, error)) {
            return false;
        }
        if (offer.size > maxFrameBytes_ ||
            offer.totalChunks > 256 ||
            offer.width <= 0 || offer.height > 8192 ||
            offer.width > 8192 || offer.height <= 0) {
            if (error) *error = "frame offer exceeds limits";
            return false;
        }
        const QString frameId = QString::fromStdString(offer.frameId);
        Assembly assembly;
        assembly.frame.guid = QString::fromStdString(offer.guid);
        assembly.frame.groupId = offer.groupId;
        assembly.frame.roomId = offer.roomId;
        assembly.frame.frameId = frameId;
        assembly.frame.width = offer.width;
        assembly.frame.height = offer.height;
        assembly.frame.size = offer.size;
        assembly.frame.totalChunks = offer.totalChunks;
        assembly.frame.timestampUs = offer.timestampUs;
        assembly.frame.primary = offer.primary;
        assembly.data.reserve(static_cast<int>(offer.size));
        assembly.createdUs = syncplayer::transport::steadyNowMonoUs();
        assemblies_.insert(frameId, std::move(assembly));
        return true;
    }
    if (kind == kKindFrameChunk) {
        PlayerFrameChunk chunk;
        if (!decodeFrameChunk(json, &chunk, error)) {
            return false;
        }
        const QString frameId = QString::fromStdString(chunk.frameId);
        auto it = assemblies_.find(frameId);
        if (it == assemblies_.end()) {
            if (error) *error = "unknown frameId for chunk";
            return false;
        }
        Assembly& assembly = it.value();
        if (chunk.total != assembly.frame.totalChunks ||
            chunk.index >= assembly.frame.totalChunks ||
            static_cast<std::size_t>(assembly.data.size() + chunk.data.size()) >
                maxFrameBytes_) {
            if (error) *error = "frame chunk exceeds declared size";
            return false;
        }
        if (assembly.received.contains(chunk.index)) {
            return true;
        }
        assembly.received.insert(chunk.index, true);
        assembly.data.append(chunk.data);
        if (assembly.data.size() > static_cast<int>(assembly.frame.size)) {
            assemblies_.erase(it);
            if (error) *error = "frame data exceeds offer size";
            return false;
        }
        if (static_cast<std::uint32_t>(assembly.received.size()) ==
                chunk.total &&
            assembly.data.size() == static_cast<int>(assembly.frame.size)) {
            RelayFrame complete = assembly.frame;
            complete.jpeg = assembly.data;
            assemblies_.erase(it);
            recordComplete(std::move(complete));
        }
        return true;
    }
    return false;
}

QByteArray FrameRelay::latestFrame(const std::string& guid) const
{
    const auto it = latest_.constFind(QString::fromStdString(guid));
    return it == latest_.constEnd() ? QByteArray{} : it->jpeg;
}

QList<RelayFrame> FrameRelay::latestFrames() const
{
    QList<RelayFrame> result;
    for (auto it = latest_.constBegin(); it != latest_.constEnd(); ++it) {
        result.append(it.value());
    }
    std::sort(result.begin(), result.end(), [](const RelayFrame& a,
                                               const RelayFrame& b) {
        return a.primary == b.primary ? a.guid < b.guid : a.primary > b.primary;
    });
    return result;
}

QByteArray FrameRelay::toJson() const
{
    QJsonArray array;
    for (const auto& frame : latestFrames()) {
        QJsonObject object;
        object.insert(QStringLiteral("guid"), frame.guid);
        object.insert(QStringLiteral("groupId"),
                      static_cast<qint64>(frame.groupId));
        object.insert(QStringLiteral("roomId"),
                      static_cast<qint64>(frame.roomId));
        object.insert(QStringLiteral("frameId"), frame.frameId);
        object.insert(QStringLiteral("width"), frame.width);
        object.insert(QStringLiteral("height"), frame.height);
        object.insert(QStringLiteral("size"), static_cast<qint64>(frame.size));
        object.insert(QStringLiteral("timestampUs"),
                      static_cast<qint64>(frame.timestampUs));
        object.insert(QStringLiteral("primary"), frame.primary);
        object.insert(QStringLiteral("sha256"),
                      QString::fromLatin1(sha256Hex(frame.jpeg)));
        array.append(object);
    }
    return QJsonDocument(array).toJson(QJsonDocument::Compact);
}

} // namespace spgs::control
