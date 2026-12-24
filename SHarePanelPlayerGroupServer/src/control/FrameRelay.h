#pragma once

#include <QByteArray>
#include <QHash>
#include <QList>
#include <QString>

#include <cstddef>
#include <cstdint>
#include <string>

namespace spgs::control {

struct RelayFrame {
    QString guid;
    std::uint32_t groupId = 0;
    std::uint32_t roomId = 1;
    QString frameId;
    int width = 0;
    int height = 0;
    std::uint64_t size = 0;
    std::uint32_t totalChunks = 0;
    std::int64_t timestampUs = 0;
    bool primary = false;
    QByteArray jpeg;
};

// Reassembles chunked JPEG frames reported by online players and keeps the
// latest complete frame per player for monitor TV wall display.
class FrameRelay final {
public:
    explicit FrameRelay(std::size_t maxAssemblies = 64,
                        std::size_t maxFrameBytes = 2u * 1024u * 1024u);

    bool handlePayload(const QByteArray& json, std::string* error = nullptr);

    QByteArray latestFrame(const std::string& guid) const;
    QList<RelayFrame> latestFrames() const; // latest complete frame per guid
    QByteArray toJson() const;              // metadata for /api/players
    std::size_t activeAssemblies() const { return assemblies_.size(); }

private:
    struct Assembly {
        RelayFrame frame;
        QByteArray data;
        QHash<std::uint32_t, bool> received;
        std::uint64_t createdUs = 0;
    };

    void pruneAssemblies();
    void recordComplete(RelayFrame frame);

    QHash<QString, Assembly> assemblies_;
    QHash<QString, RelayFrame> latest_;
    std::size_t maxAssemblies_;
    std::size_t maxFrameBytes_;
};

} // namespace spgs::control
