#include "control/RoomManagerRegistry.h"

#include <QCommandLineParser>
#include <QCoreApplication>
#include <QEventLoop>
#include <QTimer>

#include <cstdio>

namespace spgs::control {

RoomManagerRegistry::RoomManagerRegistry()
    : sc::groupserver::GroupServerRegistryBase(
          RoomManager::kIdentity, spgs::config::kDefaultMaxRooms)
{
}

RoomManagerRegistry::~RoomManagerRegistry()
{
    closeAll();
}

std::string RoomManagerRegistry::startAll(
    const QVector<spgs::config::RoomConfig>& configs,
    RoomManager::StartOptions options,
    const QCommandLineParser* parser,
    std::uint32_t maxRooms)
{
    if (static_cast<std::uint32_t>(configs.size()) > maxRooms) {
        return "config.rooms has " + std::to_string(configs.size()) +
               " entries, exceeding maxRooms=" + std::to_string(maxRooms);
    }
    setMaxGroups(maxRooms);

    // A single room keeps full CLI/env override compatibility. Multi-room
    // configs use per-room values exclusively so one CLI port cannot collide
    // across rooms.
    const QCommandLineParser* effectiveParser =
        configs.size() == 1 ? parser : nullptr;

    for (const spgs::config::RoomConfig& config : configs) {
        auto room = std::make_unique<RoomManager>(config);
        options.parser = effectiveParser;
        const std::string error = room->start(options);
        if (!error.empty()) {
            room->setStatusError(QString::fromStdString(error));
            closeAll();
            return error;
        }
        RoomManager* raw = room.get();
        rooms_.push_back(std::move(room));
        addUnit(raw);
    }
    return {};
}

RoomManager* RoomManagerRegistry::findByGroupId(std::uint32_t groupId)
{
    for (auto& room : rooms_) {
        if (room && room->groupId() == groupId) {
            return room.get();
        }
    }
    return nullptr;
}

const RoomManager* RoomManagerRegistry::findByGroupId(std::uint32_t groupId) const
{
    for (const auto& room : rooms_) {
        if (room && room->groupId() == groupId) {
            return room.get();
        }
    }
    return nullptr;
}

void RoomManagerRegistry::notifyOfflineAll(
    const std::function<void(std::uint32_t, bool, const std::string&)>& callback,
    int timeoutMs)
{
    for (auto it = rooms_.rbegin(); it != rooms_.rend(); ++it) {
        RoomManager* room = it->get();
        if (!room || !room->uplinkEnabled()) {
            continue;
        }
        QEventLoop loop;
        room->notifyOffline([&](bool ok, const std::string& error) {
            std::printf("[player-gs] group=%u offline notice answered ok=%d error=%s\n",
                        room->groupId(), ok ? 1 : 0, error.c_str());
            if (callback) {
                callback(room->groupId(), ok, error);
            }
            loop.quit();
        });
        QTimer::singleShot(timeoutMs, &loop, [&loop, room]() {
            std::fprintf(stderr, "[player-gs] group=%u offline notice timed out\n",
                         room->groupId());
            loop.quit();
        });
        loop.exec();
    }
    closeAll();
}

void RoomManagerRegistry::closeAll()
{
    for (auto it = rooms_.rbegin(); it != rooms_.rend(); ++it) {
        if (*it) {
            (*it)->close();
        }
    }
    rooms_.clear();
    clearUnits();
}

} // namespace spgs::control
