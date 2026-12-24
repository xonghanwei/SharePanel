#pragma once

#include <QVector>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "SharePanel/GroupServerBase/GroupServerRegistryBase.h"
#include "config/RoomManagerConfig.h"
#include "control/RoomManager.h"

class QCommandLineParser;

namespace spgs::control {

// Owns all RoomManager instances in one player group server process.
// Start order is config order; shutdown is reverse order so uplinks are
// withdrawn cleanly before per-room state is torn down.
class RoomManagerRegistry final
    : public sc::groupserver::GroupServerRegistryBase {
public:
    RoomManagerRegistry();
    ~RoomManagerRegistry() override;

    RoomManagerRegistry(const RoomManagerRegistry&) = delete;
    RoomManagerRegistry& operator=(const RoomManagerRegistry&) = delete;

    // Returns an empty string on success. On failure all already-started
    // rooms are closed before returning.
    std::string startAll(const QVector<spgs::config::RoomConfig>& configs,
                         RoomManager::StartOptions options,
                         const QCommandLineParser* parser,
                         std::uint32_t maxRooms = spgs::config::kDefaultMaxRooms);

    RoomManager* findByGroupId(std::uint32_t groupId);
    const RoomManager* findByGroupId(std::uint32_t groupId) const;
    const std::vector<std::unique_ptr<RoomManager>>& rooms() const noexcept
    {
        return rooms_;
    }
    bool empty() const noexcept { return rooms_.empty(); }
    std::size_t size() const noexcept { return rooms_.size(); }
    std::uint32_t maxRooms() const noexcept { return maxGroups(); }

    // Inform the upper server that all rooms are going offline, then close.
    void notifyOfflineAll(
        const std::function<void(std::uint32_t, bool, const std::string&)>& callback,
        int timeoutMs);
    void closeAll();

private:
    std::vector<std::unique_ptr<RoomManager>> rooms_;
};

} // namespace spgs::control
