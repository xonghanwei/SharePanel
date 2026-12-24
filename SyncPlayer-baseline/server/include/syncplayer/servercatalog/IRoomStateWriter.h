#pragma once

#include <cstdint>

#include "syncplayer/protocol/WireTypes.h"
#include "syncplayer/servercatalog/RoomState.h"

namespace syncplayer::servercatalog {

// P4：房间状态写入口。外部（编排层/接口调用方）只经此接口改状态，
// RoomManager 在运行时建立后提供实现，旧路径仍保留。
class IRoomStateWriter {
public:
    virtual ~IRoomStateWriter() = default;

    virtual RoomStatus ensureMode(std::uint8_t syncStrictness) = 0;
    virtual RoomStatus prepare(const protocol::Prepare& prepare) = 0;
    virtual RoomStatus scheduled(const protocol::Scheduled& scheduled) = 0;
    virtual const RoomState& state() const = 0;
};

// 按房提供写入口；未启用或运行时尚未创建的房间返回 nullptr，调用方回退旧路径。
class IRoomStateWriterProvider {
public:
    virtual ~IRoomStateWriterProvider() = default;

    virtual IRoomStateWriter* stateWriterFor(protocol::RoomId roomId) = 0;
};

} // namespace syncplayer::servercatalog
