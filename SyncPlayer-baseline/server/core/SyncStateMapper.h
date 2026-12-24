#pragma once

#include <cstdint>
#include <vector>

#include "syncplayer/fileserver/FileTypes.h"
#include "syncplayer/lighting/LightingBindingStore.h"
#include "syncplayer/model/SyncState.h"
#include "syncplayer/protocol/WireTypes.h"

#include "ServerViewData.h"

namespace syncplayer::servercore {

// 组装 SyncState 所需的服务端只读输入。
// 所有指针都必须指向调用期间有效的对象；映射器不持有任何服务器对象。
struct SyncStateInputs {
    const ServerViewData* view = nullptr;
    std::uint64_t serverEpoch = 0;
    std::uint64_t revision = 0;
    std::uint64_t generatedAtMs = 0;
    // 灯光库明细（通常来自 ServerCore 缓存的 protocol::LightingLibrary）。
    const std::vector<protocol::LightingLibraryEntry>* lightingEntries = nullptr;
    // 灯光文件清单（每项含 SHA-256/大小），用于补全 lightingEntry。
    const std::vector<fileserver::MaterialEntry>* lightingFiles = nullptr;
    // 素材 ↔ 灯光关联表。
    const lighting::LightingBindingStore* lightingBindings = nullptr;
    std::uint64_t lightingRevision = 0;
};

// 单个房间：RoomView + 该房会话 → RoomState（含 lightingRef 解析）。
model::RoomState mapRoomState(const RoomView& room,
                              const std::vector<SessionView>& sessions,
                              std::uint64_t serverEpoch,
                              const lighting::LightingBindingStore* lightingBindings);

// 灯光库：条目 + 素材关联表。
model::LightingLibraryState mapLightingLibrary(const SyncStateInputs& inputs);

// 根对象：server / materials / lighting / rooms 四类一次性组装。
model::SyncState buildSyncState(const SyncStateInputs& inputs);

} // namespace syncplayer::servercore
