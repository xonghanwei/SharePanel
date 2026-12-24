#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "syncplayer/observability/ExceptionLog.h"
#include "syncplayer/servercatalog/RoomMirror.h"
#include "syncplayer/servercatalog/RoomRuntime.h"
#include "syncplayer/servercatalog/RoomSessionEnded.h"
#include "syncplayer/servercatalog/ServerExceptionQueue.h"
#include "syncplayer/servercatalog/ServerJobScheduler.h"
#include "syncplayer/servercatalog/ServerJobTypes.h"
#include "syncplayer/servercatalog/ServerRoomManager.h"
#include "syncplayer/servercatalog/ServerRoomManagerIndex.h"
#include "syncplayer/servercatalog/ServerRoomTransport.h"
#include "syncplayer/session/IServerRoomAdmission.h"
#include "syncplayer/session/IServerRoomCommandQueue.h"
#include "syncplayer/session/IServerRoomLifecycleSink.h"
#include "syncplayer/session/IServerRoomSwitchCoordinator.h"
#include "syncplayer/session/ServerSessionService.h"

namespace syncplayer::storage {
class IRoomStateStore;
}

namespace syncplayer::servercatalog {

// 会话层事件 → 新栈会话结束入口的边界适配器：只做字段搬运。
class ServerRoomSessionEndedAdapter final : public session::IServerRoomLifecycleSink {
public:
    explicit ServerRoomSessionEndedAdapter(IRoomSessionEndedSink& sink)
        : sink_(sink)
    {
    }

