#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "syncplayer/session/ServerHeartbeatScheduler.h"
#include "syncplayer/session/IServerRoomAdmission.h"
#include "syncplayer/session/IServerRoomCommandQueue.h"
#include "syncplayer/session/IServerRoomLifecycleSink.h"
#include "syncplayer/session/IServerRoomSwitchCoordinator.h"
#include "syncplayer/session/IServerLivenessQuery.h"
#include "syncplayer/session/IServerRoomPullSink.h"
#include "syncplayer/session/IServerRoomTickSink.h"
#include "syncplayer/session/ServerSessionRegistry.h"
#include "syncplayer/transport/Connection.h"

namespace syncplayer::session {

// 房间层上行动作；ServerSessionService 不直接触碰 RoomActor。
class IServerSessionHost {
public:
    virtual ~IServerSessionHost() = default;

    virtual bool isLeader(RoomId roomId) const = 0;
    virtual Epoch epoch(RoomId roomId) const = 0;
    virtual protocol::RoomSnapshot snapshot(RoomId roomId) const = 0;
    virtual bool addReplica(RoomId roomId, Guid sessionId) = 0;
    virtual bool removeReplica(RoomId roomId, Guid sessionId) = 0;
    // R-43：房间是否开放（主播在房）。所有准入与等待路径先判本项，再判窗口/容量等。
    virtual bool isRoomOpen(RoomId roomId) const
    {
        (void)roomId;
        return true;
    }

    // Follow 加入检查：返回 Ok 才允许分播新加入；默认放行（Sync-Lock 行为不变）。
    virtual protocol::JoinResultCode replicaJoinCheck(RoomId roomId) const
    {
        (void)roomId;
        return protocol::JoinResultCode::Ok;
    }

    // R-19/F-08：会话层轮询查询——返回任一已开放且有空位的房间；无房返回 0。
    virtual RoomId findOpenRoomForReplica(Guid requester,
                                          protocol::JoinResultCode* reason)
    {
        (void)requester;
        if (reason != nullptr) {
            *reason = protocol::JoinResultCode::RoomNotOpened;
        }
        return 0;
    }

    // 切房检查：按模式与角色判定；默认放行（Sync-Lock 保持原行为）。
    virtual protocol::JoinResultCode switchRoomCheck(RoomId roomId,
                                                     Role role,
                                                     Guid sessionId) const
    {
        (void)roomId;
        (void)role;
        (void)sessionId;
        return protocol::JoinResultCode::Ok;
    }

    // 切房目标房预检：阶段、窗口、容量、角色；默认放行（Sync-Lock 保持原行为）。
    virtual protocol::JoinResultCode switchTargetCheck(RoomId targetRoomId,
                                                       Role role,
                                                       Guid sessionId) const
    {
        (void)targetRoomId;
        (void)role;
        (void)sessionId;
        return protocol::JoinResultCode::Ok;
    }

    // 已认证的会话消息（Ready/Stopped/HostCommand 等）交给房间层；默认忽略。
    virtual void onSessionMessage(RoomId roomId,
                                  Role role,
                                  Guid sessionId,
                                  const protocol::Message& message)
    {
        (void)roomId;
        (void)role;
        (void)sessionId;
        (void)message;
    }

    // Join/Resume 成功发送快照后回调；房间层可补发 Prepare 等阶段消息。
    // v5.9：随绑定传客户端实例 GUID，目录层据此核对 HostAck 应答方身份。
    virtual void onSessionBound(RoomId roomId, Role role, Guid sessionId, Guid endpointGuid)
    {
        (void)roomId;
        (void)role;
        (void)sessionId;
        (void)endpointGuid;
    }

    virtual void onSessionClosed(RoomId roomId, Role role, Guid sessionId)
    {
        (void)roomId;
        (void)role;
        (void)sessionId;
    }

