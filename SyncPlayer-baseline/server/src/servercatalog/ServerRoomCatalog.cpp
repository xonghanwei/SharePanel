#include "syncplayer/servercatalog/ServerRoomCatalog.h"

#include <algorithm>
#include <cstdio>
#include <type_traits>
#include <utility>
#include <variant>

#include "syncplayer/transport/MonoClock.h"

namespace syncplayer::servercatalog {
namespace {

ServerJobFailure toServerFailure(const JobException& event)
{
    ServerJobFailure failure;
    failure.jobId = event.jobId;
    failure.roomId = event.roomId;
    failure.sessionId = event.sessionId;
    failure.connectionId = event.connectionId;
    failure.status = static_cast<std::uint8_t>(event.status);
    failure.atMonoUs = event.atMonoUs;
    switch (event.reason) {
    case JobExceptionReason::RetryExhausted:
        failure.kind = ServerExceptionKind::RetryExhausted;
        break;
    case JobExceptionReason::DestroyTimedOut:
        failure.kind = ServerExceptionKind::DestroyTimedOut;
        break;
    case JobExceptionReason::ExecutionThrew:
    case JobExceptionReason::DequeuedStale:
        failure.kind = ServerExceptionKind::JobFailed;
        break;
    }
    return failure;
}

JobPtr makeSessionJob(JobKind kind,
                      JobPriority priority,
                      protocol::Role role,
                      protocol::Guid sessionId,
                      std::uint64_t connectionId,
                      std::uint64_t generation,
                      protocol::RoomId fromRoomId,
                      protocol::RoomId targetRoomId,
                      session::ServerRoomCommandCallback onDone)
{
    auto job = std::make_shared<Job>();
    job->kind = kind;
    job->priority = priority;
    job->context.connectionId = connectionId;
    job->context.generation = generation;
    job->context.role = role;
    job->context.sessionId = sessionId;
    job->context.fromRoomId = fromRoomId;
    job->context.targetRoomId = targetRoomId;
    job->onDone = std::move(onDone);
    return job;
}

// 轮次字段探测：有 epoch/playbackId 的消息按原值登记与核对，没有的记 0。
template <typename T, typename = void>
struct HasRoundFields : std::false_type {};

template <typename T>
struct HasRoundFields<T,
                      std::void_t<decltype(std::declval<const T&>().epoch),
                                  decltype(std::declval<const T&>().playbackId)>>
    : std::true_type {};

struct RoundFields {
    protocol::Epoch epoch = 0;
    protocol::PlaybackId playbackId = 0;
};

RoundFields roundOf(const protocol::Message& message)
{
    RoundFields out;
    std::visit([&out](const auto& typed) {
        using T = std::decay_t<decltype(typed)>;
        if constexpr (HasRoundFields<T>::value) {
            out.epoch = typed.epoch;
            out.playbackId = typed.playbackId;
        }
    }, message);
    return out;
}

// 指令标记探测：带 commandId 的消息可打标与核对，没有的记 0。
template <typename T, typename = void>
struct HasCommandId : std::false_type {};

template <typename T>
struct HasCommandId<T, std::void_t<decltype(std::declval<const T&>().commandId)>>
    : std::true_type {};

std::uint64_t commandIdOf(const protocol::Message& message)
{
    std::uint64_t out = 0;
    std::visit([&out](const auto& typed) {
        using T = std::decay_t<decltype(typed)>;
        if constexpr (HasCommandId<T>::value) {
            out = typed.commandId;
        }
    }, message);
    return out;
}

protocol::Message withCommandId(protocol::Message message, std::uint64_t commandId)
{
    std::visit([commandId](auto& typed) {
        using T = std::decay_t<decltype(typed)>;
        if constexpr (HasCommandId<T>::value) {
            typed.commandId = commandId;
        }
    }, message);
    return message;
}

// v5.8：指令信封探测/打标（Prepare/Scheduled/ControlEvent 带收发方 sessionId 与发送时刻）。
template <typename T, typename = void>
struct HasSenderGuid : std::false_type {};

template <typename T>
struct HasSenderGuid<T, std::void_t<decltype(std::declval<const T&>().senderGuid)>>
    : std::true_type {};

template <typename T, typename = void>
struct HasEnvelope : std::false_type {};

template <typename T>
struct HasEnvelope<T,
                   std::void_t<decltype(std::declval<const T&>().senderGuid),
                               decltype(std::declval<const T&>().receiverGuid),
                               decltype(std::declval<const T&>().sentMonoUs)>>
    : std::true_type {};

protocol::Guid senderGuidOf(const protocol::Message& message)
{
    protocol::Guid out{};
    std::visit([&out](const auto& typed) {
        using T = std::decay_t<decltype(typed)>;
        if constexpr (HasSenderGuid<T>::value) {
            out = typed.senderGuid;
        }
    }, message);
    return out;
}

protocol::Message withEnvelope(protocol::Message message,
                               const protocol::Guid& sender,
                               const protocol::Guid& receiver,
                               protocol::MonoUs sentMonoUs)
{
    std::visit([&](auto& typed) {
        using T = std::decay_t<decltype(typed)>;
        if constexpr (HasEnvelope<T>::value) {
            typed.senderGuid = sender;
            typed.receiverGuid = receiver;
            typed.sentMonoUs = sentMonoUs;
        }
    }, message);
    return message;
}

} // namespace

ServerRoomCatalog::ServerRoomCatalog(storage::IRoomStateStore& store,
                                     Config config,
                                     JobFailureHandler jobFailureHandler,
                                     ClockFn clock)
    : store_(store)
    , config_(config)
    , clock_(std::move(clock))
    , exceptionQueue_(std::move(jobFailureHandler), clock_)
    , scheduler_([this](const JobPtr& job) { return executeJob(job); }, clock_)
{
}

ServerRoomCatalog::~ServerRoomCatalog()
{
    stop();
}

void ServerRoomCatalog::setSessionValidator(SessionValidator validator)
{
    scheduler_.setValidator(std::move(validator));
}

void ServerRoomCatalog::setSessionExceptionSink(ServerJobScheduler::ExceptionSink sink)
{
    sessionExceptionSink_ = std::move(sink);
    if (sessionExceptionSink_) {
        scheduler_.setSessionExceptionSink(sessionExceptionSink_);
    }
}

void ServerRoomCatalog::setExceptionLogSink(observability::IExceptionLogSink* sink) noexcept
{
    exceptionLogSink_ = sink;
    exceptionQueue_.setLogSink(sink);
    scheduler_.setExceptionLogSink(sink);
}

void ServerRoomCatalog::setDeliveryPost(ServerJobScheduler::DeliveryPost post)
{
    scheduler_.setDeliveryPost(std::move(post));
}

void ServerRoomCatalog::start(const std::vector<protocol::RoomId>& roomIds)
{
    if (started_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(roomMutex_);
        configuredRoomIds_ = roomIds;
        defaultRoomId_ = roomIds.empty() ? 0 : roomIds.front();
    }
    shutdownClean_.store(true, std::memory_order_relaxed);

    // 异常队列先起，保证启动窗口内的调度异常也能入队。
    exceptionQueue_.start();
    scheduler_.setExceptionSink([this](const JobException& event) {
        exceptionQueue_.postJobFailure(toServerFailure(event));
    });
    if (sessionExceptionSink_) {
        scheduler_.setSessionExceptionSink(sessionExceptionSink_);
    }
    scheduler_.setQueueParams(config_.queueCapacity,
                              config_.waitTimeoutUs,
                              config_.maxAttempts,
                              config_.retryIntervalUs);
    scheduler_.start();

    // 生命周期入口：管家与房间融合，随房间在启动期一起创建并常驻。
    std::lock_guard<std::mutex> lock(roomMutex_);
    for (const protocol::RoomId roomId : roomIds) {
        // v5.8：房间 sessionId 在启动期按配置房号生成，运行期稳定不变。
        roomGuids_[roomId] = protocol::newGuid();
        auto manager = std::make_unique<ServerRoomManager>(roomId, RoomManagerMode::Takeover);
        manager->setMaxMembers(config_.maxMembersPerRoom);
        manager->setFollowMode(config_.syncStrictness == 0);
        manager->setFollowJoinWindowUs(config_.syncStrictness == 0
                                           ? config_.followJoinWindowUs
                                           : 0);
        manager->setFollowLoadAckTimeoutUs(config_.syncStrictness == 0
                                               ? config_.followLoadAckTimeoutUs
                                               : 0);
        manager->setFollowPlayingAckTimeoutUs(config_.syncStrictness == 0
                                                  ? config_.followPlayingAckTimeoutUs
                                                  : 0);
        manager->setRuntimeContext(&store_, this, config_.dedupCapacity);
        manager->setMirrorPublisher(this);
        manager->setMirrorEnabled(true);
        manager->setTakeover(protocol::Role::Host, true);
        manager->setTakeover(protocol::Role::Replica, true);
        prepareRoom(*manager, roomId);
        (void)index_.bind(std::move(manager));
    }
}

void ServerRoomCatalog::setSessionSender(SessionSender sender)
{
    sessionSender_ = std::move(sender);
    std::lock_guard<std::mutex> lock(roomMutex_);
    for (const protocol::RoomId roomId : configuredRoomIds_) {
        if (ServerRoomManager* manager = managerFor(roomId)) {
            manager->setSessionSender(sessionSender_);
        }
    }
}

void ServerRoomCatalog::setDiagnosticSink(DiagnosticSink sink)
{
    diagnosticSink_ = std::move(sink);
    std::lock_guard<std::mutex> lock(roomMutex_);
    for (const protocol::RoomId roomId : configuredRoomIds_) {
        if (ServerRoomManager* manager = managerFor(roomId)) {
            manager->setDiagnosticSink(diagnosticSink_);
        }
    }
}

void ServerRoomCatalog::onPlaybackFinished(protocol::RoomId roomId,
                                           const protocol::PlaybackFinished& finished)
{
    if (!started_.load(std::memory_order_acquire)) {
        return;
    }
    std::lock_guard<std::mutex> lock(roomMutex_);
    processPlaybackFinished(roomId, finished);
}

void ServerRoomCatalog::processPlaybackFinished(
    protocol::RoomId roomId,
    const protocol::PlaybackFinished& finished)
{
    ServerRoomManager* manager = managerFor(roomId);
    RoomRuntime* runtime = manager == nullptr ? nullptr : manager->runtime();
    if (runtime == nullptr) {
        return;
    }
    const RoomState state = runtime->actor->state();
    const protocol::MonoUs now = clock_ ? clock_() : transport::steadyNowMonoUs();

    const bool sameRound =
        finished.epoch == state.epoch && finished.playbackId == state.playbackId;
    if (sessionSender_ != nullptr) {
        protocol::PlaybackFinishedAck ack;
        ack.roomId = roomId;
        ack.epoch = finished.epoch;
        ack.playbackId = finished.playbackId;
        ack.controlRev = state.controlRev;
        ack.finishPositionUs = finished.finishPositionUs;
        ack.attemptEcho = finished.attempt;
        ack.result = sameRound ? protocol::PlaybackFinishResult::Cleared
                               : protocol::PlaybackFinishResult::StaleRound;
        ack.mirrorPositionUs = 0;
        ack.serverMonoUs = now;
        (void)sessionSender_(roomId, protocol::Role::Host, finished.auth.sessionId, ack);
    }
    diagnose("finished room=" + std::to_string(roomId) +
             " epoch=" + std::to_string(finished.epoch) +
             " playbackId=" + std::to_string(finished.playbackId) +
             " cause=" + std::to_string(static_cast<int>(finished.cause)) +
             " sameRound=" + std::to_string(sameRound));
    if (!sameRound) {
        return;
    }
    // Follow：同一轮次的重复播完回执不得重复前移指针。
    if (config_.syncStrictness == 0) {
        const auto advanced = lastFinishedAdvanced_.find(roomId);
        if (advanced != lastFinishedAdvanced_.end() &&
            advanced->second == finished.playbackId) {
            diagnose("finished-duplicate room=" + std::to_string(roomId) +
                     " playbackId=" + std::to_string(finished.playbackId));
            return;
        }
        lastFinishedAdvanced_[roomId] = finished.playbackId;
        // R-08/R-36：窗口起点是主播播完回执；即使已经没有下一项也照常开窗。
        // 轮间固定值统一由配置项约定（默认 10s），自动播放不再单独缩短；
        // 动态测量可用时由起播门优先采用 Ready+1s。
        const protocol::MonoUs interRoundUs = config_.followInterRoundWindowUs;
        followInterRoundDeadlineUs_[roomId] = now + interRoundUs;
        diagnose("inter-round-arm room=" + std::to_string(roomId) +
                 " us=" + std::to_string(interRoundUs));
        // 主播播完回执等效于 Host 的正常 Stopped：先提交房内 EOF 状态，
        // 后续下一项 Prepare 才不会被当作播放中切素材而拒绝。
        if (state.phase != protocol::Phase::Idle &&
            state.phase != protocol::Phase::Preparing) {
            protocol::Stopped hostStopped;
            hostStopped.auth = finished.auth;
            hostStopped.epoch = finished.epoch;
            hostStopped.playbackId = finished.playbackId;
            hostStopped.reason = protocol::StopReason::Normal;
            const RoomStatus stoppedStatus =
                runtime->actor->stopped(hostStopped, protocol::Role::Host, now);
            if (!stoppedStatus.ok()) {
                diagnose("finished-stop-reject room=" + std::to_string(roomId) +
                         " code=" + std::to_string(static_cast<int>(stoppedStatus.code)) +
                         " detail=" + stoppedStatus.detail);
                return;
            }
        }
    }
    if (playlistSource_ == nullptr) {
        return;
    }

    const std::vector<PlaylistEntry> items = playlistSource_();
    if (items.empty()) {
        return;
    }
    const std::int64_t count = static_cast<std::int64_t>(items.size());
    const std::int64_t current = static_cast<std::int64_t>(state.playlistIndex);
    std::int64_t next = current;
    // 指针移动按主播端列表播放模式：0=顺序不循环，1=列表循环，2=单曲循环。
    switch (state.loopMode) {
    case 2:
        // 单曲循环：指针原地不动，重播同一项。
        next = (current >= 0 && current < count) ? current : 0;
        break;
    case 0:
        // 顺序不循环：前进一项；到末尾停播，不再下发下一项。
        next = current + 1;
        if (next >= count) {
            diagnose("finished-end room=" + std::to_string(roomId));
            return;
        }
        break;
    default:
        // 列表循环：前进一项；到末尾回绕第一项。
        next = (current + 1) % count;
        break;
    }

    protocol::Prepare prepare;
    prepare.epoch = state.epoch;
    prepare.playbackId = state.playbackId + 1;
    prepare.materialId = items[static_cast<std::size_t>(next)].materialId;
    prepare.materialHash = items[static_cast<std::size_t>(next)].materialHash;
    prepare.playlistRevision = items[static_cast<std::size_t>(next)].revision != 0
        ? items[static_cast<std::size_t>(next)].revision
        : state.playlistRevision;
    prepare.playlistIndex = static_cast<std::uint32_t>(next);
    prepare.startPositionUs = 0;
    prepare.syncStrictness = config_.syncStrictness;

    diagnose("switch room=" + std::to_string(roomId) +
             " from=" + std::to_string(state.playbackId) +
             " to=" + std::to_string(prepare.playbackId) +
             " index=" + std::to_string(next) + " reason=eos");
    autoStartArmed_.erase(roomId);
    if (state.phase == protocol::Phase::Idle) {
        if (config_.syncStrictness == 0) {
            (void)manager->advancePlaylistIndex(prepare.playlistIndex);
        }
        (void)beginRound(roomId, prepare);
        return;
    }
    // 仍处于旧轮次：统一停播，播完回执处理里再开轮间通道并生成下一项。
    if (config_.syncStrictness == 0) {
        // R-08/R-36：轮间通道只在主播播完回执后打开；此处不得提前设置窗口。
        manager->setCurrentFollowPrepare(prepare);
    }
    protocol::ControlEvent stop;
    stop.epoch = state.epoch;
    stop.playbackId = state.playbackId;
    stop.controlRev = nextControlRev(roomId, state.controlRev);
    stop.operationId = stop.controlRev;
    stop.hostSeq = stop.controlRev;
    stop.command = protocol::CommandType::Stop;
    stop.serverMonoUs = now;
    // Follow 已由 beginRound 直接换轮；再发 tracked Stop 会与下一项 Prepare 冲突，
    // 触发“一对一 HostAck 在途”误判并断开主播。Sync-Lock 仍走原 Stop/收尾路径。
    if (config_.syncStrictness != 0 && transport_ != nullptr) {
        (void)broadcastTracked(roomId, stop, true, false);
    }
    // 回执处理处即写回指针：不必等下一项 Prepare 生效，后续快照/进房立即看到新索引。
    if (config_.syncStrictness == 0) {
        (void)manager->advancePlaylistIndex(prepare.playlistIndex);
        // D2/R-26：不等分播停播回执收齐，立即逐个下发下一项。
        manager->setCurrentFollowPrepare(prepare);
        (void)beginRound(roomId, prepare);
        return;
    }
    (void)manager->advancePlaylistIndex(prepare.playlistIndex);
    pendingSwitch_[roomId] = PendingSwitch{prepare, now + config_.switchStopLeadUs};
}

void ServerRoomCatalog::prepareRoom(ServerRoomManager& manager, protocol::RoomId roomId)
{
    manager.setSessionSender(sessionSender_);
    manager.setDiagnosticSink(diagnosticSink_);
    manager.setPlaybackFinishedSink(
        [this](protocol::RoomId room, const protocol::PlaybackFinished& finished) {
            // 入站路径可能已持 roomMutex_，这里只入缓冲，由 onTick 统一处理。
            pendingFinished_.emplace_back(room, finished);
        });
    // 上一个/下一个：入站路径持锁，只入缓冲，由 onTick 推进游标并换素材。
    manager.setAdjacentCommandSink(
        [this](protocol::RoomId room, protocol::CommandType command) {
            pendingAdjacent_.emplace_back(room, command);
        });
    // 主播时间码：直接中继给分播，保持 50ms 级纠偏。
    manager.setTimecodeSink([this](protocol::RoomId room, const protocol::Timecode& timecode) {
        (void)publishTimecode(room, timecode);
    });
    // 通用规则：主播对任意管家下行消息的应答，入站路径只入队，由 onTick 统一确认。
    manager.setHostAckSink([this](protocol::RoomId room, const protocol::HostAck& ack) {
        pendingHostAckEvents_.emplace_back(room, ack);
    });

    bool created = false;
    RoomRuntime* runtime = manager.ensureRuntime(roomId, &created);
    if (runtime == nullptr) {
        return;
    }
    if (created) {
        (void)runtime->actor->load();
        const protocol::Epoch current = runtime->actor->state().epoch;
        const RoomStatus leaderStatus = runtime->actor->becomeLeader(current + 1);
        if (leaderStatus.ok()) {
            // 启动恢复：leader 就绪后把轮次复位为空闲，避免上一进程残留的 Playing 冻结新主播。
            (void)runtime->actor->resetRoom();
        }
        // Follow 轮间进房窗口与轮间窗口共用同一时长，Sync-Lock 不使用。
        if (config_.syncStrictness == 0) {
            runtime->actor->setInterRoundWindowUs(config_.followInterRoundWindowUs);
            manager.setInterRoundWindowUs(config_.followInterRoundWindowUs);
        }
    }
}

void ServerRoomCatalog::stop()
{
    if (!started_.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    std::vector<protocol::RoomId> ids;
    {
        std::lock_guard<std::mutex> lock(roomMutex_);
        ids = configuredRoomIds_;
    }
    // 关服：先对每个房间提交销毁作业，再排空调度并 join。
    for (const protocol::RoomId roomId : ids) {
        auto job = std::make_shared<Job>();
        job->kind = JobKind::DestroyRoom;
        job->priority = JobPriority::Idle;
        job->context.targetRoomId = roomId;
        job->deadlineUs = (clock_ ? clock_() : transport::steadyNowMonoUs()) + 2'000'000;
        if (!scheduler_.submitShutdown(job)) {
            // 调度已停：直接在调用线程做一次收尾。
            JobAttempt attempt;
            attempt.roomId = roomId;
            (void)executeJob(job);
        }
    }
    scheduler_.stopAndJoin();
    exceptionQueue_.stopAndJoin();

    bool clean = true;
    {
        std::lock_guard<std::mutex> lock(roomMutex_);
        for (const protocol::RoomId roomId : configuredRoomIds_) {
            if (ServerRoomManager* manager = managerFor(roomId)) {
                const protocol::MonoUs now = clock_ ? clock_() : transport::steadyNowMonoUs();
                manager->onTick(now);
                if (manager->teardownState() != RoomTeardownState::Complete) {
                    // 收尾没完成必须留痕：状态保持非 Complete，并上报日志对象。
                    clean = false;
                    if (exceptionLogSink_ != nullptr) {
                        observability::ExceptionRecord record;
                        record.layer = observability::ExceptionLayer::ServerCatalog;
                        record.type = observability::ExceptionType::ShutdownIncomplete;
                        record.roomId = roomId;
                        record.atMonoUs = now;
                        exceptionLogSink_->onException(record);
                    }
                }
            }
        }
        for (const protocol::RoomId roomId : configuredRoomIds_) {
            (void)index_.unbind(roomId);
        }
        configuredRoomIds_.clear();
        defaultRoomId_ = 0;
    }
    shutdownClean_.store(clean, std::memory_order_relaxed);
    if (!clean) {
        std::fprintf(stderr,
                     "[ServerRoomCatalog] shutdown incomplete: rooms kept for inspection\n");
    }
}

ServerRoomManager* ServerRoomCatalog::managerFor(protocol::RoomId roomId) const
{
    IServerRoomManager* manager = index_.find(roomId);
    return manager == nullptr ? nullptr : static_cast<ServerRoomManager*>(manager);
}

protocol::RoomId ServerRoomCatalog::resolveTarget(protocol::RoomId roomId) const
{
    return roomId == 0 ? defaultRoomId_ : roomId;
}

JobAttempt ServerRoomCatalog::executeJob(const JobPtr& job)
{
    JobAttempt attempt;
    attempt.roomId = job->context.targetRoomId;
    std::lock_guard<std::mutex> lock(roomMutex_);

    switch (job->kind) {
    case JobKind::EnterRoom: {
        const protocol::RoomId target = resolveTarget(job->context.targetRoomId);
        attempt.roomId = target;
        ServerRoomManager* manager = managerFor(target);
        if (manager == nullptr) {
            attempt.status = CommandStatus::FailedNotFound;
            return attempt;
        }
        SessionRef ref;
        ref.roomId = target;
        ref.role = job->context.role;
        ref.sessionId = job->context.sessionId;
        ref.connectionId = job->context.connectionId;
        ref.generation = job->context.generation;
        ref.authenticated = true;
        std::uint8_t slot = protocol::kUnassignedSlot;
        const bool bindOk = manager->bindSession(ref, &slot);
        // 满员走容量语义（AtCapacity -> SessionFull）；不要再用 FailedBind，
        // 否则服务层默认映射成 RoomUnavailable(10)。
        attempt.status = bindOk ? CommandStatus::Succeeded : CommandStatus::FailedAtCapacity;
        // E2E 入口日志：确认满员拒绝来自 bind 失败还是队列/容量状态。
        diagnose("enter-room room=" + std::to_string(target) +
                 " role=" + std::to_string(static_cast<int>(ref.role)) +
                 " sid=" + protocol::guidToHex(ref.sessionId) +
                 " bind=" + (bindOk ? std::string("ok") : std::string("failed")) +
                 " members=" + std::to_string(manager->memberCount()) +
                 " max=" + std::to_string(manager->maxMembers()) +
                 (bindOk ? " slot=" + std::to_string(static_cast<int>(slot)) : std::string()));
        if (attempt.status == CommandStatus::Succeeded) {
            attempt.slot = slot;
            if (RoomRuntime* runtime = manager->runtime()) {
                runtime->memberSlots[ref.sessionId] = std::make_pair(slot, ref.role);
            }
        }
        return attempt;
    }
    case JobKind::LeaveRoom: {
        attempt.roomId = job->context.fromRoomId;
        ServerRoomManager* manager = managerFor(job->context.fromRoomId);
        if (manager == nullptr) {
            attempt.status = CommandStatus::FailedNotFound;
            return attempt;
        }
        SessionRef ref;
        ref.roomId = job->context.fromRoomId;
        ref.role = job->context.role;
        ref.sessionId = job->context.sessionId;
        ref.connectionId = job->context.connectionId;
        ref.generation = job->context.generation;
        ref.authenticated = true;
        (void)manager->releaseSession(ref, TeardownReason::NormalClose);
        attempt.status = CommandStatus::Succeeded;
        return attempt;
    }
    case JobKind::SwitchRoom: {
        const protocol::RoomId target = resolveTarget(job->context.targetRoomId);
        attempt.roomId = target;
        ServerRoomManager* targetManager = managerFor(target);
        if (targetManager == nullptr) {
            attempt.status = CommandStatus::FailedNotFound;
            return attempt;
        }
        if (ServerRoomManager* fromManager = managerFor(job->context.fromRoomId)) {
            SessionRef from;
            from.roomId = job->context.fromRoomId;
            from.role = job->context.role;
            from.sessionId = job->context.sessionId;
            from.connectionId = job->context.connectionId;
            from.generation = job->context.generation;
            from.authenticated = true;
            (void)fromManager->releaseSession(from, TeardownReason::NormalClose);
        }
        SessionRef to;
        to.roomId = target;
        to.role = job->context.role;
        to.sessionId = !protocol::isNullGuid(job->context.targetSessionId)
            ? job->context.targetSessionId
            : job->context.sessionId;
        to.connectionId = job->context.connectionId;
        to.generation = job->context.generation;
        to.authenticated = true;
        std::uint8_t slot = protocol::kUnassignedSlot;
        attempt.status = targetManager->bindSession(to, &slot) ? CommandStatus::Succeeded
                                                                : CommandStatus::FailedBind;
        if (attempt.status == CommandStatus::Succeeded) {
            attempt.slot = slot;
            if (RoomRuntime* runtime = targetManager->runtime()) {
                runtime->memberSlots[to.sessionId] = std::make_pair(slot, to.role);
            }
        }
        return attempt;
    }
    case JobKind::DestroyRoom: {
        attempt.roomId = job->context.targetRoomId;
        ServerRoomManager* manager = managerFor(job->context.targetRoomId);
        if (manager == nullptr) {
            attempt.status = CommandStatus::Succeeded;
            return attempt;
        }
        const protocol::MonoUs now = clock_ ? clock_() : transport::steadyNowMonoUs();
        bool started = false;
        (void)manager->beginTeardownDeferred(now, &started);
        // 踢人队列与收尾推进都留在本层：tick 一次完成释放、镜像复位与清零。
        manager->onTick(now);
        attempt.status = manager->teardownState() == RoomTeardownState::Complete
            ? CommandStatus::Succeeded
            : CommandStatus::RejectedTimeout;
        return attempt;
    }
    case JobKind::CreateRoom:
        // 运行期建房不提供入口。
        attempt.status = CommandStatus::RejectedCreateDisabled;
        return attempt;
    }
    attempt.status = CommandStatus::FailedException;
    return attempt;
}

bool ServerRoomCatalog::admit(protocol::RoomId roomId)
{
    return index_.contains(roomId);
}

protocol::RoomId ServerRoomCatalog::allocateAuto()
{
    return index_.contains(defaultRoomId_) ? defaultRoomId_ : 0;
}

std::vector<protocol::RoomId> ServerRoomCatalog::roomIds() const
{
    return index_.roomIds();
}

bool ServerRoomCatalog::exists(protocol::RoomId roomId) const
{
    return index_.contains(roomId);
}

session::ServerRoomCommandOutcome ServerRoomCatalog::enter(protocol::RoomId targetRoomId,
                                                     protocol::Role role,
                                                     protocol::Guid sessionId,
                                                     std::uint64_t connectionId,
                                                     std::uint64_t generation,
                                                     session::ServerRoomCommandCallback onDone)
{
    const protocol::RoomId target = resolveTarget(targetRoomId);
    if (managerFor(target) == nullptr) {
        return session::ServerRoomCommandOutcome{session::ServerRoomCommandOutcomeStatus::NotFound, target};
    }
    return scheduler_.submit(makeSessionJob(JobKind::EnterRoom, JobPriority::High, role,
                                            sessionId, connectionId, generation, 0, target,
                                            std::move(onDone)));
}

session::ServerRoomCommandOutcome ServerRoomCatalog::leave(protocol::RoomId fromRoomId,
                                                     protocol::Role role,
                                                     protocol::Guid sessionId,
                                                     std::uint64_t connectionId,
                                                     std::uint64_t generation,
                                                     session::ServerRoomCommandCallback onDone)
{
    if (managerFor(fromRoomId) == nullptr) {
        return session::ServerRoomCommandOutcome{session::ServerRoomCommandOutcomeStatus::NotFound,
                                           fromRoomId};
    }
    return scheduler_.submit(makeSessionJob(JobKind::LeaveRoom, JobPriority::Normal, role,
                                            sessionId, connectionId, generation, fromRoomId, 0,
                                            std::move(onDone)));
}

session::ServerRoomCommandOutcome ServerRoomCatalog::switchRoom(protocol::RoomId fromRoomId,
                                                          protocol::RoomId targetRoomId,
                                                          protocol::Role role,
                                                          protocol::Guid sessionId,
                                                          std::uint64_t connectionId,
                                                          std::uint64_t generation,
                                                          session::ServerRoomCommandCallback onDone)
{
    const protocol::RoomId target = resolveTarget(targetRoomId);
    if (managerFor(target) == nullptr) {
        return session::ServerRoomCommandOutcome{session::ServerRoomCommandOutcomeStatus::NotFound, target};
    }
    return scheduler_.submit(makeSessionJob(JobKind::SwitchRoom, JobPriority::High, role,
                                            sessionId, connectionId, generation, fromRoomId,
                                            target, std::move(onDone)));
}

session::ServerRoomSwitchOutcome ServerRoomCatalog::switchRoom(
    const session::ServerRoomSwitchRequest& request)
{
    const protocol::RoomId target = resolveTarget(request.targetRoomId);
    if (managerFor(target) == nullptr) {
        return session::ServerRoomSwitchOutcome::TargetNotFound;
    }
    auto job = makeSessionJob(JobKind::SwitchRoom, JobPriority::High, request.role,
                              !protocol::isNullGuid(request.targetSessionId) ? request.targetSessionId
                                                           : request.fromSessionId,
                              request.connectionId, request.generation, request.fromRoomId,
                              target, {});
    job->context.sessionId = request.fromSessionId;
    job->context.targetSessionId = request.targetSessionId;
    const session::ServerRoomCommandOutcome outcome = scheduler_.submit(job);
    if (outcome.status == session::ServerRoomCommandOutcomeStatus::Queued) {
        return session::ServerRoomSwitchOutcome::Queued;
    }
    if (outcome.status == session::ServerRoomCommandOutcomeStatus::RejectedSwitchDisabled) {
        return session::ServerRoomSwitchOutcome::Disabled;
    }
    return session::ServerRoomSwitchOutcome::KeptOldRoom;
}

void ServerRoomCatalog::onServerRoomSessionEvent(
    const session::ServerRoomSessionEvent& event)
{
    RoomSessionEnded ended;
    ended.roomId = event.roomId;
    ended.role = event.role;
    ended.sessionId = event.sessionId;
    ended.generation = event.generation;
    ended.atMonoUs = event.atMonoUs;
    onRoomSessionEnded(ended);
}

void ServerRoomCatalog::onRoomSessionEnded(const RoomSessionEnded& event)
{
    std::lock_guard<std::mutex> lock(roomMutex_);
    if (event.role == protocol::Role::Host) {
        // 主播离开（含解散/被踢）：实例 GUID 记录随绑定失效。
        hostEndpointGuids_.erase(event.roomId);
        // 解散只初始化房间状态，不销毁房间：房号与房间 GUID 保留，
        // 清掉只属于上一任主播的轮次缓存，避免下一任主播继承旧轮次。
        autoStartArmed_.erase(event.roomId);
        pendingSwitch_.erase(event.roomId);
        syncLockPrepare_.erase(event.roomId);
        lastFinishedAdvanced_.erase(event.roomId);
        followInterRoundDeadlineUs_.erase(event.roomId);
        autoPrepareAt_.erase(event.roomId);
        pendingHostAcks_.erase(event.roomId);
    }
    ServerRoomManager* manager = managerFor(event.roomId);
    if (manager == nullptr) {
        droppedSessionEnded_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    // 只路由，不在本对象改房内状态；由管家在 tick 内按序消费。
    manager->onRoomSessionEnded(event);
}

bool ServerRoomCatalog::kick(protocol::RoomId roomId,
                             protocol::Role role,
                             protocol::Guid sessionId)
{
    SessionRef target;
    {
        std::lock_guard<std::mutex> lock(roomMutex_);
        ServerRoomManager* manager = managerFor(roomId);
        if (manager == nullptr) {
            return false;
        }
        if (!manager->sessionRef(role, sessionId, &target)) {
            target.roomId = roomId;
            target.role = role;
            target.sessionId = sessionId;
            target.authenticated = true;
        }
        const protocol::MonoUs now = clock_ ? clock_() : transport::steadyNowMonoUs();
        manager->requestKick(target, now);
    }
    if (transport_ != nullptr) {
        // 关连接失败：留日志并重试一次；仍失败只记结果，不重复关闭。
        if (!transport_->closeSession(roomId, role, sessionId, TeardownReason::Kicked, true)) {
            diagnose("close-session room=" + std::to_string(roomId) +
                     " role=" + std::to_string(static_cast<int>(role)) +
                     " sid=" + protocol::guidToHex(sessionId) +
                     " retry=1");
            if (!transport_->closeSession(roomId, role, sessionId,
                                          TeardownReason::Kicked, true)) {
                diagnose("close-session room=" + std::to_string(roomId) +
                         " role=" + std::to_string(static_cast<int>(role)) +
                         " sid=" + protocol::guidToHex(sessionId) +
                         " retry=1 result=failed");
            }
        }
    }
    return true;
}

bool ServerRoomCatalog::isLeader(protocol::RoomId roomId) const
{
    std::lock_guard<std::mutex> lock(roomMutex_);
    ServerRoomManager* manager = managerFor(roomId);
    const RoomRuntime* runtime = manager == nullptr ? nullptr : manager->runtime();
    return runtime != nullptr && runtime->actor->isLeader();
}

protocol::Epoch ServerRoomCatalog::epoch(protocol::RoomId roomId) const
{
    std::lock_guard<std::mutex> lock(roomMutex_);
    ServerRoomManager* manager = managerFor(roomId);
    const RoomRuntime* runtime = manager == nullptr ? nullptr : manager->runtime();
    return runtime == nullptr ? 0 : runtime->actor->epoch();
}

protocol::RoomSnapshot ServerRoomCatalog::snapshot(protocol::RoomId roomId) const
{
    std::lock_guard<std::mutex> lock(roomMutex_);
    const protocol::MonoUs now = clock_ ? clock_() : transport::steadyNowMonoUs();
    ServerRoomManager* manager = managerFor(roomId);
    const RoomRuntime* runtime = manager == nullptr ? nullptr : manager->runtime();
    protocol::RoomSnapshot snapshot;
    snapshot.serverMonoUs = now;
    if (runtime == nullptr) {
        return snapshot;
    }
    const RoomState& state = runtime->actor->state();
    snapshot.epoch = state.epoch;
    snapshot.playbackId = state.playbackId;
    snapshot.phase = state.phase;
    snapshot.controlRev = state.controlRev;
    snapshot.materialId = state.materialId;
    snapshot.materialHash = state.materialHash;
    snapshot.playlistRevision = state.playlistRevision;
    snapshot.positionUs = mirrorPositionAt(*runtime, now);
    snapshot.playing = runtime->mirror.valid ? runtime->mirror.playing : state.playing;
    snapshot.muted = state.muted;
    snapshot.volume = state.volume;
    // v5.6：显式成员列表（会话 id + 槽位 + 角色 + 就绪/停止），无位掩码。
    snapshot.members.clear();
    for (const auto& entry : runtime->memberSlots) {
        protocol::RoomMemberInfo member;
        member.sessionId = entry.first;
        member.slot = entry.second.first;
        member.role = entry.second.second;
        member.ready = std::find(state.readySessions.begin(), state.readySessions.end(),
                                 entry.first) != state.readySessions.end();
        member.stopped = std::find(state.stoppedSessions.begin(), state.stoppedSessions.end(),
                                   entry.first) != state.stoppedSessions.end();
        snapshot.members.push_back(member);
    }
    snapshot.playlistIndex = state.playlistIndex;
    snapshot.playlistLoop = state.loopMode;
    snapshot.autoPlay = runtime->autoPlay;
    snapshot.nextKeyframeUs = runtime->mirror.valid ? runtime->mirror.nextKeyframeUs : 0;
    return snapshot;
}

bool ServerRoomCatalog::addReplica(protocol::RoomId roomId, protocol::Guid sessionId)
{
    std::lock_guard<std::mutex> lock(roomMutex_);
    ServerRoomManager* manager = managerFor(roomId);
    RoomRuntime* runtime = manager == nullptr ? nullptr : manager->runtime();
    if (runtime == nullptr || !runtime->actor->isLeader()) {
        return false;
    }
    const RoomStatus status = runtime->actor->addReplica(sessionId);
    if (!status.ok()) {
        return false;
    }
    runtime->memberSlots.try_emplace(
        sessionId, std::make_pair(protocol::kUnassignedSlot, protocol::Role::Replica));
    return true;
}

bool ServerRoomCatalog::removeReplica(protocol::RoomId roomId, protocol::Guid sessionId)
{
    std::lock_guard<std::mutex> lock(roomMutex_);
    ServerRoomManager* manager = managerFor(roomId);
    RoomRuntime* runtime = manager == nullptr ? nullptr : manager->runtime();
    if (runtime == nullptr || !runtime->actor->isLeader()) {
        return false;
    }
    const RoomStatus status = runtime->actor->removeReplica(sessionId);
    if (!status.ok()) {
        return false;
    }
    runtime->memberSlots.erase(sessionId);
    return true;
}

bool ServerRoomCatalog::isFollowAutoPlay(protocol::RoomId roomId) const
{
    ServerRoomManager* manager = managerFor(roomId);
    if (manager == nullptr) {
        return false;
    }
    const auto& copy = manager->hostStateCopy();
    return copy.valid && copy.autoPlay;
}

bool ServerRoomCatalog::isRoomOpen(protocol::RoomId roomId) const
{
    std::lock_guard<std::mutex> lock(roomMutex_);
    ServerRoomManager* manager = managerFor(roomId);
    if (manager == nullptr) {
        return false;
    }
    // 房间开放一律以主播在房为准（Follow 与 Sync-Lock 同规则）：
    // 没有主播时放分播进来只会留下占房会话，主播真正入房前就把房间塞满。
    return manager->hasHost();
}

protocol::JoinResultCode ServerRoomCatalog::replicaJoinCheck(protocol::RoomId roomId) const
{
    std::lock_guard<std::mutex> lock(roomMutex_);
    if (config_.syncStrictness != 0) {
        return protocol::JoinResultCode::Ok;
    }
    ServerRoomManager* manager = managerFor(roomId);
    if (manager == nullptr) {
        return protocol::JoinResultCode::Ok;
    }
    // 没有主播即房间未开放：Sync-Lock 同样拦截，避免分播抢在主播前入房占位。
    if (!manager->hasHost()) {
        return protocol::JoinResultCode::RoomNotOpened;
    }
    if (config_.syncStrictness != 0) {
        return protocol::JoinResultCode::Ok;
    }
    // 以管家上的 Follow 开关为准，避免依赖状态机镜像的 strictness 字段。
    if (!manager->followMode()) {
        return protocol::JoinResultCode::Ok;
    }
    const RoomRuntime* runtime = manager->runtime();
    if (runtime == nullptr) {
        // R-27：房间从未被使用即无主播，房间未开放；不再以“运行时未建”放行。
        return protocol::JoinResultCode::RoomNotOpened;
    }
    const protocol::MonoUs now = clock_ ? clock_() : transport::steadyNowMonoUs();
    if (!manager->followJoinWindowOpen(now)) {
        // 首窗已关：只有主播播完回执后打开的轮间窗口才放行（R-08/R-36）。
        const auto gap = followInterRoundDeadlineUs_.find(roomId);
        if (gap != followInterRoundDeadlineUs_.end() && now < gap->second) {
            return protocol::JoinResultCode::Ok;
        }
        return protocol::JoinResultCode::JoinWindowClosed;
    }
    return protocol::JoinResultCode::Ok;
}

RoomStatus ServerRoomCatalog::manualStart(protocol::RoomId roomId)
{
    std::lock_guard<std::mutex> lock(roomMutex_);
    ServerRoomManager* manager = managerFor(roomId);
    RoomRuntime* runtime = manager != nullptr ? manager->runtime() : nullptr;
    if (manager == nullptr || runtime == nullptr || runtime->actor == nullptr) {
        return {RoomError::InvalidPhase, "房间不存在"};
    }
    if (config_.syncStrictness != 0) {
        return {RoomError::InvalidPhase, "仅 Follow 支持手动起播"};
    }
    const RoomState& state = runtime->actor->state();
    if (state.phase != protocol::Phase::Preparing &&
        state.phase != protocol::Phase::Scheduled) {
        return {RoomError::InvalidPhase, "当前阶段不可手动起播"};
    }
    // R-51：手动起播重复按幂等。Scheduled 已下发时只判 ack 是否已应答：
    // 未应答 → 重发同一条指令（不新开轮次、不叠加在途、不重置应答时限）；
    // 已应答 → 不再重复下发。仅复用待应答表，不新增状态。
    if (state.phase == protocol::Phase::Scheduled) {
        const auto pending = pendingHostAcks_.find(roomId);
        if (pending == pendingHostAcks_.end()) {
            diagnose("manual-start room=" + std::to_string(roomId) +
                     " result=reuse reason=acked");
            return {};
        }
        if (transport_ != nullptr) {
            (void)transport_->broadcast(roomId, pending->second.message, true);
        }
        diagnose("manual-start room=" + std::to_string(roomId) +
                 " result=resend reason=no-ack");
        return {};
    }
    if (state.materialId.empty()) {
        return {RoomError::InvalidPhase, "没有可起播的素材"};
    }
    for (const SessionRef& session : manager->boundSessionRefs()) {
        if (std::find(state.readySessions.begin(), state.readySessions.end(),
                      session.sessionId) == state.readySessions.end()) {
            return {RoomError::InvalidPhase, "存在未回执的成员"};
        }
    }
    const protocol::MonoUs now = clock_ ? clock_() : transport::steadyNowMonoUs();
    protocol::Scheduled scheduled;
    scheduled.epoch = state.epoch;
    scheduled.playbackId = state.playbackId;
    scheduled.startPositionUs = state.startPositionUs;
    scheduled.startAtHostMonoUs = now + config_.followStartLeadUs;
    const RoomStatus status = manager->scheduled(scheduled);
    if (!status.ok()) {
        return status;
    }
    // R-31：起播即关闭进房通道，避免已起播仍可进人。
    manager->closeFollowJoinWindow();
    // 手动起播可早于首窗/轮间窗口：清除轮间截止点并标记已起播。
    followInterRoundDeadlineUs_.erase(roomId);
    autoStartArmed_.insert(roomId);
    if (transport_ != nullptr) {
        (void)broadcastTracked(roomId, scheduled, true, true);
    }
    manager->armFollowPlayingAck(state.playbackId, state.expectedSessions, now);
    diagnose("manual-start room=" + std::to_string(roomId));
    return {};
}

protocol::RoomId ServerRoomCatalog::findOpenRoomForReplica(protocol::Guid requester,
                                                           protocol::JoinResultCode* reason)
{
    (void)requester;
    std::lock_guard<std::mutex> lock(roomMutex_);
    bool sawHost = false;
    bool sawCapacity = false;
    const protocol::MonoUs now = transport::steadyNowMonoUs();
    for (const protocol::RoomId roomId : configuredRoomIds_) {
        ServerRoomManager* manager = managerFor(roomId);
        if (manager == nullptr) {
            continue;
        }
        const RoomRuntime* runtime = manager->runtime();
        if (!manager->hasHost()) {
            // 所有模式统一：没主播的房间对分播不开放。
            continue;
        }
        sawHost = true;
        if (config_.syncStrictness == 0) {
            if (!manager->followMode() || runtime == nullptr) {
                continue;
            }
            // 首窗内直接可进；首窗关闭后仅轮间窗口（主播已 EOF）放行。
            if (!manager->followJoinWindowOpen(now)) {
                if (runtime->actor == nullptr || !runtime->actor->replicaJoinAllowedInGap()) {
                    continue;
                }
            }
        }
        if (manager->memberCount() >= manager->maxMembers()) {
            sawCapacity = true;
            continue;
        }
        if (reason != nullptr) {
            *reason = protocol::JoinResultCode::Ok;
        }
        return roomId;
    }
    if (reason != nullptr) {
        if (config_.syncStrictness != 0 || !sawHost) {
            *reason = protocol::JoinResultCode::RoomNotOpened;
        } else if (sawCapacity) {
            *reason = protocol::JoinResultCode::SessionFull;
        } else {
            *reason = protocol::JoinResultCode::JoinWindowClosed;
        }
    }
    return 0;
}

RoomStatus ServerRoomCatalog::selectMaterial(protocol::RoomId roomId,
                                            const protocol::Prepare& request)
{
    if (!started_.load(std::memory_order_acquire)) {
        return {RoomError::StorageUnavailable, "房间目录未启动"};
    }
    std::lock_guard<std::mutex> lock(roomMutex_);
    return selectMaterialLocked(roomId, request);
}

RoomStatus ServerRoomCatalog::selectMaterialLocked(protocol::RoomId roomId,
                                                   const protocol::Prepare& request)
{
    ServerRoomManager* manager = managerFor(roomId);
    RoomRuntime* runtime = manager == nullptr ? nullptr : manager->runtime();
    if (runtime == nullptr) {
        return {RoomError::SessionInvalid, "房间运行时不可用"};
    }
    // R-50：判据放大到全服——不看属于哪间房，服务端任一成员在播（含暂停）即禁止换素材；
    // 目录层汇总所有管家得出，不由单房自判。
    if (anySessionPlayingLocked()) {
        return {RoomError::InvalidPhase, "全服有成员在播放素材，禁止切换"};
    }
    // Follow 与 Sync-Lock 共用同一套轮次编排；模式由部署配置决定并下发给客户端。
    protocol::Prepare prepare = request;
    prepare.syncStrictness = config_.syncStrictness;
    const RoomState& state = runtime->actor->state();
    if (prepare.playbackId <= state.playbackId) {
        prepare.playbackId = state.playbackId + 1;
    }

    if (state.phase != protocol::Phase::Idle) {
        if (config_.syncStrictness == 0) {
            // R-31：起播收口与切素材共用 roomMutex_，起播拍内切素材进不来；
            // 起播前属未起播（重下发、原排定作废），起播后属播放中（拒绝）。
            if (state.phase == protocol::Phase::Preparing ||
                state.phase == protocol::Phase::Scheduled) {
                return beginRound(roomId, prepare);
            }
            // R-23：轮间窗口（主播已 EOF 的 Stopping）允许切素材，并重开满 10s 窗口。
            // R-41：自动播放模式没有轮间窗口，不重开。
            if (state.phase == protocol::Phase::Stopping && runtime->actor != nullptr &&
                runtime->actor->replicaJoinAllowedInGap() &&
                !isFollowAutoPlay(roomId)) {
                const protocol::MonoUs now = clock_ ? clock_() : transport::steadyNowMonoUs();
                followInterRoundDeadlineUs_[roomId] =
                    now + config_.followInterRoundWindowUs;
                return beginRound(roomId, prepare);
            }
            // 已起播（播放/暂停）：拒绝手动切素材。
            return {RoomError::InvalidPhase, "播放中不接受切素材"};
        }
        // Sync-Lock：作废旧轮次 → 全体统一停播 → 延时重新 Prepare。
        const protocol::MonoUs now = clock_ ? clock_() : transport::steadyNowMonoUs();
        protocol::ControlEvent stop;
        stop.epoch = state.epoch;
        stop.playbackId = state.playbackId;
        stop.controlRev = nextControlRev(roomId, state.controlRev);
        stop.operationId = stop.controlRev;
        stop.hostSeq = stop.controlRev;
        stop.command = protocol::CommandType::Stop;
        stop.serverMonoUs = now;
        std::size_t delivered = 0;
        if (transport_ != nullptr) {
            delivered = broadcastTracked(roomId, stop, true, false);
        }
        PendingSwitch pending;
        pending.prepare = prepare;
        pending.fireAtUs = now + config_.switchStopLeadUs;
        pendingSwitch_[roomId] = std::move(pending);
        diagnose("switch room=" + std::to_string(roomId) +
                 " from=" + std::to_string(state.playbackId) +
                 " to=" + std::to_string(prepare.playbackId) +
                 " reason=manual phase=" + std::to_string(static_cast<int>(state.phase)) +
                 " stopDelivered=" + std::to_string(delivered));
        return {};
    }
    return beginRound(roomId, prepare);
}

void ServerRoomCatalog::switchAdjacentLocked(protocol::RoomId roomId,
                                             protocol::CommandType command)
{
    ServerRoomManager* manager = managerFor(roomId);
    RoomRuntime* runtime = manager == nullptr ? nullptr : manager->runtime();
    if (runtime == nullptr || playlistSource_ == nullptr) {
        return;
    }
    const std::vector<PlaylistEntry> items = playlistSource_();
    if (items.empty()) {
        diagnose("switch-skip room=" + std::to_string(roomId) + " reason=empty-playlist");
        return;
    }
    const RoomState& state = runtime->actor->state();
    if (state.phase == protocol::Phase::Idle || state.playbackId == 0) {
        diagnose("switch-skip room=" + std::to_string(roomId) + " reason=no-round");
        return;
    }
    const std::int64_t count = static_cast<std::int64_t>(items.size());
    std::int64_t target = static_cast<std::int64_t>(state.playlistIndex) +
        (command == protocol::CommandType::Next ? 1 : -1);
    if (target < 0 || target >= count) {
        // 顺序模式到头/尾即停；列表/单曲模式回绕，与播完续播的规则一致。
        if (state.loopMode == 0) {
            diagnose("switch-end room=" + std::to_string(roomId) +
                     " direction=" +
                     (command == protocol::CommandType::Next ? "next" : "previous"));
            return;
        }
        target = (target + count) % count;
    }

    protocol::Prepare prepare;
    prepare.epoch = state.epoch;
    prepare.playbackId = state.playbackId + 1;
    prepare.materialId = items[static_cast<std::size_t>(target)].materialId;
    prepare.materialHash = items[static_cast<std::size_t>(target)].materialHash;
    prepare.playlistRevision = items[static_cast<std::size_t>(target)].revision != 0
        ? items[static_cast<std::size_t>(target)].revision
        : state.playlistRevision;
    prepare.playlistIndex = static_cast<std::uint32_t>(target);
    prepare.startPositionUs = 0;
    prepare.syncStrictness = config_.syncStrictness;

    diagnose("switch room=" + std::to_string(roomId) +
             " from=" + std::to_string(state.playbackId) +
             " to=" + std::to_string(prepare.playbackId) +
             " index=" + std::to_string(target) +
             " reason=manual direction=" +
             (command == protocol::CommandType::Next ? "next" : "previous"));
    (void)selectMaterialLocked(roomId, prepare);
}

RoomStatus ServerRoomCatalog::beginRound(protocol::RoomId roomId,
                                         const protocol::Prepare& prepare)
{
    ServerRoomManager* manager = managerFor(roomId);
    if (manager == nullptr) {
        return {RoomError::SessionInvalid, "房间不可用"};
    }
    const RoomStatus status = manager->prepare(prepare);
    if (!status.ok()) {
        diagnose("prepare-fail room=" + std::to_string(roomId) +
                 " code=" + std::to_string(static_cast<int>(status.code)) +
                 " detail=" + status.detail);
        return status;
    }
    autoStartArmed_.erase(roomId);
    std::size_t delivered = 0;
    if (config_.syncStrictness == 0 && sessionSender_ != nullptr) {
        // R-26/D1：Follow 按人逐个下发，会话层据此登记每人的加载重问计数。
        const protocol::MonoUs now = clock_ ? clock_() : transport::steadyNowMonoUs();
        // 指令标记：每条下发分配唯一 commandId，主播 HostAck 必须原样回带（1 对 1）。
        protocol::Prepare outbound = prepare;
        outbound.commandId = ++hostCommandSeq_;
        // v5.8：广播指令收方填 roomGuid，发送方为管家 sessionId。
        outbound.senderGuid = manager->managerGuid();
        outbound.receiverGuid = roomGuidLocked(roomId);
        outbound.sentMonoUs = now;
        manager->setCurrentFollowPrepare(outbound);
        // 主播同样收到该 Prepare（经 sessionSender_），先登记通用应答；
        // 已有一条在途时按断线处理，不再下发本条。
        if (armHostAck(roomId, outbound, false)) {
            // 动态轮间：记录本轮 Prepare 发给主播的时刻，Ready 时以它计算加载耗时。
            manager->noteFollowPrepareSent(now);
            for (const SessionRef& session : manager->boundSessionRefs()) {
                if (sessionSender_(roomId, session.role, session.sessionId, outbound)) {
                    ++delivered;
                }
            }
            manager->armFollowLoadForAwaiting(now);
        }
    } else {
        // Prepare 必须同时下发给主播与分播。
        delivered = broadcastTracked(roomId, prepare, true, false);
    }
    if (config_.syncStrictness == 0) {
        // Follow 当前素材 Prepare：由管家保存并在成员绑定时下发。
        manager->setCurrentFollowPrepare(prepare);
    } else {
        // Sync-Lock：保存当前轮 Prepare，分播中途入房时据此补发并追帧。
        syncLockPrepare_[roomId] = prepare;
    }
    diagnose("prepare room=" + std::to_string(roomId) +
             " strictness=" + std::to_string(static_cast<int>(prepare.syncStrictness)) +
             " playbackId=" + std::to_string(prepare.playbackId) +
             " index=" + std::to_string(prepare.playlistIndex) +
             " delivered=" + std::to_string(delivered) +
             " hash=" + prepare.materialHash);
    return status;
}

void ServerRoomCatalog::applyPendingSwitch(protocol::RoomId roomId,
                                           protocol::MonoUs nowMonoUs)
{
    auto it = pendingSwitch_.find(roomId);
    if (it == pendingSwitch_.end()) {
        return;
    }
    if (nowMonoUs < it->second.fireAtUs) {
        return;
    }
    // EOS/切首后房间要先完成收尾进入 Idle 才能 Prepare；这里保留待切项按拍重试，
    // 避免到点时房间仍在收尾被拒后把下一首丢掉。
    ServerRoomManager* manager = managerFor(roomId);
    if (manager == nullptr || manager->runtime() == nullptr) {
        pendingSwitch_.erase(it);
        return;
    }
    // 房间已解散（主播离开、分播清空）：待切项作废，不再为空房准备下一轮。
    if (!manager->hasHost()) {
        pendingSwitch_.erase(it);
        return;
    }
    // Sync-Lock：服务端下发 Stop 后要把旧轮次收尾到 Idle，否则待切项永远等不到。
    // 主播回执正常时立即收尾；回执 600ms 内没到（广播未达/客户端不回执）也强制收尾，
    // 不能让一次停播回执缺失把整轮的自动切换卡死。
    if (config_.syncStrictness != 0 && manager->runtime()->actor != nullptr) {
        const protocol::Phase currentPhase = manager->state().phase;
        const bool ackSettled = pendingHostAcks_.count(roomId) == 0;
        constexpr protocol::MonoUs kStopAckGraceUs = 600 * 1000;
        const bool ackExpired = nowMonoUs > it->second.fireAtUs + kStopAckGraceUs;
        if ((currentPhase == protocol::Phase::Paused ||
             currentPhase == protocol::Phase::Playing) &&
            (ackSettled || ackExpired)) {
            if (ackExpired && !ackSettled) {
                diagnose("pending-switch-stop-ack-timeout room=" + std::to_string(roomId));
                pendingHostAcks_.erase(roomId);
            }
            const RoomStatus stopStatus =
                manager->runtime()->actor->finishServerStop(nowMonoUs);
            if (!stopStatus.ok()) {
                diagnose("pending-switch-stop-reject room=" + std::to_string(roomId) +
                         " code=" + std::to_string(static_cast<int>(stopStatus.code)) +
                         " detail=" + stopStatus.detail);
            }
        }
    }
    // D2/R-26：Follow 下主播已 EOF 的轮间 Stopping 即可下发下一项，不等停播回执收齐；
    // Sync-Lock 仍等收尾回到 Idle。
    const protocol::Phase phase = manager->state().phase;
    const bool followGapReady =
        config_.syncStrictness == 0 && phase == protocol::Phase::Stopping &&
        manager->runtime() != nullptr && manager->runtime()->actor != nullptr &&
        manager->runtime()->actor->replicaJoinAllowedInGap();
    if (phase != protocol::Phase::Idle && !followGapReady) {
        constexpr protocol::MonoUs kPendingSwitchMaxWaitUs = 30 * 1000 * 1000;
        if (nowMonoUs - it->second.fireAtUs > kPendingSwitchMaxWaitUs) {
            pendingSwitch_.erase(it);
        }
        return;
    }
    const protocol::Prepare prepare = it->second.prepare;
    pendingSwitch_.erase(it);
    (void)beginRound(roomId, prepare);
}

protocol::ControlRev ServerRoomCatalog::nextControlRev(protocol::RoomId roomId,
                                                       protocol::ControlRev stateRev)
{
    protocol::ControlRev& last = lastControlRev_[roomId];
    const protocol::ControlRev base = last > stateRev ? last : stateRev;
    last = static_cast<protocol::ControlRev>(base + 1);
    return last;
}

void ServerRoomCatalog::diagnose(const std::string& line) const
{
    if (diagnosticSink_) {
        diagnosticSink_(line);
    }
}

const protocol::Guid& ServerRoomCatalog::roomGuidLocked(protocol::RoomId roomId) const
{
    static const protocol::Guid kNull{};
    const auto it = roomGuids_.find(roomId);
    return it == roomGuids_.end() ? kNull : it->second;
}

std::size_t ServerRoomCatalog::broadcastTracked(protocol::RoomId roomId,
                                                const protocol::Message& message,
                                                bool includeHost,
                                                bool startGate)
{
    // 管家与主播一对一：上一条未确认时不得再发新指令，按断线处理。
    if (includeHost && pendingHostAcks_.count(roomId) != 0) {
        failInflightHost(roomId);
        return 0;
    }
    // 指令标记：管家→主播的每条指令分配唯一 commandId，主播 HostAck 必须原样回带。
    protocol::Message outbound = message;
    if (includeHost) {
        ServerRoomManager* manager = managerFor(roomId);
        const protocol::MonoUs now = clock_ ? clock_() : transport::steadyNowMonoUs();
        outbound = withCommandId(std::move(outbound), ++hostCommandSeq_);
        // v5.8：广播指令收方填 roomGuid，发送方为管家 sessionId。
        outbound = withEnvelope(std::move(outbound),
                                manager != nullptr ? manager->managerGuid()
                                                   : protocol::kNullGuid,
                                roomGuidLocked(roomId),
                                now);
    }
    std::size_t delivered = 0;
    if (transport_ != nullptr) {
        delivered = transport_->broadcast(roomId, outbound, includeHost);
    }
    if (includeHost) {
        (void)armHostAck(roomId, outbound, startGate);
    }
    return delivered;
}

void ServerRoomCatalog::failInflightHost(protocol::RoomId roomId)
{
    diagnose("host-ack room=" + std::to_string(roomId) +
             " result=in-flight-new-command action=disconnect");
    protocol::Guid hostSession = protocol::kNullGuid;
    if (ServerRoomManager* manager = managerFor(roomId)) {
        for (const SessionRef& session : manager->boundSessionRefs()) {
            if (session.role == protocol::Role::Host) {
                hostSession = session.sessionId;
                break;
            }
        }
    }
    if (transport_ != nullptr && hostSession != protocol::kNullGuid) {
        const auto closeOnce = [&]() {
            return transport_->closeSession(roomId, protocol::Role::Host, hostSession,
                                            TeardownReason::ProtocolError, false);
        };
        if (!closeOnce()) {
            diagnose("close-session room=" + std::to_string(roomId) +
                     " role=host sid=" + protocol::guidToHex(hostSession) +
                     " retry=1");
            if (!closeOnce()) {
                diagnose("close-session room=" + std::to_string(roomId) +
                         " role=host sid=" +
                         protocol::guidToHex(hostSession) +
                         " retry=1 result=failed");
            }
        }
    }
    pendingHostAcks_.erase(roomId);
}

bool ServerRoomCatalog::armHostAck(protocol::RoomId roomId,
                                   const protocol::Message& message,
                                   bool startGate)
{
    if (config_.hostAckTimeoutUs == 0) {
        return true;
    }
    if (pendingHostAcks_.count(roomId) != 0) {
        // 单条在途：不覆盖、不分槽，直接按断线处理。
        failInflightHost(roomId);
        return false;
    }
    const RoundFields round = roundOf(message);
    const protocol::MonoUs now = clock_ ? clock_() : transport::steadyNowMonoUs();
    PendingHostAck pending;
    pending.message = message;
    pending.epoch = round.epoch;
    pending.playbackId = round.playbackId;
    pending.commandId = commandIdOf(message);
    pending.senderGuid = senderGuidOf(message);
    pending.deadlineUs = now + config_.hostAckTimeoutUs;
    pending.startGate = startGate;
    pendingHostAcks_[roomId] = std::move(pending);
    return true;
}

void ServerRoomCatalog::pollHostAcks(protocol::MonoUs nowMonoUs)
{
    for (auto it = pendingHostAcks_.begin(); it != pendingHostAcks_.end();) {
        const protocol::RoomId roomId = it->first;
        ServerRoomManager* manager = managerFor(roomId);
        // R-42：没有主播的房间不会开放，无主播是异常态而非等待态。
        // 一旦发现房内没有主播，立即判失败短路退出，不等满超时。
        if (manager == nullptr || !manager->hasHost()) {
            const protocol::MessageType type = roomMessageTypeOf(it->second.message);
            diagnose("host-ack room=" + std::to_string(roomId) +
                     " type=" + std::to_string(static_cast<int>(type)) +
                     " result=no-host action=fail-fast");
            // R-42：无主播即异常态；房间已随主播离开解散，这里不再退回等待。
            hostEndpointGuids_.erase(roomId);
            it = pendingHostAcks_.erase(it);
            continue;
        }
        if (nowMonoUs < it->second.deadlineUs) {
            ++it;
            continue;
        }
        const protocol::MessageType type = roomMessageTypeOf(it->second.message);
        if (!it->second.retried) {
            // 通用规则：应答没到先原样重发一次。
            it->second.retried = true;
            it->second.deadlineUs = nowMonoUs + config_.hostAckTimeoutUs;
            if (transport_ != nullptr) {
                (void)transport_->broadcast(roomId, it->second.message, true);
            }
            diagnose("host-ack room=" + std::to_string(roomId) +
                     " type=" + std::to_string(static_cast<int>(type)) +
                     " retry=1");
            ++it;
            continue;
        }
        const bool startGate = it->second.startGate;
        diagnose("host-ack room=" + std::to_string(roomId) +
                 " type=" + std::to_string(static_cast<int>(type)) +
                 " retry=1 result=failed");
        if (startGate) {
            // R-37：起播指令重发一次仍无主播应答，只有一种解释——主播断线。
            // 立即判离线、房内除名并解散回空置，不再退回待起播等人。
            SessionRef host;
            bool found = false;
            for (const SessionRef& ref : manager->boundSessionRefs()) {
                if (ref.role == protocol::Role::Host) {
                    host = ref;
                    found = true;
                    break;
                }
            }
            if (found) {
                (void)manager->releaseSession(host, TeardownReason::Kicked);
                pendingHostDeport_.emplace_back(roomId, host.sessionId);
                diagnose("host-ack room=" + std::to_string(roomId) +
                         " type=" + std::to_string(static_cast<int>(type)) +
                         " result=host-lost action=room-dissolve");
            }
        }
        it = pendingHostAcks_.erase(it);
    }
}

protocol::JoinResultCode ServerRoomCatalog::switchRoomCheck(protocol::RoomId roomId,
                                                            protocol::Role role,
                                                            protocol::Guid sessionId) const
{
    (void)sessionId;
    std::lock_guard<std::mutex> lock(roomMutex_);
    ServerRoomManager* manager = managerFor(roomId);
    if (manager == nullptr) {
        return protocol::JoinResultCode::RoomUnavailable;
    }
    // R-28：房内判定只读管家持有的主播状态副本；副本未建立时回退状态机。
    const protocol::Phase phase = manager->hostStateCopy().valid
        ? manager->hostStateCopy().phase
        : manager->state().phase;
    // 播放中切房一律禁止（两种模式、两种角色）。
    if (phase == protocol::Phase::Scheduled || phase == protocol::Phase::Playing ||
        phase == protocol::Phase::Paused) {
        diagnose("switch-reject room=" + std::to_string(roomId) +
                 " role=" + std::to_string(static_cast<int>(role)) +
                 " phase=" + std::to_string(static_cast<int>(phase)) +
                 " reason=playing");
        return protocol::JoinResultCode::JoinRoundActive;
    }
    // Follow：主播不允许切房；分播只允许 Idle 或轮间窗口。
    if (config_.syncStrictness == 0) {
        if (role == protocol::Role::Host) {
            diagnose("switch-reject room=" + std::to_string(roomId) +
                     " role=host reason=follow-host-no-switch");
            return protocol::JoinResultCode::Rejected;
        }
        if (phase == protocol::Phase::Preparing) {
            diagnose("switch-reject room=" + std::to_string(roomId) +
                     " phase=preparing reason=follow-not-after-stop");
            return protocol::JoinResultCode::JoinRoundActive;
        }
        if (phase == protocol::Phase::Stopping &&
            (manager->runtime() == nullptr || manager->runtime()->actor == nullptr ||
             !manager->runtime()->actor->replicaJoinAllowedInGap())) {
            diagnose("switch-reject room=" + std::to_string(roomId) +
                     " phase=stopping reason=follow-not-inter-round");
            return protocol::JoinResultCode::JoinRoundActive;
        }
    }
    return protocol::JoinResultCode::Ok;
}

protocol::JoinResultCode ServerRoomCatalog::switchTargetCheck(protocol::RoomId targetRoomId,
                                                              protocol::Role role,
                                                              protocol::Guid sessionId) const
{
    (void)sessionId;
    std::lock_guard<std::mutex> lock(roomMutex_);
    ServerRoomManager* manager = managerFor(targetRoomId);
    if (manager == nullptr) {
        diagnose("switch-target-reject room=" + std::to_string(targetRoomId) +
                 " reason=not-found");
        return protocol::JoinResultCode::RoomNotFound;
    }
    // R-27 核心规则：切房目标房未开放一律拒绝，独立于阶段/窗口判断；
    // 与进房口各自检查，不能只在进房口拦。
    if (config_.syncStrictness == 0 && !manager->hasHost()) {
        diagnose("switch-target-reject room=" + std::to_string(targetRoomId) +
                 " reason=room-not-opened");
        return protocol::JoinResultCode::RoomNotOpened;
    }
    const protocol::Phase phase = manager->state().phase;
    // 播放中切房一律禁止；目标房必须先处于可接新轮阶段。
    if (phase == protocol::Phase::Scheduled || phase == protocol::Phase::Playing ||
        phase == protocol::Phase::Paused) {
        diagnose("switch-target-reject room=" + std::to_string(targetRoomId) +
                 " phase=" + std::to_string(static_cast<int>(phase)) +
                 " reason=playing");
        return protocol::JoinResultCode::JoinRoundActive;
    }
    if (config_.syncStrictness == 0) {
        // Follow：主播不可切房；分播只能进 Idle 或轮间窗口，且目标房必须有主播。
        if (role == protocol::Role::Host) {
            diagnose("switch-target-reject room=" + std::to_string(targetRoomId) +
                     " role=host reason=follow-host-no-switch");
            return protocol::JoinResultCode::Rejected;
        }
        const bool interRound = phase == protocol::Phase::Stopping &&
            manager->runtime() != nullptr && manager->runtime()->actor != nullptr &&
            manager->runtime()->actor->replicaJoinAllowedInGap();
        if (phase != protocol::Phase::Idle && !interRound) {
            diagnose("switch-target-reject room=" + std::to_string(targetRoomId) +
                     " phase=" + std::to_string(static_cast<int>(phase)) +
                     " reason=not-idle-or-inter-round");
            return protocol::JoinResultCode::JoinWindowClosed;
        }
    }
    if (manager->memberCount() >= manager->maxMembers()) {
        diagnose("switch-target-reject room=" + std::to_string(targetRoomId) +
                 " reason=capacity");
        return protocol::JoinResultCode::SessionFull;
    }
    return protocol::JoinResultCode::Ok;
}

bool ServerRoomCatalog::anyRoomInPlayback() const
{
    std::lock_guard<std::mutex> lock(roomMutex_);
    for (const protocol::RoomId roomId : index_.roomIds()) {
        ServerRoomManager* manager = managerFor(roomId);
        if (manager == nullptr) {
            continue;
        }
        const protocol::Phase phase = manager->state().phase;
        if (phase == protocol::Phase::Playing || phase == protocol::Phase::Paused) {
            return true;
        }
    }
    return false;
}

bool ServerRoomCatalog::anySessionPlayingLocked() const
{
    for (const protocol::RoomId roomId : index_.roomIds()) {
        ServerRoomManager* manager = managerFor(roomId);
        if (manager != nullptr && manager->anyMemberPlaying()) {
            return true;
        }
    }
    return false;
}

bool ServerRoomCatalog::canRefreshRooms(std::string& reason) const
{
    std::lock_guard<std::mutex> lock(roomMutex_);
    for (const protocol::RoomId roomId : index_.roomIds()) {
        ServerRoomManager* manager = managerFor(roomId);
        if (manager == nullptr || !manager->hasHost()) {
            // 房间级判据：房间未开放则没有可刷新的房内内容。
            continue;
        }
        // 房内级判据：目录层手里本就有管家对象，遍历读取「当前播放素材」属性值汇总，
        // 不向会话层或主播发消息，也不读管家内部字段。
        std::uint32_t playlistIndex = 0;
        if (manager->hasPlayingMaterial(&playlistIndex)) {
            reason = "播放中/暂停中均禁止刷新播放列表";
            diagnose("refresh-reject room=" + std::to_string(roomId) +
                     " playing=1 index=" + std::to_string(playlistIndex));
            return false;
        }
    }
    return true;
}

std::size_t ServerRoomCatalog::reloadRooms()
{
    if (playlistSource_ == nullptr) {
        return 0;
    }
    // 刷新只作用于播放列表：取一次新列表；空列表不重载、不动指针。
    const std::vector<PlaylistEntry> items = playlistSource_();
    if (items.empty()) {
        diagnose("refresh-reload result=skip reason=empty-playlist");
        return 0;
    }
    const PlaylistEntry& first = items.front();
    std::size_t reloaded = 0;
    std::lock_guard<std::mutex> lock(roomMutex_);
    for (const protocol::RoomId roomId : index_.roomIds()) {
        ServerRoomManager* manager = managerFor(roomId);
        // 房间级判据：未开放（无主播）的房没有可刷新的房内内容。
        if (manager == nullptr || !manager->hasHost() || manager->runtime() == nullptr) {
            continue;
        }
        // 房内级判据正常已由 canRefreshRooms 汇总拦截；这里再防御一次，在播房不重载。
        if (manager->hasPlayingMaterial(nullptr)) {
            diagnose("refresh-reload room=" + std::to_string(roomId) +
                     " result=skip reason=playing");
            continue;
        }
        // 管家→主播有一对一在途指令时不打断，本轮跳过该房。
        if (pendingHostAcks_.count(roomId) != 0) {
            diagnose("refresh-reload room=" + std::to_string(roomId) +
                     " result=skip reason=host-ack-inflight");
            continue;
        }
        const RoomState& state = manager->state();
        // 指针归零：新列表第一项，索引固定 0，不保留旧序号、无越界分支。
        protocol::Prepare prepare;
        prepare.epoch = state.epoch;
        prepare.playbackId = state.playbackId + 1;
        prepare.materialId = first.materialId;
        prepare.materialHash = first.materialHash;
        prepare.playlistRevision = first.revision != 0 ? first.revision
                                                       : state.playlistRevision;
        prepare.playlistIndex = 0;
        prepare.startPositionUs = 0;
        prepare.syncStrictness = config_.syncStrictness;
        // 只替换播放列表与本轮指针：清掉同房旧的下一项调度与轮间窗口，
        // 避免刷新后指针被旧调度覆盖；成员/镜像等其它房间状态不动。
        pendingSwitch_.erase(roomId);
        followInterRoundDeadlineUs_.erase(roomId);
        const RoomStatus status = beginRound(roomId, prepare);
        if (!status.ok()) {
            diagnose("refresh-reload room=" + std::to_string(roomId) +
                     " index=0 hash=" + prepare.materialHash +
                     " playbackId=" + std::to_string(prepare.playbackId) +
                     " result=fail detail=" + status.detail);
            continue;
        }
        ++reloaded;
        diagnose("refresh-reload room=" + std::to_string(roomId) +
                 " index=0 hash=" + prepare.materialHash +
                 " playbackId=" + std::to_string(prepare.playbackId) +
                 " result=ok");
    }
    return reloaded;
}

void ServerRoomCatalog::onSessionMessage(protocol::RoomId roomId,
                                         protocol::Role role,
                                         protocol::Guid sessionId,
                                         const protocol::Message& message)
{
    // 会话层素材点选：先脱离 roomMutex_ 再交给宿主（宿主会重新进入选材编排）。
    if (const auto* select = std::get_if<protocol::MaterialSelect>(&message)) {
        if (materialSelectHook_ != nullptr) {
            materialSelectHook_(roomId, role, sessionId, select->materialHash,
                                select->playlistIndex);
            return;
        }
    }
    std::lock_guard<std::mutex> lock(roomMutex_);
    ServerRoomManager* manager = managerFor(roomId);
    if (manager == nullptr) {
        return;
    }
    SessionRef session;
    if (!manager->sessionRef(role, sessionId, &session)) {
        diagnose("inbound-drop room=" + std::to_string(roomId) +
                 " role=" + std::to_string(static_cast<int>(role)) +
                 " sid=" + protocol::guidToHex(sessionId) +
                 " reason=no-session");
        return;
    }
    session.authenticated = true;
    // 本阶段只把消息交给本房角色入口；新栈业务执行器尚未接入，不回到旧对象。
    (void)manager->routeValidated(session, message);
}

void ServerRoomCatalog::onSessionBound(protocol::RoomId roomId,
                                       protocol::Role role,
                                       protocol::Guid sessionId,
                                       protocol::Guid endpointGuid)
{
    bool autoPrepare = false;
    // Sync-Lock 中途入房追帧：锁内只准备消息，锁外经会话层下发。
    bool sendLatePrepare = false;
    bool sendLatePlay = false;
    protocol::Prepare latePrepare;
    protocol::ControlEvent latePlay;
    {
        std::lock_guard<std::mutex> lock(roomMutex_);
        ServerRoomManager* manager = managerFor(roomId);
        if (manager == nullptr) {
            return;
        }
        SessionRef session;
        if (!manager->sessionRef(role, sessionId, &session)) {
            session.roomId = roomId;
            session.role = role;
            session.sessionId = sessionId;
            session.authenticated = true;
        }
        session.endpointGuid = endpointGuid;
        if (role == protocol::Role::Host) {
            // v5.9：记录主播实例 GUID，HostAck 核对 senderGuid；主播离开时清除。
            hostEndpointGuids_[roomId] = endpointGuid;
        }
        manager->onBound(session);
        diagnose("bound room=" + std::to_string(roomId) +
                 " role=" + std::to_string(static_cast<int>(role)) +
                 " sid=" + protocol::guidToHex(sessionId) +
                 " ep=" + protocol::guidToHex(endpointGuid).substr(0, 8) +
                 " phase=" + std::to_string(static_cast<int>(manager->state().phase)));
        // 素材准备统一由管家编排：进房下发当前素材、武装回执超时。
        // 会话层只提供列表与刷新；Sync-Lock 不进入这套编排。
        manager->onSessionBound(session);
        // R-08 手动模式：轮间窗口内每进入一个分播，等待再增加 10s（重置为满窗口）。
        // R-41：自动播放没有轮间窗口，不存在这条续期。
        if (role == protocol::Role::Replica && !isFollowAutoPlay(roomId)) {
            const protocol::MonoUs now = clock_ ? clock_() : transport::steadyNowMonoUs();
            const auto gap = followInterRoundDeadlineUs_.find(roomId);
            if (gap != followInterRoundDeadlineUs_.end() && now < gap->second) {
                gap->second = now + config_.followInterRoundWindowUs;
                diagnose("inter-round-extend room=" + std::to_string(roomId) +
                         " sid=" + protocol::guidToHex(sessionId) +
                         " byUs=" +
                         std::to_string(config_.followInterRoundWindowUs));
            }
        }
        // 进房下发首项：只由主播绑定触发，房间须空闲。
        // 延后到素材库同步后再下发，避免主播端还没拿到列表就收到 Prepare。
        autoPrepare = role == protocol::Role::Host && autoPrepareHook_ &&
            manager->runtime() != nullptr &&
            manager->state().phase == protocol::Phase::Idle;
        if (autoPrepare) {
            const protocol::MonoUs now = clock_ ? clock_() : transport::steadyNowMonoUs();
            // Follow 进房即下发，不再等素材库宽限；Sync-Lock 保留原有 2s。
            const protocol::MonoUs delay = config_.syncStrictness == 0
                ? 0
                : config_.autoPrepareDelayUs;
            autoPrepareAt_[roomId] = now + delay;
            diagnose("auto-prepare-scheduled room=" + std::to_string(roomId) +
                     " inUs=" + std::to_string(delay));
        }
        // Sync-Lock 分播任意时刻可进房：补发当前轮 Prepare，播放中再补一条带位置的
        // Play，让新入房分播加载后直接 seek 到当下的同步帧。
        if (role == protocol::Role::Replica && config_.syncStrictness != 0 &&
            sessionSender_ != nullptr) {
            auto prepared = syncLockPrepare_.find(roomId);
            const protocol::Phase phase = manager->state().phase;
            const bool roundLive = phase == protocol::Phase::Preparing ||
                phase == protocol::Phase::Loaded || phase == protocol::Phase::Scheduled ||
                phase == protocol::Phase::Playing || phase == protocol::Phase::Paused;
            if (prepared != syncLockPrepare_.end() && roundLive) {
                const RoomState& state = manager->state();
                latePrepare = prepared->second;
                latePrepare.startPositionUs =
                    phase == protocol::Phase::Playing || phase == protocol::Phase::Paused
                        ? state.positionUs
                        : state.startPositionUs;
                sendLatePrepare = true;
                if (phase == protocol::Phase::Playing) {
                    const protocol::MonoUs now =
                        clock_ ? clock_() : transport::steadyNowMonoUs();
                    latePlay.epoch = state.epoch;
                    latePlay.playbackId = state.playbackId;
                    latePlay.controlRev = state.controlRev;
                    // 与 Stop/Play 广播一致：ControlEvent 必须带非 0 的 operationId/hostSeq，
                    // 否则客户端校验失败会直接断链，迟到入房的分播将永远回不来。
                    latePlay.operationId = state.controlRev;
                    latePlay.hostSeq = state.controlRev;
                    latePlay.command = protocol::CommandType::Play;
                    latePlay.value = state.positionUs;
                    latePlay.serverMonoUs = now;
                    latePlay.startAtServerMonoUs = now;
                    latePlay.senderGuid = manager->managerGuid();
                    latePlay.receiverGuid = roomGuidLocked(roomId);
                    sendLatePlay = true;
                }
                diagnose("late-join room=" + std::to_string(roomId) +
                         " sid=" + protocol::guidToHex(sessionId) +
                         " phase=" + std::to_string(static_cast<int>(phase)) +
                         " posUs=" + std::to_string(latePrepare.startPositionUs) +
                         " rev=" + std::to_string(state.controlRev));
            }
        }
    }
    if (sendLatePrepare) {
        (void)sessionSender_(roomId, protocol::Role::Replica, sessionId, latePrepare);
        if (sendLatePlay) {
            (void)sessionSender_(roomId, protocol::Role::Replica, sessionId, latePlay);
        }
    }
}

void ServerRoomCatalog::onSessionClosed(protocol::RoomId roomId,
                                        protocol::Role role,
                                        protocol::Guid sessionId)
{
    RoomSessionEnded event;
    event.roomId = roomId;
    event.role = role;
    event.sessionId = sessionId;
    event.generation = 0;
    event.atMonoUs = clock_ ? clock_() : transport::steadyNowMonoUs();
    // 会话结束单出口：统一进入管家队列，由 tick 按序释放。
    onRoomSessionEnded(event);
}

void ServerRoomCatalog::onTick(protocol::MonoUs nowMonoUs)
{
    if (!started_.load(std::memory_order_acquire)) {
        return;
    }
    std::vector<protocol::RoomId> autoPrepareDue;
    // R-37：锁外统一关主播连接（含失败重试一次）。
    std::vector<std::pair<protocol::RoomId, protocol::Guid>> hostDeports;
    {
    std::lock_guard<std::mutex> lock(roomMutex_);
    if (!pendingAdjacent_.empty()) {
        std::vector<std::pair<protocol::RoomId, protocol::CommandType>> batch;
        batch.swap(pendingAdjacent_);
        for (const auto& item : batch) {
            switchAdjacentLocked(item.first, item.second);
        }
    }
    if (!pendingFinished_.empty()) {
        std::vector<std::pair<protocol::RoomId, protocol::PlaybackFinished>> batch;
        batch.swap(pendingFinished_);
        for (const auto& item : batch) {
            processPlaybackFinished(item.first, item.second);
        }
    }
    if (!pendingHostAckEvents_.empty()) {
        std::vector<std::pair<protocol::RoomId, protocol::HostAck>> batch;
        batch.swap(pendingHostAckEvents_);
        for (const auto& item : batch) {
            auto pending = pendingHostAcks_.find(item.first);
            if (pending == pendingHostAcks_.end()) {
                continue;
            }
            const protocol::HostAck& ack = item.second;
            const protocol::MessageType type =
                roomMessageTypeOf(pending->second.message);
            // 应答与指令严格一对一：类型、轮次、指令标记、收发方 GUID 全对才认；对不上的不认。
            // v5.9：目录层持有主播绑定的 endpointGuid（onSessionBound 传入），
            // 追加 ack.senderGuid == 绑定 endpointGuid；记录缺失（异常 Resume 无旧绑定）时
            // 只保留原有校验并记诊断，不误伤可用性。
            const auto hostEndpoint = hostEndpointGuids_.find(item.first);
            const bool senderKnown =
                hostEndpoint != hostEndpointGuids_.end() &&
                !protocol::isNullGuid(hostEndpoint->second);
            if (ack.ackFor != static_cast<std::uint8_t>(type) ||
                ack.epoch != pending->second.epoch ||
                ack.playbackId != pending->second.playbackId ||
                ack.commandId != pending->second.commandId ||
                protocol::isNullGuid(ack.senderGuid) ||
                ack.receiverGuid != pending->second.senderGuid ||
                (senderKnown && ack.senderGuid != hostEndpoint->second)) {
                diagnose("host-ack room=" + std::to_string(item.first) +
                         " result=stale for=" + std::to_string(static_cast<int>(ack.ackFor)) +
                         " commandId=" + std::to_string(ack.commandId));
                continue;
            }
            diagnose("host-ack room=" + std::to_string(item.first) +
                     " type=" + std::to_string(static_cast<int>(type)) +
                     " result=confirmed");
            pendingHostAcks_.erase(pending);
        }
    }
    // 进房首项：等素材库同步窗口过去后再下发。
    for (auto it = autoPrepareAt_.begin(); it != autoPrepareAt_.end();) {
        if (nowMonoUs >= it->second) {
            autoPrepareDue.push_back(it->first);
            it = autoPrepareAt_.erase(it);
        } else {
            ++it;
        }
    }
    for (const protocol::RoomId roomId : configuredRoomIds_) {
        ServerRoomManager* manager = managerFor(roomId);
        if (manager == nullptr) {
            continue;
        }
        manager->onTick(nowMonoUs);
        manager->driveMirrorTick(nowMonoUs);
        // 通用规则：管家→主播消息未在窗口内应答，先重发一次；起播仍未确认则退回待起播。
        pollHostAcks(nowMonoUs);
        // Follow 指针前移幂等表随空房清理，避免复位后 playbackId 复用被误判为重复。
        if (config_.syncStrictness == 0 && manager->boundSessionCount() == 0) {
            lastFinishedAdvanced_.erase(roomId);
            followInterRoundDeadlineUs_.erase(roomId);
        }
        if (manager->runtime() == nullptr) {
            continue;
        }
        // 切素材：统一停播广播后等待停播时刻到点，再重新 Prepare。
        applyPendingSwitch(roomId, nowMonoUs);
        const RoomState& state = manager->state();
        if (state.phase == protocol::Phase::Idle) {
            autoStartArmed_.erase(roomId);
            continue;
        }
        // 起播门：Follow 与 Sync-Lock 各自独立，不共用条件。
        const bool synclock = config_.syncStrictness != 0;
        const protocol::Phase gatePhase =
            synclock ? protocol::Phase::Loaded : protocol::Phase::Preparing;
        // R-31：Follow 起播门到点即在同一临界区内收口：
        // 校验回执 → 未回执者当场踢出 → 关闭进房通道 → 起播。
        if (!synclock && state.phase == protocol::Phase::Preparing) {
            // R-42：没有主播的房间不会开放，无主播是异常态而非等待态。
            // 起播逻辑立即判失败短路，不等窗口到点、不等超时。
            if (!manager->hasHost()) {
                followInterRoundDeadlineUs_.erase(roomId);
                autoStartArmed_.erase(roomId);
                pendingHostAcks_.erase(roomId);
                hostEndpointGuids_.erase(roomId);
                diagnose("start-skip room=" + std::to_string(roomId) +
                         " reason=no-host");
                continue;
            }
            bool channelOpen = false;
            if (config_.followJoinWindowUs > 0 &&
                manager->followJoinWindowOpen(nowMonoUs)) {
                channelOpen = true;
            }
            // 动态优先：有测量用 Ready+1s；否则回退固定轮间窗口。
            protocol::MonoUs interRoundWaitUntil =
                manager->followDynamicStartDeadlineUs();
            if (interRoundWaitUntil == 0) {
                const auto gap = followInterRoundDeadlineUs_.find(roomId);
                if (gap != followInterRoundDeadlineUs_.end()) {
                    interRoundWaitUntil = gap->second;
                }
            }
            if (interRoundWaitUntil != 0 && nowMonoUs < interRoundWaitUntil) {
                channelOpen = true;
            }
            if (channelOpen) {
                continue;
            }
            // 主播仍在加载（未 Ready 且加载超时未到）：不判失败、不踢人，继续等待。
            if (manager->followHostLoadPending(nowMonoUs)) {
                continue;
            }
            // R-04/R-25：首窗到点只关闭进房通道；Ready 屏障继续等待，
            // 未回执者由会话层完成重问与超时裁定，不能在这里提前移除。
            const bool hostReady = manager->finalizeFollowStartGate(nowMonoUs);
            if (!hostReady) {
                continue;
            }
        }
        const RoomState& current = manager->state();
        // Follow 仅主播一人：空屏障不再等待，窗口到点即可起播。
        const bool followHostOnly =
            !synclock && current.expectedSessions.empty();
        const bool gateOpen = current.phase == gatePhase &&
            (current.hostReady || followHostOnly) &&
            std::includes(current.readySessions.begin(), current.readySessions.end(),
                          current.expectedSessions.begin(), current.expectedSessions.end());
        if (!gateOpen) {
            continue;
        }
        // Sync-Lock 手动播放：主播关闭自动播放时，起播由主播的 Play 命令发起
        // （Loaded 状态接受 Play），闸门不自动广播 Play；主播快照未建立前按自动处理。
        if (synclock && manager->hostStateCopy().valid &&
            !manager->hostStateCopy().autoPlay) {
            continue;
        }
        // Follow 必须等首窗关闭再起播；Sync-Lock 不受首窗影响。
        if (!synclock && config_.followJoinWindowUs > 0 &&
            manager->followJoinWindowOpen(nowMonoUs)) {
            continue;
        }
        // R-08：轮间窗口同样由起播门覆盖，窗口未关不得起播。
        // 动态优先 + 固定兜底，避免动态值短于配置时被旧固定窗口二次挡住。
        if (!synclock) {
            protocol::MonoUs interRoundWaitUntil =
                manager->followDynamicStartDeadlineUs();
            if (interRoundWaitUntil == 0) {
                const auto gap = followInterRoundDeadlineUs_.find(roomId);
                if (gap != followInterRoundDeadlineUs_.end()) {
                    interRoundWaitUntil = gap->second;
                }
            }
            if (interRoundWaitUntil != 0 && nowMonoUs < interRoundWaitUntil) {
                continue;
            }
        }
        if (!autoStartArmed_.insert(roomId).second) {
            continue;
        }
        protocol::Scheduled scheduled;
        scheduled.epoch = current.epoch;
        scheduled.playbackId = current.playbackId;
        scheduled.startPositionUs = current.startPositionUs;
        scheduled.startAtHostMonoUs = nowMonoUs + config_.followStartLeadUs;
        // Sync-Lock 不使用 Scheduled：跳过状态机校验，起播由下方 Control(Play) 承载。
        // 否则 scheduled() 对 Sync-Lock 恒返回 InvalidPhase，会卡在 start-reject，
        // 分播永远收不到 Play（停在 Ready 定格）。
        if (!synclock && !manager->scheduled(scheduled).ok()) {
            autoStartArmed_.erase(roomId);
            diagnose("start-reject room=" + std::to_string(roomId) +
                     " phase=" + std::to_string(static_cast<int>(current.phase)) +
                     " hostReady=" + std::to_string(current.hostReady) +
                     " ready=" + std::to_string(current.readySessions.size()) +
                     " expected=" + std::to_string(current.expectedSessions.size()));
            continue;
        }
        const RoomState& started = manager->state();
        followInterRoundDeadlineUs_.erase(roomId);
        if (!synclock) {
            diagnose("inter-round-start room=" + std::to_string(roomId) +
                     " dynamic=" +
                     std::to_string(manager->followDynamicStartDeadlineUs() != 0));
        }
        if (!synclock) {
            if (transport_ != nullptr) {
                // 主播与分播按同一时刻起播。
                (void)broadcastTracked(roomId, scheduled, true, true);
            }
            // Follow 开播后播放回执：以主播首条 playing 时间码为基准。
            manager->armFollowPlayingAck(started.playbackId, started.expectedSessions,
                                         nowMonoUs);
        } else {
            // Sync-Lock：统一用 Control(Play) 承载统一起播时刻，客户端据此排程起播。
            protocol::ControlEvent control;
            control.epoch = started.epoch;
            control.playbackId = started.playbackId;
            control.controlRev = nextControlRev(roomId, started.controlRev);
            control.operationId = control.controlRev;
            control.hostSeq = control.controlRev;
            control.command = protocol::CommandType::Play;
            control.value = started.startPositionUs;
            control.serverMonoUs = nowMonoUs;
            control.startAtServerMonoUs = scheduled.startAtHostMonoUs;
            if (transport_ != nullptr) {
                (void)broadcastTracked(roomId, control, true, false);
            }
        }
        diagnose("start room=" + std::to_string(roomId) +
                 " mode=" + (synclock ? "synclock" : "follow") +
                 " playbackId=" + std::to_string(started.playbackId) +
                 " startAt=" + std::to_string(scheduled.startAtHostMonoUs) +
                 " controlRev=" + std::to_string(started.controlRev));
    }
    hostDeports.swap(pendingHostDeport_);
    }
    // R-37：起播指令未应答已判主播断线；关连接在锁外执行，失败留日志并重试一次。
    for (const auto& deport : hostDeports) {
        if (transport_ == nullptr) {
            continue;
        }
        if (!transport_->closeSession(deport.first, protocol::Role::Host, deport.second,
                                      TeardownReason::Kicked, true)) {
            diagnose("host-deport room=" + std::to_string(deport.first) +
                     " sid=" + protocol::guidToHex(deport.second) +
                     " retry=1");
            if (!transport_->closeSession(deport.first, protocol::Role::Host, deport.second,
                                          TeardownReason::Kicked, true)) {
                diagnose("host-deport room=" + std::to_string(deport.first) +
                         " sid=" + protocol::guidToHex(deport.second) +
                         " retry=1 result=failed");
            }
        }
    }
    // R-31：起播门的未回执者已在同一临界区内完成房内除名并移出房间。
    // 除名只删本房 sessionId/成员标记，不关会话、不关连接；会话关闭归会话层。
    // 回调在锁外执行：hook 会再次进入本对象的 selectMaterial。
    for (const protocol::RoomId roomId : autoPrepareDue) {
        diagnose("auto-prepare room=" + std::to_string(roomId) + " reason=host-bound");
        if (autoPrepareHook_) {
            autoPrepareHook_(roomId);
        }
    }
}

void ServerRoomCatalog::onCommitted(protocol::RoomId roomId, const RoomState& state)
{
    (void)roomId;
    (void)state;
    // 本阶段无业务执行器：提交结果只由运行时持有，不由本对象广播。
}

void ServerRoomCatalog::onEvent(protocol::RoomId roomId, const RoomEvent& event)
{
    if (transport_ == nullptr) {
        return;
    }
    if (event.type == RoomEventType::AllReady) {
        protocol::AllReady message;
        message.epoch = event.epoch;
        message.playbackId = event.playbackId;
        message.readySessions = event.sessions;
        (void)transport_->broadcast(roomId, message, false);
    }
    // 停止事件由后续阶段接入；本阶段不构造未定义的下行语义。
}

void ServerRoomCatalog::onControl(protocol::RoomId roomId,
                                  const protocol::ControlEvent& control)
{
    diagnose("control-tx room=" + std::to_string(roomId) +
             " cmd=" + std::to_string(static_cast<int>(control.command)) +
             " rev=" + std::to_string(control.controlRev) +
             " round=" + std::to_string(control.playbackId) +
             " value=" + std::to_string(control.value));
    if (transport_ != nullptr) {
        // v5.8：控制广播同样带指令信封（收方 roomGuid，发送方管家）。
        protocol::ControlEvent outbound = control;
        if (ServerRoomManager* manager = managerFor(roomId)) {
            outbound.senderGuid = manager->managerGuid();
        }
        outbound.receiverGuid = roomGuidLocked(roomId);
        outbound.sentMonoUs = clock_ ? clock_() : transport::steadyNowMonoUs();
        (void)transport_->broadcast(roomId, outbound, false);
    }
}

std::size_t ServerRoomCatalog::publishTimecode(protocol::RoomId roomId,
                                               const protocol::Timecode& timecode)
{
    return transport_ == nullptr ? 0 : transport_->broadcastTimecode(roomId, timecode);
}

std::size_t ServerRoomCatalog::publishControl(protocol::RoomId roomId,
                                              const protocol::ControlEvent& control)
{
    if (transport_ == nullptr) {
        return 0;
    }
    // v5.8：控制广播同样带指令信封（收方 roomGuid，发送方管家）。
    protocol::ControlEvent outbound = control;
    if (ServerRoomManager* manager = managerFor(roomId)) {
        outbound.senderGuid = manager->managerGuid();
    }
    outbound.receiverGuid = roomGuidLocked(roomId);
    outbound.sentMonoUs = clock_ ? clock_() : transport::steadyNowMonoUs();
    return transport_->broadcast(roomId, outbound, false);
}

std::size_t ServerRoomCatalog::roomCount() const
{
    return index_.count();
}

std::size_t ServerRoomCatalog::boundSessionCount(protocol::RoomId roomId) const
{
    std::lock_guard<std::mutex> lock(roomMutex_);
    ServerRoomManager* manager = managerFor(roomId);
    return manager == nullptr ? 0 : manager->boundSessionCount();
}

std::size_t ServerRoomCatalog::pendingKickOutcomes(protocol::RoomId roomId) const
{
    std::lock_guard<std::mutex> lock(roomMutex_);
    ServerRoomManager* manager = managerFor(roomId);
    return manager == nullptr ? 0 : manager->pendingKickOutcomes();
}

void ServerRoomCatalog::postJobFailure(ServerJobFailure failure)
{
    exceptionQueue_.postJobFailure(std::move(failure));
}

std::size_t ServerRoomCatalog::pendingExceptions() const
{
    return exceptionQueue_.pending();
}

JobPriorityStats ServerRoomCatalog::priorityStats() const
{
    return scheduler_.priorityStats();
}

JobAbnormalStats ServerRoomCatalog::abnormalStats() const
{
    return scheduler_.abnormalStats();
}

} // namespace syncplayer::servercatalog
