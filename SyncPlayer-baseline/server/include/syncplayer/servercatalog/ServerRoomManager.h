#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "syncplayer/servercatalog/IRoomStateWriter.h"
#include "syncplayer/servercatalog/IRoomValidatedIngress.h"
#include "syncplayer/servercatalog/IRoomUplinkRelay.h"
#include "syncplayer/servercatalog/RoomInterRoom.h"
#include "syncplayer/servercatalog/RoomContracts.h"
#include "syncplayer/servercatalog/RoomHandoff.h"
#include "syncplayer/servercatalog/RoomKick.h"
#include "syncplayer/servercatalog/RoomMirror.h"
#include "syncplayer/servercatalog/RoomSessionEnded.h"
#include "syncplayer/servercatalog/RoomState.h"
#include "syncplayer/servercatalog/ServerRoomManagerIndex.h"
#include "syncplayer/session/IRoomLifecycleSink.h"
#include "syncplayer/session/IRoomLivenessQuery.h"

namespace syncplayer::storage {
class IRoomStateStore;
}

namespace syncplayer::servercatalog {

struct RoomRuntime;
class IRoomRuntimeHost;

// R-28：管家持有的主播全量状态副本。主播上报时更新，房内判定只读此副本，
// 主播离房/房间转空时清除。快照字段缺失（如协议暂无变速）时保留保底值。
struct HostStateCopy {
    bool valid = false;
    protocol::Phase phase = protocol::Phase::Idle;
    bool playing = false;
    protocol::PlaybackId playbackId = 0;
    protocol::ControlRev controlRev = 0;
    std::uint32_t playlistIndex = 0;
    std::string materialId;
    std::uint8_t volume = 0;
    bool muted = false;
    std::uint8_t loopMode = 1;
    // 主播上报的自动播放模式：自动模式不存在轮间放人窗口。
    bool autoPlay = false;
    // R-28：0=Follow，1=Sync-Lock；与主播快照 playbackMode 同一字段集。
    std::uint8_t playbackMode = 1;
    // R-28：0=停止，1=播放，2=暂停；与主播快照 playbackState 同一字段集。
    std::uint8_t playbackState = 0;
    protocol::PositionUs positionUs = 0;
    protocol::PositionUs lastFramePtsUs = 0;
    // 帧序号：取主播时间码里的累计呈现帧数，用于判断两端是否在看同一段内容。
    std::uint64_t frameSeq = 0;
    protocol::MonoUs sampledServerMonoUs = 0;
    // 1000=1.0x；协议当前无变速字段，先保底。
    std::uint16_t speedPermille = 1000;
};

// 观察期产物：只统计，不表达任何可执行动作。
struct RoomObservation {
    protocol::RoomId roomId = 0;
    std::uint64_t bytesReceived = 0;
    std::uint64_t framesDecoded = 0;
    std::uint64_t messagesValidated = 0;
    std::uint64_t decodeErrors = 0;
    std::uint64_t validateErrors = 0;
    std::uint64_t roleBoundMessages = 0;
    std::uint64_t roomLevelMessages = 0;
    std::uint64_t connectionLevelMessages = 0;
    std::uint64_t routingMessages = 0;
    std::uint64_t unclassifiedMessages = 0;
    std::uint64_t roleRejectedMessages = 0;
    std::uint64_t hostMessages = 0;
    std::uint64_t replicaMessages = 0;
    std::uint64_t blockedActions = 0;
    // P2 观察期比对结果（只计数，不产生任何动作）。
    std::uint64_t expectations = 0;
    std::uint64_t compareAgree = 0;
    std::uint64_t compareMismatch = 0;
    std::uint64_t compareUndecided = 0;
    std::string lastMismatch;
    std::map<protocol::MessageType, std::uint64_t> byType;
};

// 比对结论：无法判定时单独计数，避免误报。
enum class ComparisonOutcome : std::uint8_t {
    Agree = 0,
    Mismatch = 1,
    Undecided = 2,
};

// v5.5：单房管家收尾状态。只有管家踢人并清零完成（Complete）后，
// 中间层 Catalog 才被允许移除并销毁本管家；TimedOut 不得强行销毁。
enum class RoomTeardownState : std::uint8_t {
    Idle = 0,
    Draining = 1,
    Complete = 2,
    TimedOut = 3,
};

// 每房一个的房间管理者。P0 只解析、校验、记录，不执行任何动作。
class ServerRoomManager final : public IRoomContext,
                          public IRoomStateWriter,
                          public IRoomValidatedIngress,
                          public IRoomMirrorWriterProvider,
                          public IRoomInterRoomSink,
                          public IRoomSessionEndedSink,
                          public IServerRoomManager {
public:
    explicit ServerRoomManager(protocol::RoomId roomId,
                         RoomManagerMode mode = RoomManagerMode::Observe);
    ~ServerRoomManager() override;

    ServerRoomManager(const ServerRoomManager&) = delete;
    ServerRoomManager& operator=(const ServerRoomManager&) = delete;

    protocol::RoomId roomId() const noexcept override { return roomId_; }
    // v5.8：管家身份 GUID（随房间创建，与房间同生命周期）。
    const protocol::Guid& managerGuid() const noexcept { return managerGuid_; }
    RoomManagerMode mode() const noexcept { return mode_; }
    // 兼容入口：等价于切换 Host 角色的接管标记；分播侧请用 setTakeover(Replica, ...)。
    void setMode(RoomManagerMode mode) noexcept;
    // P3b：按角色维度设置接管标记，房间层不出现角色比较。
    void setTakeover(protocol::Role role, bool active) noexcept;
    bool takeoverActive(protocol::Role role) const noexcept;
    // 接管执行器：接管中的角色消息经此转交旧业务执行路径。
    void setHostContext(IRoomContext* context) noexcept { hostContext_ = context; }

    // 新栈执行器出口：把已校验的入站消息定向回发（HostCommandResult/Ack 等）。
    using SessionSender = std::function<bool(protocol::RoomId, protocol::Role,
                                             protocol::Guid, const protocol::Message&)>;
    void setSessionSender(SessionSender sender) noexcept { sessionSender_ = std::move(sender); }
    // 决策点日志出口：由编排层接到正式日志系统，不写临时文件。
    void setDiagnosticSink(std::function<void(const std::string&)> sink) noexcept
    {
        diagnosticSink_ = std::move(sink);
    }
    // 播完通知出口：编排层据此回执并推进下一首。
    using PlaybackFinishedSink =
        std::function<void(protocol::RoomId, const protocol::PlaybackFinished&)>;
    void setPlaybackFinishedSink(PlaybackFinishedSink sink) noexcept
    {
        playbackFinishedSink_ = std::move(sink);
    }
    // 上一个/下一个：状态机只提交命令，游标推进与换素材由编排层统一完成。
    using AdjacentCommandSink =
        std::function<void(protocol::RoomId, protocol::CommandType)>;
    void setAdjacentCommandSink(AdjacentCommandSink sink) noexcept
    {
        adjacentCommandSink_ = std::move(sink);
    }
    // 主播时间码中继：新栈只转发，不改房内状态。
    using TimecodeSink = std::function<void(protocol::RoomId, const protocol::Timecode&)>;
    void setTimecodeSink(TimecodeSink sink) noexcept { timecodeSink_ = std::move(sink); }
    // 主播对管家下行消息的通用应答：编排层据此确认发出/重发/退回。
    using HostAckSink = std::function<void(protocol::RoomId, const protocol::HostAck&)>;
    void setHostAckSink(HostAckSink sink) noexcept { hostAckSink_ = std::move(sink); }

    // P3c：运行时状态所有权。配置齐全后，本房间的 RoomRuntime 由 ServerRoomManager 持有。
    void setRuntimeContext(storage::IRoomStateStore* store,
                           IRoomRuntimeHost* host,
                           std::size_t dedupCapacity) noexcept;
    bool hasRuntimeContext() const noexcept;
    // 本房未配置运行时工厂时返回 nullptr，由编排层回退到自持存储。
    RoomRuntime* ensureRuntime(protocol::RoomId roomId, bool* created);
    RoomRuntime* runtime() const noexcept { return runtime_.get(); }

    // v5.5 镜像归属：本房唯一的镜像写入者；未启用灰度时返回 nullptr。
    IRoomMirrorWriter* mirrorWriter(protocol::RoomId roomId) override;
    void setMirrorEnabled(bool enabled) noexcept { mirrorEnabled_ = enabled; }
    bool mirrorEnabled() const noexcept { return mirrorEnabled_; }
    void setMirrorPublisher(IRoomMirrorPublisher* publisher);
    bool hasRuntime() const noexcept { return runtime_ != nullptr; }
    // 已提交房间状态（仍由 RoomActor 持有）；未创建运行时返回 nullptr。
    const RoomState* committedState() const noexcept;

    // P4：状态写入口。运行时未创建时返回 nullptr，调用方回退旧路径。
    IRoomStateWriter* stateWriter() noexcept { return runtime_ ? this : nullptr; }
    // P4：校验后消息入口。只有角色接管集合内的消息返回 true（已执行）。
    bool routeValidated(const SessionRef& session,
                        const protocol::Message& message) override;

    // IRoomStateWriter：全部转交本房 RoomActor，旧路径不删。
    RoomStatus ensureMode(std::uint8_t syncStrictness) override;
    RoomStatus prepare(const protocol::Prepare& prepare) override;
    // 指针前移：收到主播播完回执时写回房间状态，后续快照/进房立即看到新索引。
    RoomStatus advancePlaylistIndex(std::uint32_t index);
    RoomStatus scheduled(const protocol::Scheduled& scheduled) override;
    const RoomState& state() const override;

    // 原始字节入口：内部按连接维护 FrameDecoder，自己拆帧/解码/校验。
    void onBytes(const SessionRef& session, protocol::ByteView bytes);
    // 已拆好的完整帧入口（后续接管阶段可直接使用）。
    // allowExecution=false 时只观察不执行，供校验后入口接管时避免双执行。
    void deliver(const SessionRef& session,
                 const protocol::FrameHeader& header,
                 protocol::ByteView payload,
                 bool allowExecution = true);

    void onBound(const SessionRef& session);
    // 生命周期入口：与 bindSession/releaseSession 同口径，成员表仍在本房内部维护。
    void onClosed(const SessionRef& session, TeardownReason reason);
    // v5.5 切房：绑定/释放单个会话；释放不清零整房镜像与轮次。
    bool bindSession(const SessionRef& session);
    // v5.6：管家按配置分配房内槽位（0..maxMembers-1），并做容量校验；
    // 满员返回 false，outSlot 不回填。只持有引用，不销毁会话。
    bool bindSession(const SessionRef& session, std::uint8_t* outSlot);
    bool releaseSession(const SessionRef& session, TeardownReason reason);
    // 每房人数上限（含主播），由 Catalog 按配置注入。
    void setMaxMembers(std::size_t maxMembers) noexcept { maxMembers_ = maxMembers; }
    std::size_t maxMembers() const noexcept { return maxMembers_; }
    // v5.6/E2E：当前已绑定成员数（准入日志与容量判定共用）。
    std::size_t memberCount() const noexcept { return boundSessions_.size(); }
    // R-20：目录层遍历管家，读取「当前播放素材」属性值汇总，不读内部字段。
    bool hasPlayingMaterial(std::uint32_t* playlistIndex = nullptr,
                            std::string* materialId = nullptr) const;
    // R-50：判据按房算、不看角色——房内任一成员在播（含暂停）即禁止换素材。
    bool anyMemberPlaying() const;    bool hasHost() const noexcept { return hostBound_; }
    // Follow 首窗：0 表示不限制（Sync-Lock）；主播加入开窗，分播加入重置。
    void setFollowJoinWindowUs(protocol::MonoUs windowUs) noexcept { followJoinWindowUs_ = windowUs; }
    // Follow 专属门控：与 Sync-Lock 完全分开，不共用。
    void setFollowMode(bool followMode) noexcept { followMode_ = followMode; }
    bool followMode() const noexcept { return followMode_; }
    // 轮间固定兜底值；由配置项约定（默认 10s），自动播放同样使用该值。
    void setInterRoundWindowUs(protocol::MonoUs windowUs) noexcept
    {
        interRoundWindowUs_ = windowUs;
    }
    void setFollowLoadAckTimeoutUs(protocol::MonoUs timeoutUs) noexcept
    {
        followLoadAckTimeoutUs_ = timeoutUs;
    }
    void setFollowPlayingAckTimeoutUs(protocol::MonoUs timeoutUs) noexcept
    {
        followPlayingAckTimeoutUs_ = timeoutUs;
    }
    // 进房加载首项：下发 Prepare 后武装该成员的回执超时。
    void armFollowLoadDeadline(protocol::Role role,
                               protocol::Guid sessionId,
                               protocol::MonoUs nowMonoUs);
    void armFollowLoadDeadlines(protocol::MonoUs nowMonoUs);
    void noteFollowAwaitingLoad(protocol::Guid sessionId);
    void armFollowLoadForAwaiting(protocol::MonoUs nowMonoUs);
    void noteFollowLoaded(protocol::Role role, protocol::Guid sessionId);
    // 本轮 Prepare 已下发：重置动态测量起点，并武装主播加载超时。
    void noteFollowPrepareSent(protocol::MonoUs nowMonoUs);
    // 动态起播截止：主播 Ready + 1s；无有效测量返回 0（调用方回退固定配置）。
    protocol::MonoUs followDynamicStartDeadlineUs() const noexcept;
    // 主播本轮加载未就绪且加载超时未到：起播门不得判失败。
    bool followHostLoadPending(protocol::MonoUs nowMonoUs) const noexcept;
    bool hasFollowLoadPending(protocol::Role role, protocol::Guid sessionId) const;
    // R-31：起播门收口。同一调用内校验回执、把未回执成员房内除名并关闭进房通道；
    // 返回主播是否仍就绪（true 表示可以立即起播）。除名只删本房数据，不关会话与连接。
    bool finalizeFollowStartGate(protocol::MonoUs nowMonoUs);
    void closeFollowJoinWindow() noexcept;
    // 素材准备统一由管家编排：保存当前素材 Prepare，并在成员绑定时下发/计时。
    void setCurrentFollowPrepare(const protocol::Prepare& prepare);
    void onSessionBound(const SessionRef& session);
    // 开播后播放回执：以主播首条 playing 时间码为基准。
    void armFollowPlayingAck(protocol::PlaybackId playbackId,
                             const std::vector<protocol::Guid>& expectedReplicas,
                             protocol::MonoUs nowMonoUs);
    std::vector<SessionRef> boundSessionRefs() const;
    bool followJoinWindowOpen(protocol::MonoUs nowMonoUs) const noexcept
    {
        return followJoinWindowUs_ == 0 ||
               (hostBound_ && followJoinWindowArmed_ &&
                nowMonoUs < followJoinWindowDeadlineMonoUs_);
    }
    std::uint8_t slotOf(protocol::Role role, protocol::Guid sessionId) const;
    // 本房成员表只读查询（诊断/单测用，不对外暴露成员指针）。
    std::size_t boundSessionCount() const noexcept { return boundSessions_.size(); }
    bool hasBoundSession(protocol::Role role, protocol::Guid sessionId) const noexcept;
    // 只读快照：按 (角色, 会话) 取本房绑定；查不到返回 false，不创建任何状态。
    bool sessionRef(protocol::Role role, protocol::Guid sessionId, SessionRef* out) const;
    // v5.5 收尾：本房踢出全部成员并清零镜像/房间数据；完成前不可销毁。
    void beginTeardown(protocol::MonoUs nowMonoUs);
    // 收尾（延迟通知版）：只切收尾状态并返回当前已绑定会话快照，不发任何通知。
    // 调用方若在工作线程，必须拿快照后投回事件循环再发踢人通知。
    // started 非空时回填本次是否真正由 Idle 进入了 Draining。
    std::vector<SessionRef> beginTeardownDeferred(protocol::MonoUs nowMonoUs,
                                                  bool* started = nullptr);
    void pollTeardown(protocol::MonoUs nowMonoUs);
    RoomTeardownState teardownState() const noexcept { return teardownState_; }

    // v5.6 踢人归本层：只做本房收口（摘成员、复位镜像、清该会话在本房的状态），
    // 不上报会话层、不触发连接关闭、不产生跨层事件。默认关闭，关闭时走旧路径。
    void setKickOwnership(bool enabled) noexcept;
    bool kickOwnership() const noexcept { return kickOwnership_; }
    // 踢人入口：只入本层队列，由 onTick 按序执行；不在调用方上下文里改房内状态。
    void requestKick(const SessionRef& target, protocol::MonoUs atMonoUs);
    // 队列观测（诊断/单测用）。
    std::size_t pendingKickRequests() const;
    std::size_t pendingKickOutcomes() const;
    std::size_t droppedKicks() const;

    void onTick(protocol::MonoUs nowMonoUs);
    // v5.5：连接层节拍直达时，由本房驱动镜像/时间码/控制下发；
    // 未接管镜像的房间直接返回，仍由编排层旧 tick 负责。
    void driveMirrorTick(protocol::MonoUs nowMonoUs);
    // v5.5 拉取式：只给“可以拉了”的信号，时刻与存活数据向连接层查询。
    // 旧实现原样保留（含存活查询）；新路径请用 driveMirrorTick/onRoomSessionEnded。
    void pullMirrorTick(protocol::MonoUs nowMonoUs, const session::IRoomLivenessQuery& liveness);
    // v5.5 推送：断线/超时事件到达即收尾；同代际重复事件只收尾一次。
    // 旧实现原样保留（区分断开原因）；新路径请用 onRoomSessionEnded。
    void applySessionEvent(const session::RoomSessionEvent& event);
    // v5.6 IRoomSessionEndedSink：推送回调只入本层异常队列，不在回调里改房内状态。
    // 队列由 onTick 按序消费：先释放本房绑定，再复位镜像。
    void onRoomSessionEnded(const RoomSessionEnded& event) override;
    // 队列观测（诊断/单测用）：待处理条数与因满丢弃条数。
    std::size_t pendingSessionEnded() const noexcept { return sessionEndedQueue_.size(); }
    std::size_t droppedSessionEnded() const noexcept { return sessionEndedDropped_; }
    void setHandoffLedger(RoomHandoffLedger* ledger) noexcept { handoffLedger_ = ledger; }
    // v5.5 四段链路：上行/控制中继由中间层注入；为空时保持旧直连路径。
    void setUplinkRelay(IRoomUplinkRelay* relay) noexcept { uplinkRelay_ = relay; }
    // v5.5 跨房预留：只注入按房号转发的通道，管家不持有其它房间指针。
    void setInterRoomChannel(IRoomInterRoomChannel* channel) noexcept { interRoomChannel_ = channel; }
    // 跨房发送：由本管家发起，填来源房号/角色/会话，目标是房号而非对象。
    RoomInterRoomResult sendToRoom(protocol::RoomId targetRoomId,
                                   protocol::Role sourceRole,
                                   protocol::Guid sourceSessionId,
                                   const protocol::Message& payload);
    RoomInterRoomResult sendToRoom(protocol::RoomId targetRoomId,
                                   const protocol::Message& payload);
    // 目标管家入口：本房接收跨房消息；房内处理仍在本类，不跨层。
    RoomInterRoomResult onInterRoomMessage(const RoomInterRoomMessage& message) override;
    // 下行入口：连接层经 Catalog 按房号转交，由管家决定并下发给本房播放者。
    bool deliverToRoom(const protocol::Message& message);
    void dropConnection(std::uint64_t connectionId);

    const RoomObservation& observation() const noexcept { return observed_; }
    // R-28：主播全量状态副本只读出口。
    const HostStateCopy& hostStateCopy() const noexcept { return hostStateCopy_; }
    // 最近一条已校验消息的期望记录（供观察器与旧路径结果比对）。
    const RoomExpectation& lastExpectation() const noexcept { return lastExpectation_; }
    void recordComparison(ComparisonOutcome outcome, const RoomMismatch& mismatch);

    // IRoomContext：P0 一律拒绝并计数，绝不对外产生副作用。
    bool send(const SessionRef& target, const protocol::Message& message) override;
    std::size_t broadcast(const protocol::Message& message, bool includeHost) override;
    void requestTeardown(const SessionRef& target, TeardownReason reason) override;
    void logEvent(const char* event, const std::string& detail) override;
    // 接管中的角色把消息转交给注入的旧业务执行器；未接管一律拒绝。
    bool executeHostMessage(const SessionRef& session,
                            const protocol::Message& message) override;
    bool executeReplicaMessage(const SessionRef& session,
                               const protocol::Message& message) override;

private:
    struct ConnectionState {
        protocol::FrameDecoder decoder{protocol::kMaxPayloadBytes};
    };

    IRoomRoleHandler* roleHandler(protocol::Role role) const;
    // 新栈业务执行器：未注入旧上下文/中继时，入站消息直接落到本房 RoomActor。
    bool dispatchToRoomMachine(const SessionRef& session,
                               const protocol::Message& message);
    void diagnose(const std::string& line) const;
    void resetConnection(std::uint64_t connectionId);
    // R-28：主播上报消息到达时刷新状态副本；只观察，不改执行路径。
    void noteHostMessage(const protocol::Message& message, protocol::MonoUs nowMonoUs);
    // 按 (角色, 会话) 查找本房绑定；成员表以连接为键，这里只做定位。
    bool findBoundSession(protocol::Role role,
                          protocol::Guid sessionId,
                          SessionRef* out) const;
    // 角色声明的离房复位：只复位镜像，不清成员表（成员由 releaseSession 处理）。
    void resetMirrorForDeparture();
    // 本层异常队列：按到达顺序消费“会话已结束”，处理期间不再接收回调内改动。
    void processSessionEndedQueue();
    // 单条“会话已结束”的本房事务：释放绑定 + 角色声明的镜像复位。
    void applySessionEnded(const RoomSessionEnded& event);
    // 本层踢人：入口入队，tick 内按序执行；执行只摘本房绑定并记本地结果，不外发。
    void enqueueKick(const SessionRef& target, protocol::MonoUs atMonoUs);
    void processKickQueue();
    // 旧实现保留：曾从调用线程直接向会话层发踢人通知；现已封闭、不参与选择。
    void legacyKickViaHostContext(const SessionRef& target);
    // 会话在本房是否仍有有效绑定（按连接 + 角色/会话/代际核对）。
    bool isSessionBound(const SessionRef& session) const;
    // 本房已本地踢出的会话代际：用于丢弃其后仍到达的该会话消息，不跨层。
    void markLocallyRetired(protocol::Role role,
                            protocol::Guid sessionId,
                            std::uint64_t generation);
    bool isLocallyRetired(protocol::Role role,
                          protocol::Guid sessionId,
                          std::uint64_t generation) const;
    // 收尾完成后的本房数据清零：镜像/运行时/成员/连接/去重记录全部释放。
    void clearRoomData();

    // 异常队列上限：防止节拍停滞时无限堆积；满时丢最旧并计数。
    static constexpr std::size_t kSessionEndedQueueCapacity = 256;
    static constexpr std::size_t kKickQueueCapacity = 256;

    protocol::RoomId roomId_ = 0;
    // v5.8：管家身份 GUID，创建即固定，房间销毁前稳定不变。
    protocol::Guid managerGuid_ = protocol::newGuid();
    RoomManagerMode mode_ = RoomManagerMode::Observe;
    // v5.6：每房人数上限（含主播），默认 6；由 Catalog 配置注入。
    std::size_t maxMembers_ = 6;
    // Follow 首窗状态：主播绑定开窗，分播每次加入重置，主播离开关窗。
    protocol::MonoUs followJoinWindowUs_ = 0;
    protocol::MonoUs interRoundWindowUs_ = 10'000'000;
    protocol::MonoUs followJoinWindowDeadlineMonoUs_ = 0;
    bool followJoinWindowArmed_ = false;
    bool hostBound_ = false;
    // Follow 专属：进房加载首项回执与开播后播放回执，Sync-Lock 不使用。
    bool followMode_ = false;
    protocol::MonoUs followLoadAckTimeoutUs_ = 0;
    protocol::MonoUs followPlayingAckTimeoutUs_ = 0;
    std::map<protocol::Guid, protocol::MonoUs> followLoadDeadlines_;
    protocol::MonoUs followHostLoadDeadlineUs_ = 0;
    // 动态轮间测量：本轮 Prepare 发给主播的时刻、主播 Ready 时刻；0=未测量。
    protocol::MonoUs followHostPrepareSentUs_ = 0;
    protocol::MonoUs followHostReadyUs_ = 0;
    // R-28：主播全量状态副本。
    HostStateCopy hostStateCopy_;
    // 轮间加入、尚未收到下一轮 Prepare 的分播：下一轮下发时再武装加载超时。
    std::set<protocol::Guid> followAwaitingLoad_;
    // Follow 当前素材：由管家下发，会话层只提供列表与刷新。
    std::optional<protocol::Prepare> currentFollowPrepare_;
    bool followPlayingAckArmed_ = false;
    protocol::PlaybackId followPlayingAckPlaybackId_ = 0;
    protocol::MonoUs followHostPlayingAckAtUs_ = 0;
    std::set<protocol::Guid> followPlayingExpected_;
    std::set<protocol::Guid> followPlayingAcked_;
    // R-50：各成员最近一次上报的在播状态；成员离开即删除，用于全服在播判据。
    std::map<protocol::Guid, bool> memberPlaying_;
    IRoomContext* hostContext_ = nullptr;
    // 新栈执行器出口与诊断出口；为空时保持原有行为（不新增副作用）。
    SessionSender sessionSender_;
    std::function<void(const std::string&)> diagnosticSink_;
    PlaybackFinishedSink playbackFinishedSink_;
    AdjacentCommandSink adjacentCommandSink_;
    TimecodeSink timecodeSink_;
    HostAckSink hostAckSink_;
    // v5.5：中间层中继；非空时上下行都经 Catalog，不直连连接层。
    IRoomUplinkRelay* uplinkRelay_ = nullptr;
    // v5.5：跨房通道由 Catalog 注入；为空时跨房发送返回 Rejected（不静默丢弃）。
    IRoomInterRoomChannel* interRoomChannel_ = nullptr;
    std::uint64_t interRoomReceived_ = 0;
    // P3c：每房运行时状态容器；所有权在本房间管理者，而不是编排层。
    std::unique_ptr<RoomRuntime> runtime_;
    // v5.5：每房唯一的镜像写入者；开启灰度后由本对象驱动写入与下发。
    std::unique_ptr<RoomMirrorEngine> mirrorEngine_;
    IRoomMirrorPublisher* mirrorPublisher_ = nullptr;
    bool mirrorEnabled_ = false;
    // v5.5：连接层节拍接管时的交接台账；为空则只驱动镜像下发。
    RoomHandoffLedger* handoffLedger_ = nullptr;
    // v5.5 推送去重：记录每个 (角色, 会话) 已收尾的代际，重复事件只处理一次。
    std::map<std::pair<protocol::Role, protocol::Guid>, std::uint64_t>
        finalizedGeneration_;
    storage::IRoomStateStore* runtimeStore_ = nullptr;
    IRoomRuntimeHost* runtimeHost_ = nullptr;
    std::size_t runtimeDedupCapacity_ = kDefaultDedupCapacity;
    std::map<std::uint64_t, ConnectionState> connections_;
    std::map<protocol::Role, std::unique_ptr<IRoomRoleHandler>> roleHandlers_;
    // v5.5：本房当前绑定会话，收尾时逐一踢出；不依赖连接层名册。
    std::map<std::uint64_t, SessionRef> boundSessions_;
    // v5.6：推送进来的“会话已结束”只入队，由 tick 按序消费，不在回调里直接改房内状态。
    std::deque<RoomSessionEnded> sessionEndedQueue_;
    std::size_t sessionEndedDropped_ = 0;
    // v5.6 踢人队列：入口请求与本地结果都留在本层，队列互斥以兼容工作线程入口。
    mutable std::mutex kickMutex_;
    std::deque<RoomKickRequest> kickRequests_;
    std::deque<RoomKickOutcome> kickOutcomes_;
    std::size_t kickDropped_ = 0;
    bool kickOwnership_ = false;
    // 本房已踢出的 (角色, 会话) → 代际；用于丢弃其后仍到达的消息，不跨层。
    std::map<std::pair<protocol::Role, protocol::Guid>, std::uint64_t>
        locallyRetired_;
    RoomTeardownState teardownState_ = RoomTeardownState::Idle;
    protocol::MonoUs teardownDeadlineUs_ = 0;
    RoomObservation observed_;
    RoomExpectation lastExpectation_;
    std::string lastEvent_;
};

} // namespace syncplayer::servercatalog