    void onServerRoomSessionEvent(const session::ServerRoomSessionEvent& event) override
    {
        RoomSessionEnded ended;
        ended.roomId = event.roomId;
        ended.role = event.role;
        ended.sessionId = event.sessionId;
        ended.generation = event.generation;
        ended.atMonoUs = event.atMonoUs;
        sink_.onRoomSessionEnded(ended);
    }

private:
    IRoomSessionEndedSink& sink_;
};

// 新栈唯一编排对象：房间集合、作业调度、会话结束路由、踢人、收尾、镜像与节拍、
// 房内状态同步只读查询。只引用新栈类型，不接触任何旧 Catalog/Registry/管家。
//
// 边界：
// - 房间状态唯一写者：本对象创建并持有的 ServerRoomManager；本对象只做编排。
// - 节拍：由会话层 tick 驱动本对象 onTick（单线程），不另起工作线程，避免双写。
// - 下行：只经 IServerRoomTransport；本对象不持有连接。
// - 查询：同步只读；取不到按空结果处理，不创建任何状态。
class ServerRoomCatalog final : public session::IServerSessionHost,
                                public session::IServerRoomAdmission,
                                public session::IServerRoomCommandQueue,
                                public session::IServerRoomSwitchCoordinator,
                                public session::IServerRoomLifecycleSink,
                                public IRoomSessionEndedSink,
                                public IRoomRuntimeHost,
                                public IRoomMirrorPublisher {
public:
    using ClockFn = std::function<protocol::MonoUs()>;
    using JobFailureHandler = std::function<void(const ServerJobFailure&)>;

    struct Config {
        std::size_t queueCapacity = 64;
        protocol::MonoUs waitTimeoutUs = 2'000'000;
        std::uint32_t maxAttempts = 3;
        protocol::MonoUs retryIntervalUs = 200'000;
        std::uint8_t syncStrictness = 1;
        std::size_t dedupCapacity = kDefaultDedupCapacity;
        // Follow 统一开播提前量：Ready 收齐后等待该时长再下发 Scheduled。
        protocol::MonoUs followStartLeadUs = 100'000;
        // Sync-Lock 切素材：统一停播广播后等待该时长再下发新 Prepare。
        protocol::MonoUs switchStopLeadUs = 300'000;
        // 进房下发首项：主播绑定后等素材库同步的宽限。
        protocol::MonoUs autoPrepareDelayUs = 2'000'000;
        // 每房总人数上限（含主播），由配置驱动；默认 6（主播 1 + 分播 5）。
        std::size_t maxMembersPerRoom = 6;
        // Follow 首窗：主播加入开窗，分播每次加入重置；0 表示不限制。
        protocol::MonoUs followJoinWindowUs = 30'000'000;
        // Follow 加载回执重问间隔；管家只登记等待状态，由会话层补发与裁定；0=不限制。
        protocol::MonoUs followLoadAckTimeoutUs = 3'000'000;
        // Follow 开播后播放回执：以主播首条 playing 时间码起算；0=不限制。
        protocol::MonoUs followPlayingAckTimeoutUs = 3'000'000;
        // Follow 轮间进房窗口：与轮间窗口同一个时间窗，默认 10s。
        protocol::MonoUs followInterRoundWindowUs = 10'000'000;
        // 管家→主播消息的通用应答窗口：超时重发一次；起播仍未确认则退回待起播。
        protocol::MonoUs hostAckTimeoutUs = 3'000'000;
    };

    ServerRoomCatalog(storage::IRoomStateStore& store,
                      Config config,
                      JobFailureHandler jobFailureHandler = {},
                      ClockFn clock = {});
    ~ServerRoomCatalog() override;

    ServerRoomCatalog(const ServerRoomCatalog&) = delete;
    ServerRoomCatalog& operator=(const ServerRoomCatalog&) = delete;

    // v5.8：目录层身份 GUID（实例创建时生成，进程生命周期不变）。
    const protocol::Guid& catalogGuid() const noexcept { return catalogGuid_; }

    // ---- 装配入口（start 之前注入） ----
    void setTransport(IServerRoomTransport* transport) noexcept { transport_ = transport; }
    void setSessionValidator(SessionValidator validator);
    void setSessionExceptionSink(ServerJobScheduler::ExceptionSink sink);
    void setExceptionLogSink(observability::IExceptionLogSink* sink) noexcept;
    void setDeliveryPost(ServerJobScheduler::DeliveryPost post);

    // ---- 新栈业务执行器装配（start 之前注入；可缺省） ----
    using SessionSender = ServerRoomManager::SessionSender;
    using DiagnosticSink = std::function<void(const std::string&)>;
    using AutoPrepareHook = std::function<void(protocol::RoomId)>;
    struct PlaylistEntry {
        std::string materialId;
        std::string materialHash;
        std::uint32_t revision = 0;
    };
    using PlaylistSource = std::function<std::vector<PlaylistEntry>()>;

    void setSessionSender(SessionSender sender);
    void setDiagnosticSink(DiagnosticSink sink);
    // 进房下发首项：主播绑定且房间空闲时回调，由装配层决定具体素材。
    void setAutoPrepareHook(AutoPrepareHook hook) { autoPrepareHook_ = std::move(hook); }
    void setPlaylistSource(PlaylistSource source) { playlistSource_ = std::move(source); }

    // 播完：校验轮次、回执并推进下一首。
    void onPlaybackFinished(protocol::RoomId roomId,
                            const protocol::PlaybackFinished& finished);

    // ---- 生命周期 ----
    // 启动：按配置建房（运行期不再建房），启动异常队列与作业调度。
    void start(const std::vector<protocol::RoomId>& roomIds);
    // 关服：对每个房间提交销毁作业并等待收尾，随后停止队列；可重复调用。
    void stop();

    // 会话层唯一事件入口：内部适配器 → onRoomSessionEnded。
    session::IServerRoomLifecycleSink* lifecycleSink() noexcept { return &sessionEndedAdapter_; }

    // 会话层也可直接把本对象当作事件出口。
    void onServerRoomSessionEvent(const session::ServerRoomSessionEvent& event) override;

    // 踢人：本房入队收口 + 会话层关连接；重复投递由管家代际去重。
    bool kick(protocol::RoomId roomId,
              protocol::Role role,
              protocol::Guid sessionId);

    // ---- IRoomSessionEndedSink：只按房号路由，不做房内处理 ----
    void onRoomSessionEnded(const RoomSessionEnded& event) override;

    // ---- session::IRoomAdmission ----
    bool admit(protocol::RoomId roomId) override;
    protocol::RoomId allocateAuto() override;
    std::vector<protocol::RoomId> roomIds() const override;
    bool exists(protocol::RoomId roomId) const override;

    // ---- session::IRoomCommandQueue ----
    session::ServerRoomCommandOutcome enter(protocol::RoomId targetRoomId,
                                      protocol::Role role,
                                      protocol::Guid sessionId,
                                      std::uint64_t connectionId,
                                      std::uint64_t generation,
                                      session::ServerRoomCommandCallback onDone = {}) override;
    session::ServerRoomCommandOutcome leave(protocol::RoomId fromRoomId,
                                      protocol::Role role,
                                      protocol::Guid sessionId,
                                      std::uint64_t connectionId,
                                      std::uint64_t generation,
                                      session::ServerRoomCommandCallback onDone = {}) override;
    session::ServerRoomCommandOutcome switchRoom(protocol::RoomId fromRoomId,
                                           protocol::RoomId targetRoomId,
                                           protocol::Role role,
                                           protocol::Guid sessionId,
                                           std::uint64_t connectionId,
                                           std::uint64_t generation,
                                           session::ServerRoomCommandCallback onDone = {}) override;

    // ---- session::IRoomSwitchCoordinator ----
    session::ServerRoomSwitchOutcome switchRoom(const session::ServerRoomSwitchRequest& request) override;

    // ---- session::IRoomSessionHost：同步只读查询 + 生命周期通知 ----
    bool isLeader(protocol::RoomId roomId) const override;
    protocol::Epoch epoch(protocol::RoomId roomId) const override;
    protocol::RoomSnapshot snapshot(protocol::RoomId roomId) const override;
    bool addReplica(protocol::RoomId roomId, protocol::Guid sessionId) override;
    bool removeReplica(protocol::RoomId roomId, protocol::Guid sessionId) override;
    protocol::JoinResultCode replicaJoinCheck(protocol::RoomId roomId) const override;
    // R-43：房间开放判定（Follow 以主播在房为开放）；准入与等待路径先判本项。
    bool isRoomOpen(protocol::RoomId roomId) const override;
    // R-04/D2：主播手动起播入口；有素材、全员回执、阶段允许时可早于首窗/轮间窗口。
    RoomStatus manualStart(protocol::RoomId roomId);
    // R-19/F-08：会话层异步轮询查询任一已开放且有空位的房间。
    protocol::RoomId findOpenRoomForReplica(protocol::Guid requester,
                                            protocol::JoinResultCode* reason) override;
    protocol::JoinResultCode switchRoomCheck(protocol::RoomId roomId,
                                             protocol::Role role,
                                             protocol::Guid sessionId) const override;
    protocol::JoinResultCode switchTargetCheck(protocol::RoomId targetRoomId,
                                               protocol::Role role,
                                               protocol::Guid sessionId) const override;
    // 会话层素材点选入口：不持 roomMutex_ 调用，由宿主转交管家编排 Prepare。
    using MaterialSelectHook = std::function<void(protocol::RoomId, protocol::Role,
                                                  protocol::Guid, const std::string&,
                                                  std::uint32_t)>;
    void setMaterialSelectHook(MaterialSelectHook hook)
    {
        materialSelectHook_ = std::move(hook);
    }

    // 刷新播放列表准入：任一房间处于 Playing/Paused 时禁止。
    bool anyRoomInPlayback() const;
    // R-15：刷新判据由管家给出；会话层只负责资格，不判播放态。
    bool canRefreshRooms(std::string& reason) const;
    // 刷新成功后由管家发起全房重载（按新列表首项重新下发并逐个收执）。
    std::size_t reloadRooms();
    void onSessionMessage(protocol::RoomId roomId,
                          protocol::Role role,
                          protocol::Guid sessionId,
                          const protocol::Message& message) override;
    void onSessionBound(protocol::RoomId roomId,
                        protocol::Role role,
                        protocol::Guid sessionId,
                        protocol::Guid endpointGuid) override;
    void onSessionClosed(protocol::RoomId roomId,
                         protocol::Role role,
                         protocol::Guid sessionId) override;
    void onTick(protocol::MonoUs nowMonoUs) override;

    // ---- IRoomRuntimeHost：运行时回调（本阶段无业务执行器，只接事件发布） ----
    void onCommitted(protocol::RoomId roomId, const RoomState& state) override;
    void onEvent(protocol::RoomId roomId, const RoomEvent& event) override;
    void onControl(protocol::RoomId roomId, const protocol::ControlEvent& control) override;

    // ---- IRoomMirrorPublisher ----
    std::size_t publishTimecode(protocol::RoomId roomId,
                                const protocol::Timecode& timecode) override;
    std::size_t publishControl(protocol::RoomId roomId,
                               const protocol::ControlEvent& control) override;

    // 主播点选素材：按当前成员位图下发 Prepare（服务端统一准备/起播）。
    // 由文件通道的 MaterialSelect 触发，房间须处于 Idle。
    RoomStatus selectMaterial(protocol::RoomId roomId, const protocol::Prepare& request);

    // 只读观测。
    std::size_t roomCount() const;
    std::size_t boundSessionCount(protocol::RoomId roomId) const;
    std::size_t pendingKickOutcomes(protocol::RoomId roomId) const;
    std::size_t pendingExceptions() const;
    JobPriorityStats priorityStats() const;
    JobAbnormalStats abnormalStats() const;
    // 本层异常入口（装配层/诊断）：只入队，不改房内状态。
    void postJobFailure(ServerJobFailure failure);
    bool shutdownClean() const noexcept { return shutdownClean_.load(std::memory_order_relaxed); }

private:
    ServerRoomManager* managerFor(protocol::RoomId roomId) const;
    // R-50：目录层汇总所有管家的成员在播状态；全服有一人在播即禁止换素材。
    bool anySessionPlayingLocked() const;
    protocol::RoomId resolveTarget(protocol::RoomId roomId) const;
    // 调度器执行体：只做成员绑定/释放与收尾，不碰业务。
    JobAttempt executeJob(const JobPtr& job);
    // 启动期为房间创建运行时并成为 leader；失败只记录，不影响其它房间。
    void prepareRoom(ServerRoomManager& manager, protocol::RoomId roomId);

    // 轮次下发：Prepare 成功即广播；调用方需已持 roomMutex_。
    RoomStatus beginRound(protocol::RoomId roomId, const protocol::Prepare& prepare);
    // 点选素材的锁内实现：调用方需已持 roomMutex_。
    RoomStatus selectMaterialLocked(protocol::RoomId roomId,
                                    const protocol::Prepare& request);
    // 上一个/下一个：按游标取相邻素材并复用换素材编排。调用方需已持 roomMutex_。
    void switchAdjacentLocked(protocol::RoomId roomId, protocol::CommandType command);
    // 切素材的停播等待：到点后执行挂起的 Prepare。调用方需已持 roomMutex_。
    void applyPendingSwitch(protocol::RoomId roomId, protocol::MonoUs nowMonoUs);
    void processPlaybackFinished(protocol::RoomId roomId,
                                 const protocol::PlaybackFinished& finished);
    // 服务端自发控制帧的统一修订号：保证严格大于客户端已应用值。
    protocol::ControlRev nextControlRev(protocol::RoomId roomId,
                                        protocol::ControlRev stateRev);
    // 通用规则：凡管家发给主播的消息都要主播立即回 HostAck。
    // 这里统一登记与重发，不按消息类型分支；起播（startGate）超时退回待起播。
    std::size_t broadcastTracked(protocol::RoomId roomId,
                                 const protocol::Message& message,
                                 bool includeHost,
                                 bool startGate);
    // 已在别处发出的管家→主播消息，单独登记待应答。
    // 管家与主播一对一，任何时刻只允许一条在途；已有在途时返回 false 并按断线处理。
    bool armHostAck(protocol::RoomId roomId,
                    const protocol::Message& message,
                    bool startGate);
    // 上一条未确认又出现新指令：视为连接异常，按断线处理，禁止静默覆盖。
    void failInflightHost(protocol::RoomId roomId);
    void pollHostAcks(protocol::MonoUs nowMonoUs);
    void onHostAck(protocol::RoomId roomId, const protocol::HostAck& ack);
    // 主播上报为自动播放模式：不存在轮间放人窗口（R-41）。
    bool isFollowAutoPlay(protocol::RoomId roomId) const;
    void diagnose(const std::string& line) const;
    // v5.8：按房号取 roomGuid（调用方需已持 roomMutex_）；未建返回全 0。
    const protocol::Guid& roomGuidLocked(protocol::RoomId roomId) const;

    struct PendingHostAck {
        protocol::Message message;
        protocol::Epoch epoch = 0;
        protocol::PlaybackId playbackId = 0;
        // 指令标记：HostAck 必须原样回带；对不上的不认。
        std::uint64_t commandId = 0;
        // v5.8：待应答指令的发送方 GUID，用于核对应答 receiverGuid。
        protocol::Guid senderGuid{};
        protocol::MonoUs deadlineUs = 0;
        bool retried = false;
        bool startGate = false;
    };

    struct PendingSwitch {
        protocol::Prepare prepare;
        protocol::MonoUs fireAtUs = 0;
    };

    storage::IRoomStateStore& store_;
    Config config_;
    ClockFn clock_;
    // v5.8：目录层身份与房间 GUID 映射（启动期生成，运行期稳定）。
    protocol::Guid catalogGuid_ = protocol::newGuid();
    std::map<protocol::RoomId, protocol::Guid> roomGuids_;
    ServerRoomManagerIndex index_;
    ServerExceptionQueue exceptionQueue_;
    ServerJobScheduler scheduler_;
    ServerJobScheduler::ExceptionSink sessionExceptionSink_;
    ServerRoomSessionEndedAdapter sessionEndedAdapter_{*this};
    observability::IExceptionLogSink* exceptionLogSink_ = nullptr;
    IServerRoomTransport* transport_ = nullptr;
    MaterialSelectHook materialSelectHook_;
    mutable std::mutex roomMutex_;
    std::vector<protocol::RoomId> configuredRoomIds_;
    protocol::RoomId defaultRoomId_ = 0;
    // 已为某个 playbackId 下发过 Scheduled 的房间，避免每拍重复下发。
    std::unordered_set<protocol::RoomId> autoStartArmed_;
    // Sync-Lock 切素材：已广播停播、等待到点再 Prepare 的房间。
    std::map<protocol::RoomId, PendingSwitch> pendingSwitch_;
    // Sync-Lock 当前轮 Prepare：分播中途入房时按此补发并追到同步帧。
    std::map<protocol::RoomId, protocol::Prepare> syncLockPrepare_;
    // 播完通知缓冲：入站路径持锁时只入队，onTick 统一处理。
    std::vector<std::pair<protocol::RoomId, protocol::PlaybackFinished>> pendingFinished_;
    // 主播应答缓冲：入站路径可能已持锁，这里只入队，onTick 统一确认。
    std::vector<std::pair<protocol::RoomId, protocol::HostAck>> pendingHostAckEvents_;
    // R-37：起播未应答按主播断线处理，锁外关连接（房内解散已在锁内完成）。
    std::vector<std::pair<protocol::RoomId, protocol::Guid>> pendingHostDeport_;
    // Follow 指针前移幂等：记录已处理的播完回执轮次，重复回执不再推进指针。
    std::map<protocol::RoomId, protocol::PlaybackId> lastFinishedAdvanced_;
    // Follow 轮间窗口截止点：起点为主播播完回执，起播门必须等到该点之后（R-08）。
    std::map<protocol::RoomId, protocol::MonoUs> followInterRoundDeadlineUs_;
    // 上一个/下一个缓冲：入站路径持锁时只入队，onTick 统一推进游标。
    std::vector<std::pair<protocol::RoomId, protocol::CommandType>> pendingAdjacent_;
    // 进房首项：主播绑定后的下发时刻。
    std::map<protocol::RoomId, protocol::MonoUs> autoPrepareAt_;
    // 服务端自发控制帧已用到的最大修订号。
    std::map<protocol::RoomId, protocol::ControlRev> lastControlRev_;
    // 管家→主播消息的待应答表：每房只保留最近一条，等主播 HostAck。
    std::map<protocol::RoomId, PendingHostAck> pendingHostAcks_;
    // v5.9：主播绑定的实例 GUID（会话层随 onSessionBound 传入）；HostAck 核对 senderGuid。
    std::map<protocol::RoomId, protocol::Guid> hostEndpointGuids_;
    // 指令标记发号器：每条管家→主播指令分配唯一 commandId，HostAck 原样回带。
    std::uint64_t hostCommandSeq_ = 0;
    SessionSender sessionSender_;
    DiagnosticSink diagnosticSink_;
    AutoPrepareHook autoPrepareHook_;
    PlaylistSource playlistSource_;
    std::atomic<bool> started_{false};
    std::atomic<bool> shutdownClean_{true};
    std::atomic<std::uint64_t> droppedSessionEnded_{0};
};

} // namespace syncplayer::servercatalog
