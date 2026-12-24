#pragma once

#include <QtGlobal>

#include <QString>
#include <QStringList>

#include <cstdint>
#include <memory>
#include <vector>

#include "syncplayer/protocol/WireTypes.h"

#include "ServerViewData.h"
#include "UiKind.h"

namespace syncplayer::model {
struct SyncState;
}

namespace syncplayer::serverui {

// UI 宿主：只暴露“只读视图数据 + 命令”两类能力。
// 四种 UI 实现都只依赖本接口，不得持有、访问任何业务对象。
class IServerUiHost {
public:
    virtual ~IServerUiHost() = default;

    // ---- 只读视图 ----
    // observedRoom 仅用于“选中房间阶段变更”观察日志，不参与业务判定。
    virtual servercore::ServerViewData view(protocol::RoomId observedRoom = 0) = 0;
    virtual std::vector<servercore::MaterialView> materialSnapshot() = 0;
    // 状态聚合根：UI 从根向下按分类取值（迁移期与 ServerViewData 并存）。
    virtual model::SyncState syncState() = 0;

    // ---- 命令 ----
    virtual servercore::CommandResult relisten(const QString& bindAddress,
                                               quint16 port) = 0;
    virtual servercore::CommandResult setRoomMode(protocol::RoomId roomId,
                                                  std::uint8_t mode) = 0;
    // R-04/D2：主播手动起播；管家校验素材、全员回执与阶段，可早于首窗/轮间窗口。
    virtual servercore::CommandResult manualStart(protocol::RoomId roomId) = 0;
    virtual bool kickSession(protocol::RoomId roomId, protocol::Role role,
                             protocol::Guid sessionId) = 0;
    virtual void setPortVolume(protocol::RoomId roomId, protocol::Role role,
                               protocol::Guid sessionId, int volume,
                               bool muted) = 0;
    virtual void rescanMaterials() = 0;
    virtual servercore::CommandResult deleteMaterial(const QString& sha256) = 0;
    virtual void startMaterialImport(const QStringList& inputs) = 0;
    virtual void addUsbMaterials() = 0;
    virtual void setLightingLibrary(protocol::LightingLibrary message) = 0;
};

// UI 实现：只负责显示视图与调用宿主命令。
class IServerUi {
public:
    virtual ~IServerUi() = default;

    virtual void show() = 0;
    virtual void stop() = 0;
};

// 工厂：由服务器根对象按配置选择唯一一种实现创建。
std::unique_ptr<IServerUi> createServerUi(UiKind kind, IServerUiHost& host);

} // namespace syncplayer::serverui