    // 会话层周期推进；房间层据此驱动屏障超时。
    virtual void onTick(protocol::MonoUs nowMonoUs)
    {
        (void)nowMonoUs;
    }
};

struct ServerSessionServiceConfig {
    ServerHeartbeatConfig heartbeat;
    transport::ConnectionConfig connection;
    // 每房分播人数（含主播时总人数 = maxReplicas + 1）。
    std::size_t maxReplicas = 5;
    // 每房总人数上限（含主播），与 maxReplicas 一起由配置驱动。
    std::size_t maxMembersPerRoom = 6;
    // 房间总数上限（含按需自动分配的房间）；配置硬上限为 4。
    std::size_t maxRooms = 4;
    // 服务端配置的房间全集：显式 Join 只允许进入这些房间（或已创建的房间）。
    std::set<RoomId> allowedRoomIds{1};
    // JoinRequest.roomId == kAutoRoomId 时的候选房间；为空按 {1} 处理。
    std::vector<RoomId> autoRoomIds{1};
    // 所有房间在线人数合计上限；配置硬上限为 30。
    std::size_t maxTotalMembers = 30;
    // 房间创建收口：false（默认）表示房间只在服务端启动（本服务构造）时按配置全集初始创建，
    // 运行期不再新建房间，查不到即 RoomNotFound；true 保留旧的按需懒创建与配置外房号自动分配。
    bool allowRuntimeRoomCreation = false;
    // R-24/D1：加载回执重问节拍（会话层统一计数裁定）。
    protocol::MonoUs followLoadRetryIntervalUs = 3'000'000;
    // R-24/D1：合计下发次数（首次 + 补发），到点仍无回执踢人。
    std::uint8_t followLoadMaxAsks = 3;
    // 进房/切房请求是否经会话层队列异步消费（生产默认 true；单测可关）。
    bool queueJoinRequests = true;
};

struct ServerSessionMetrics {
    std::uint64_t joins = 0;
    std::uint64_t resumes = 0;
    std::uint64_t leaves = 0;
    std::uint64_t joinRejected = 0;
    std::uint64_t resumeRejected = 0;
    std::uint64_t heartbeatRounds = 0;
    std::uint64_t heartbeatReplies = 0;
    std::uint64_t heartbeatMisses = 0;
    std::uint64_t evictions = 0;
    std::uint64_t offlineExpired = 0;
    std::uint64_t queueHighWatermarkEvents = 0;
    std::uint64_t queueRejected = 0;
    std::uint64_t slowConnectionCloses = 0;
    std::uint64_t staleConnectionEvents = 0;
};

// 供管理界面展示的只读会话视图。
struct ServerSessionInfo {
    protocol::Role role = protocol::Role::Replica;
    Guid sessionId{};
    std::string mac;
    std::string name;
    // v5.10：客户端上报的配置 JSON；离线/旧客户端为空。
    std::string configJson;
    bool online = false;
    protocol::MonoUs lastSeenMonoUs = 0;
    // 逐端音量（v5.1）：volumeKnown=false 表示客户端尚未上报，UI 显示 “—”。
    std::uint8_t volume = 100;
    bool muted = false;
    bool volumeKnown = false;
    // 该连接是否支持逐端音量（对端 versionMinor >= 1）。
    bool volumeSupported = false;
    // 对端协议次版本（用于新特性协商，如灯光库明细要求 >= 2）。
    std::uint8_t protocolMinor = 0;
    // 连接代际：重连后会变化，供 UI 判断是否需要重新下发全量数据。
    std::uint64_t generation = 0;
};

using ClockFn = std::function<protocol::MonoUs()>;

// 单线程串行调用；每房间一个 ServerSessionRegistry 与 ServerHeartbeatScheduler。
class ServerSessionService final : public transport::IConnectionSink,
                             public IServerLivenessQuery,
                             public IServerRoomSessionKickSink {
public:
    explicit ServerSessionService(IServerSessionHost& host,
                            ServerSessionServiceConfig config = {},
                            ClockFn clock = {});
    ~ServerSessionService() override;

    ServerSessionService(const ServerSessionService&) = delete;
    ServerSessionService& operator=(const ServerSessionService&) = delete;

    // 每次 attach 递增连接代际；重复 connectionId 返回 nullptr。
    transport::Connection* attach(std::uint64_t connectionId);
    transport::Connection* findConnection(std::uint64_t connectionId);
    void detach(std::uint64_t connectionId);
    void tick(protocol::MonoUs nowMonoUs);
    void stopAll(transport::CloseReason reason = transport::CloseReason::ServerShutdown);
    // 单例保护：收到合法退出口令时回调，用于结束当前服务端进程。
    void setShutdownHandler(std::function<void()> handler);
    // v5.5 灰度：安装后每一拍由连接层直接分发给房间管理者；
    // 未安装（默认）继续只走 host_.onTick 旧路径。
    void setRoomTickSink(IServerRoomTickSink* sink) noexcept { roomTickSink_ = sink; }
    // v5.5 拉取式：安装后每拍只通知“可以拉了”，时间/存活由房间管理者主动查询。
    void setRoomPullSink(IServerRoomPullSink* sink) noexcept { roomPullSink_ = sink; }
    // v5.5 推送：断线/心跳超时时把事件直接推给对应房间管理者。
    void setRoomEventSink(IServerRoomLifecycleSink* sink) noexcept { roomEventSink_ = sink; }

    // 房内事件反向出口：Catalog 完成房内收尾后投回事件循环，这里只做会话层收尾。
    void onRoomSessionKick(const ServerRoomSessionEvent& event) override;
    // v5.5 房间准入：注入后房间集合与建房上限由中间层（RoomCatalog）唯一持有；
    // 未注入时沿用本类 allowedRoomIds/autoRoomIds/maxRooms 旧路径。
    void setRoomAdmission(IServerRoomAdmission* admission) noexcept { roomAdmission_ = admission; }
    // v5.5 生命周期命令队列：进房/出房/切房统一提交，不再直接操作房间。
    void setRoomCommandQueue(IServerRoomCommandQueue* queue) noexcept { commandQueue_ = queue; }
    void setRoomSwitchCoordinator(IServerRoomSwitchCoordinator* coordinator) noexcept
    {
        switchCoordinator_ = coordinator;
    }


    // IServerLivenessQuery：只读复用连接层已有会话登记、心跳与上行活动时间。
    protocol::MonoUs nowMonoUs() const override;
    bool querySession(protocol::RoomId roomId,
                      protocol::Role role,
                      protocol::Guid sessionId,
                      ServerSessionLiveness& out) const override;
    std::vector<ServerSessionLiveness> queryRoom(protocol::RoomId roomId) const override;

    ServerSessionMetrics metrics() const noexcept { return metrics_; }
    // 服务端进程启动标识：随 JoinReply 下发，客户端据此识别服务端重启。
    protocol::Epoch serverEpoch() const noexcept { return serverEpoch_; }
    // v5.8：会话层身份 GUID（服务实例创建时生成，进程生命周期不变）。
    const protocol::Guid& sessionLayerGuid() const noexcept { return sessionLayerGuid_; }
    bool hasSession(RoomId roomId, Role role, Guid sessionId) const;
    // 管理面强制踢出分播：关闭连接并更新房间掩码；未命中在线会话返回 false。
    bool revokeReplica(RoomId roomId, Guid sessionId);
    // 文件通道断开：按会话身份登记一条本层异常事件，由 tick 内的异常队列统一收尾，
    // 再经事件出口交给 Catalog/管家；必须在本层事件线程调用。
    void notifyFileChannelClosed(RoomId roomId, Role role, Guid sessionId);
    // 管理面强制踢出（主播/分播通用）：先下发 SessionKicked 通知（仅 v5.3 及以上客户端），
    // 再回收会话记录并关闭连接；主播被踢会清空房间播放状态使房间回到 Idle。
    bool kickSession(RoomId roomId, Role role, Guid sessionId);
    // 主播离开房间时整体移出该房间全部分播：
    // 先下发 SessionKicked(reason=2) 通知（旧端仅感知断开），再立即回收会话并关闭连接，
    // 不保留离线记录。返回处理的会话数。
    std::size_t dismissRoomReplicas(RoomId roomId, std::uint8_t reason);
    // 文件通道鉴权：校验 AuthBlock 的 token，并要求控制会话当前在线。
    bool authenticateSession(const protocol::AuthBlock& auth) const;
    std::size_t connectionCount() const noexcept { return connections_.size(); }

    // 只读枚举房间会话（主播在前，其次分播），用于服务端 UI。
    std::vector<ServerSessionInfo> sessions(RoomId roomId) const;
    // 已创建的房间号（升序）：默认即启动时初始创建的配置房间全集。
    std::vector<RoomId> roomIds() const;

    // 房间层下行出口：只投递给当前绑定且 Open、已认证的连接。
    bool sendToSession(RoomId roomId,
                       Role role,
                       Guid sessionId,
                       const protocol::Message& message);
    // 逐端音量：向指定会话下发 SetPortVolume（仅支持本特性的连接）。
    bool setPortVolume(RoomId roomId,
                       Role role,
                       Guid sessionId,
                       std::uint8_t volume,
                       bool muted);
    // 逐端灯光复位：向指定会话下发 LightingResetToInitialState（仅 v5.4 及以上客户端）。
    // 手动触发，不保存状态；复位语义由客户端灯光 SDK 决定。
    bool resetLightingToInitialState(RoomId roomId, Role role, Guid sessionId);
    bool sendSnapshotToSession(RoomId roomId,
                               Role role,
                               Guid sessionId,
                               const protocol::RoomSnapshot& snapshot,
                               bool supersedePending);
    std::size_t broadcastToRoom(RoomId roomId,
                                const protocol::Message& message,
                                bool includeHost);
    // 时间码只发给分播，并按 (epoch, playbackId) 合并为最新槽位。
    std::size_t broadcastTimecode(RoomId roomId, const protocol::Timecode& timecode);

    void onMessage(transport::Connection& connection,
                   const protocol::Message& message) override;
    void onClosed(transport::Connection& connection,
                  transport::CloseReason reason) override;
    void onQueueHighWatermark(transport::Connection& connection) override;
    void onQueueRejected(transport::Connection& connection) override;

public:
    // v5.5：走廊会话查询（连接保持、无房间归属）。
    bool inCorridor(std::uint64_t connectionId) const
    {
        return corridor_.find(connectionId) != corridor_.end();
    }
    std::size_t corridorCount() const noexcept { return corridor_.size(); }
    // v5.5：会话在线判定——连接仍登记且代际一致。
    // 提交线程在入队前同步调用；内部只读线程安全的连接登记快照。
    bool isSessionBindingCurrent(std::uint64_t connectionId,
                                 std::uint64_t generation) const
    {
        std::lock_guard<std::mutex> lock(connectionMutex_);
        const auto entry = connectionGenerations_.find(connectionId);
        return entry != connectionGenerations_.end() && entry->second == generation;
    }

private:
    struct RoomRuntime;
    // 三层架构：房间集合与房间管家由中间层 RoomCatalog 独占。
    // 只有准入出口与生命周期命令队列同时注入时，会话层才把进出房/切房作业交给
    // 目录队列。准入已注入但队列缺失时 handleJoin 直接拒绝，不回退旧路径；
    // 旧分支仅在两者都未注入（灰度关闭）时可达，代码保留不删。
    bool roomOpsDelegated() const noexcept
    {
        return roomAdmission_ != nullptr && commandQueue_ != nullptr;
    }
    // v5.5 走廊：已连接、心跳/活动继续，但不归属任何房间；不计入房间成员与上限。
    struct CorridorSession {
        std::uint64_t connectionId = 0;
        Role role = Role::Replica;
        protocol::MonoUs sinceMonoUs = 0;
    };

    // 进入走廊：保持连接，不建房间、不登记成员、不接收房间内下发。
    void enterCorridor(transport::Connection& connection, Role role, protocol::MonoUs nowMonoUs);
    void leaveCorridor(std::uint64_t connectionId);

    // v5.5：向房间管理者推送生命周期事件；未安装出口时为空操作（旧路径）。
    void pushRoomEvent(protocol::RoomId roomId,
                       protocol::Role role,
                       protocol::Guid sessionId,
                       std::uint64_t generation,
                       ServerRoomSessionEventReason reason,
                       protocol::MonoUs atMonoUs);
    // 心跳与存活推进（会话层职责边界）：
    // 只观察连接状态、判定存活超时并上报事件；不推断、不修改任何房内业务状态。
    // 房内收尾由事件消费方（RoomCatalog → RoomManager）负责；旧路径兜底保留。
    void tickLiveness(protocol::MonoUs nowMonoUs);
    // 统一上报一次存活超时事件（HeartbeatTimeout）；未安装事件出口时为空操作。
    void reportSessionTimeout(protocol::RoomId roomId,
                              protocol::Role role,
                              protocol::Guid sessionId,
                              std::uint64_t generation,
                              protocol::MonoUs atMonoUs);

    // 异常事件队列：连接异常/心跳超时/断线先入队，由 tick 按入队顺序统一处理本层事务
    // （关闭连接、清绑定归属与身份/存活登记），不在回调里同步做重活、不直接改房内状态；
    // 房内状态只通过事件上报交给事件消费方。旧路径（roomAdmission_ 为空）不入队，保持同步。
    enum class AbnormalKind : std::uint8_t {
        ConnectionClosed,
        HeartbeatTimeout,
    };
    struct AbnormalEvent {
        AbnormalKind kind = AbnormalKind::ConnectionClosed;
        protocol::RoomId roomId = 0;
        protocol::Role role = protocol::Role::Replica;
        protocol::Guid sessionId{};
        std::uint64_t generation = 0;
        std::uint64_t connectionId = 0;
    };
    void enqueueAbnormal(const AbnormalEvent& event);
    void drainAbnormal();
    // 连接层判在线：有绑定、连接存在且 Open 且已认证。
    bool sessionOnline(const ServerSessionKey& key) const;

    struct Binding {
        std::uint64_t connectionId = 0;
        std::uint64_t generation = 0;
        // v5.8：绑定进房成功时生成的会话身份；重连/Resume 沿用，不跨房复用。
        protocol::Guid sessionId{};
        // 客户端上报的实例 GUID（JoinRequest.endpointGuid）。
        protocol::Guid endpointGuid{};
        // 服务端异步重进沿用原始身份资料，不构造缺字段的 JoinRequest。
        std::string mac;
        std::string name;
        // 对端地址（连接建立时写入）：endpointGuid/mac 缺失时用于识别同设备旧会话。
        std::string peerAddress;
    };

    struct RoomSink final : IServerHeartbeatSink {
        RoomSink(ServerSessionService& service, RoomId roomId)
            : service(service)
            , roomId(roomId)
        {
        }

        std::vector<Guid> activeSessions() const override;
        void onHeartbeatQuery(std::uint32_t roundId,
                              const std::vector<Guid>& targets) override;
        void evictSession(const protocol::Guid& sessionId) override;
        void onHeartbeatRoundFinished(std::uint32_t roundId,
                                      const std::vector<Guid>& expected,
                                      const std::vector<Guid>& received,
                                      const std::vector<Guid>& missing) override;

        ServerSessionService& service;
        RoomId roomId;
    };

    RoomRuntime& roomFor(RoomId roomId);
    void sendHeartbeat(RoomId roomId,
                       std::uint32_t roundId,
                       const std::vector<Guid>& targets);
    // 主播心跳查询走独立下发：分播集合接口只覆盖 Replica，不能复用。
    void sendHeartbeatToHost(RoomId roomId, std::uint32_t roundId);
    void evictReplica(RoomId roomId, Guid sessionId);
    void recordHeartbeatRound(std::size_t missingCount);

    void handleJoin(transport::Connection& connection, const protocol::JoinRequest& request);
    // 同实例（endpointGuid）重连：先摘除旧连接遗留的绑定/房内成员，避免幽灵成员累积。
    void evictDuplicateEndpoint(transport::Connection& connection,
                                const protocol::JoinRequest& request);
    // 队列化入口：handleJoin 只入队，tick 内异步消费后再执行原有检查与回包。
    void processJoin(transport::Connection& connection, const protocol::JoinRequest& request);
    struct PendingJoin {
        std::uint64_t connectionId = 0;
        std::uint64_t generation = 0;
        protocol::JoinRequest request;
    };
    std::deque<PendingJoin> pendingJoins_;
    void drainPendingJoins();
    // R-19/F-08：会话层异步轮询（3 秒节拍，不阻塞会话线程/客户端请求）。
    struct PollEntry {
        std::uint64_t connectionId = 0;
        std::uint64_t generation = 0;
        protocol::Role role = protocol::Role::Replica;
        protocol::JoinRequest request;
        protocol::MonoUs dueMonoUs = 0;
        std::uint32_t attempts = 0;
    };
    std::map<std::uint64_t, PollEntry> pollQueue_;
    void scheduleRoomPoll(std::uint64_t connectionId,
                          std::uint64_t generation,
                          const protocol::JoinRequest& request,
                          protocol::MonoUs nowMonoUs);
    void drainRoomPolls(protocol::MonoUs nowMonoUs);
    // R-24/D1：会话层统一计数裁定的加载重问表。
    struct LoadRetry {
        std::uint64_t connectionId = 0;
        std::uint64_t generation = 0;
        protocol::RoomId roomId = 0;
        protocol::Role role = protocol::Role::Replica;
        protocol::Guid sessionId{};
        protocol::Prepare prepare;
        protocol::MonoUs dueMonoUs = 0;
        std::uint8_t asks = 0;
    };
    std::map<std::uint64_t, LoadRetry> loadRetries_;
    void noteLoadPrepare(transport::Connection& connection,
                         protocol::RoomId roomId,
                         protocol::Role role,
                         protocol::Guid sessionId,
                         const protocol::Prepare& prepare);
    void clearLoadRetry(std::uint64_t connectionId);
    // R-24/D1：仅当回执与本轮 Prepare 同轮次时清除；旧回执不清新一轮重问。
    void clearLoadRetryIfRound(std::uint64_t connectionId,
                               protocol::Epoch epoch,
                               protocol::PlaybackId playbackId);
    void drainLoadRetries(protocol::MonoUs nowMonoUs);    // v5.5：进房/切房作业完成后，在事件循环里继续会话层流程（epoch/join/bind/回包）。
    void completeJoin(transport::Connection& connection,
                      const protocol::JoinRequest& request,
                      bool autoAssigned,
                      protocol::RoomId previousRoom,
                      protocol::Guid previousGuid,
                      protocol::Guid pendingGuid,
                      const ServerRoomCommandOutcome& outcome);
    // roomId == kAutoRoomId 时按“同 mac 优先 → 空闲优先 → 会话最少 → 最小房号”选房。
    // 主播无可用的配置房间时：仅 allowRuntimeRoomCreation 为 true 才自动分配新房间号，
    // 默认收口为不新建房间，回退到已有候选房。
    protocol::RoomId pickAutoRoom(const protocol::JoinRequest& request) const;
    // 旧路径白名单：房号是否属于本层配置的房间全集（allowedRoomIds ∪ autoRoomIds）。
    // 接管态（roomAdmission_ 已注入）一律走 Catalog 准入，不使用本判定。
    bool isConfiguredRoom(RoomId roomId) const;
    void handleResume(transport::Connection& connection, const protocol::ResumeRequest& request);
    void handleLeave(transport::Connection& connection, const protocol::LeaveRequest& request);
    void handleHeartbeat(transport::Connection& connection,
                         const protocol::HeartbeatReply& reply);
    void handleClockSync(transport::Connection& connection,
                         const protocol::ClockSyncRequest& request);
    // Timecode 无 auth 字段，按连接已认证身份接收，主播与分播均可上报。
    void handleTimecode(transport::Connection& connection,
                        const protocol::Timecode& timecode);
    transport::Connection* boundConnection(RoomId roomId,
                                           Role role,
                                           Guid sessionId) const;
    bool authenticateMessage(transport::Connection& connection,
                             const protocol::Message& message);
    void sendSnapshot(transport::Connection& connection, RoomId roomId, bool supersede);
    void sendUnauthorized(transport::Connection& connection);

    IServerSessionHost& host_;
    // v5.5：连接层节拍出口；为空表示旧路径，不由连接层直发房间管理者。
    IServerRoomTickSink* roomTickSink_ = nullptr;
    // v5.5：拉取式节拍与生命周期事件推送出口。
    IServerRoomPullSink* roomPullSink_ = nullptr;
    IServerRoomLifecycleSink* roomEventSink_ = nullptr;
    // v5.5：房间准入出口；为空表示旧路径（本类自持房间集合）。
    IServerRoomAdmission* roomAdmission_ = nullptr;
    IServerRoomCommandQueue* commandQueue_ = nullptr;
    IServerRoomSwitchCoordinator* switchCoordinator_ = nullptr;
    // v5.5 走廊：连接保持但不归属任何房间的会话（按 connectionId）。
    std::map<std::uint64_t, CorridorSession> corridor_;
    ServerSessionServiceConfig config_;
    ClockFn clock_;
    std::function<void()> shutdownHandler_;
    protocol::Epoch serverEpoch_ = 0;
    // v5.8：会话层身份 GUID，构造时一次性生成。
    protocol::Guid sessionLayerGuid_ = protocol::newGuid();
    std::uint64_t nextGeneration_ = 0;
    // 会话层持有副本的最小集合（仅“连接 + 归属 + 身份/存活”）：
    // - connections_ / connectionGenerations_：连接状态（后者是给工作线程判活的只读快照）；
    // - bindings_ / corridor_：连接与房间的归属映射（哪个连接属于哪个房间/角色/会话）；
    // - rooms_：仅在会话实际归属某房时按需创建，只承载身份与存活
    //   （ServerSessionRegistry + ServerHeartbeatScheduler + HostLiveness），不再预建空房间。
    // 房间集合、镜像、轮次、播放状态、房间属性一律不在本层持有，统一归 RoomCatalog / RoomManager；
    // config_ 的 allowedRoomIds/autoRoomIds/maxRooms/allowRuntimeRoomCreation 仅是旧路径的
    // 配置输入（非他层运行时副本），接管态不可达。
    std::map<std::uint64_t, std::unique_ptr<transport::Connection>> connections_;
    std::map<RoomId, std::unique_ptr<RoomRuntime>> rooms_;
    std::map<ServerSessionKey, Binding> bindings_;
    // 本层异常事件队列（FIFO）：回调只入队，tick 内按序处理本层事务。
    std::deque<AbnormalEvent> abnormalQueue_;
    // 工作线程只读的连接代际快照：attach/detach 时维护，避免跨线程读 bindings_。
    mutable std::mutex connectionMutex_;
    std::map<std::uint64_t, std::uint64_t> connectionGenerations_;
    ServerSessionMetrics metrics_;
};

} // namespace syncplayer::session

