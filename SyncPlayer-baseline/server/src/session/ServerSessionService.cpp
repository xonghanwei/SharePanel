#include "syncplayer/session/ServerSessionService.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <iostream>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "syncplayer/transport/MonoClock.h"
#include "syncplayer/protocol/RoomSwitchFeature.h"

namespace syncplayer::session {
namespace {

using protocol::Message;

template <typename T, typename = void>
struct HasAuth : std::false_type {
};

template <typename T>
struct HasAuth<T, std::void_t<decltype(std::declval<T>().auth)>> : std::true_type {
};

const protocol::AuthBlock* authOf(const Message& message)
{
    return std::visit(
        [](const auto& value) -> const protocol::AuthBlock* {
            using Value = std::decay_t<decltype(value)>;
            if constexpr (HasAuth<Value>::value) {
                return &value.auth;
            } else {
                return nullptr;
            }
        },
        message);
}

} // namespace

struct ServerSessionService::RoomRuntime {
    RoomRuntime(ServerSessionService& service, RoomId roomId, const ServerSessionServiceConfig& config)
        : roomId(roomId)
        , registry(config.maxReplicas, 0, nullptr)
        , sink(service, roomId)
        , heartbeat(sink, config.heartbeat)
    {
    }

    RoomId roomId;
    ServerSessionRegistry registry;
    RoomSink sink;
    ServerHeartbeatScheduler heartbeat;

    // 主播存活检测：复用现有 HeartbeatQuery/Reply 消息与心跳间隔。
    struct HostLiveness {
        bool active = false;
        protocol::MonoUs nextQueryAtUs = 0;
        protocol::MonoUs deadlineUs = 0;
        std::uint32_t roundId = 0;
        int missed = 0;
    };
    HostLiveness hostLiveness;
};

ServerSessionService::ServerSessionService(IServerSessionHost& host,
                               ServerSessionServiceConfig config,
                               ClockFn clock)
    : host_(host)
    , config_(config)
    , clock_(std::move(clock))
{
    if (!clock_) {
        clock_ = [] { return transport::steadyNowMonoUs(); };
    }
    if (config_.maxReplicas == 0) {
        config_.maxReplicas = 5;
    }
    if (config_.maxMembersPerRoom == 0) {
        config_.maxMembersPerRoom = config_.maxReplicas + 1;
    }
    if (config_.maxRooms == 0) {
        config_.maxRooms = 4;
    }
    if (config_.maxTotalMembers == 0) {
        config_.maxTotalMembers = 30;
    }
    // 配置房间全集：显式为空时按 1..maxRooms 生成，房间数由配置决定。
    if (config_.allowedRoomIds.empty()) {
        for (std::size_t index = 1; index <= config_.maxRooms; ++index) {
            config_.allowedRoomIds.insert(static_cast<RoomId>(index));
        }
    }
    if (config_.autoRoomIds.empty()) {
        for (std::size_t index = 1; index <= config_.maxRooms; ++index) {
            config_.autoRoomIds.push_back(static_cast<RoomId>(index));
        }
    }
    // 配置硬上限：房间数最多 4，所有房间容量合计最多 30；超限拒绝启动，不静默截断。
    if (config_.maxRooms > 4 || config_.allowedRoomIds.size() > 4) {
        throw std::invalid_argument("房间总数超过上限 4，拒绝启动（配置房间数：" +
                                    std::to_string(config_.allowedRoomIds.size()) + "）");
    }
    const std::size_t roomCount = config_.allowedRoomIds.empty()
        ? 1
        : config_.allowedRoomIds.size();
    const std::size_t totalCapacity = roomCount * config_.maxMembersPerRoom;
    if (totalCapacity > config_.maxTotalMembers) {
        throw std::invalid_argument(
            "房间总容量超过上限 " + std::to_string(config_.maxTotalMembers) + "（" +
            std::to_string(roomCount) + " 房 × " + std::to_string(config_.maxMembersPerRoom) +
            " 人 = " + std::to_string(totalCapacity) + "），拒绝启动");
    }
    // 房间集合的唯一真相归 RoomCatalog：本层不再按配置预建“空房间运行时”副本。
    // rooms_ 仅在会话实际归属某房时按需创建，只承载身份与存活；旧路径（未注入准入）
    // 仍以 config_ 的房间全集做白名单与自动分配，见 isConfiguredRoom()/roomIds()。
    // 进程启动标识：不同进程启动必然得到不同的微秒时间戳，用于客户端识别服务端重启。
    serverEpoch_ = static_cast<protocol::Epoch>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count());
    if (serverEpoch_ == 0) {
        serverEpoch_ = 1;
    }
}

ServerSessionService::~ServerSessionService() = default;

ServerSessionService::RoomRuntime& ServerSessionService::roomFor(RoomId roomId)
{
    const auto entry = rooms_.find(roomId);
    if (entry != rooms_.end()) {
        return *entry->second;
    }
    auto runtime = std::make_unique<RoomRuntime>(*this, roomId, config_);
    RoomRuntime& reference = *runtime;
    rooms_.emplace(roomId, std::move(runtime));
    return reference;
}

transport::Connection* ServerSessionService::attach(std::uint64_t connectionId)
{
    if (connections_.find(connectionId) != connections_.end()) {
        return nullptr;
    }
    ++nextGeneration_;
    auto connection = std::make_unique<transport::Connection>(
        connectionId, nextGeneration_, *this, config_.connection);
    transport::Connection* raw = connection.get();
    const std::uint64_t generation = raw->generation();
    connections_.emplace(connectionId, std::move(connection));
    {
        // 作业队列出队校验只读这份快照：连接在册且代际一致。
        std::lock_guard<std::mutex> lock(connectionMutex_);
        connectionGenerations_[connectionId] = generation;
    }
    return raw;
}

transport::Connection* ServerSessionService::findConnection(std::uint64_t connectionId)
{
    const auto entry = connections_.find(connectionId);
    return entry == connections_.end() ? nullptr : entry->second.get();
}

void ServerSessionService::detach(std::uint64_t connectionId)
{
    clearLoadRetry(connectionId);
    pollQueue_.erase(connectionId);
    // 断线期间不轮询：连接离开即丢弃其待处理的进房请求与轮询条目。
    pendingJoins_.erase(
        std::remove_if(pendingJoins_.begin(), pendingJoins_.end(),
                       [connectionId](const PendingJoin& pending) {
                           return pending.connectionId == connectionId;
                       }),
        pendingJoins_.end());
    const auto entry = connections_.find(connectionId);
    if (entry == connections_.end()) {
        return;
    }
    if (entry->second->state() != transport::ConnectionState::Closed) {
        entry->second->close(transport::CloseReason::PeerClosed);
    }
    connections_.erase(entry);
    {
        std::lock_guard<std::mutex> lock(connectionMutex_);
        connectionGenerations_.erase(connectionId);
    }
}

void ServerSessionService::notifyFileChannelClosed(RoomId roomId, Role role,
                                                   Guid sessionId)
{
    // 文件通道只带会话身份，不带控制连接编号；按绑定表找回连接代际后再入队，
    // 由 tick → drainAbnormal 统一走“上报事件 → 清绑定 → 摘登记 → 关连接”。
    const auto binding = bindings_.find(ServerSessionKey{roomId, role, sessionId});
    if (binding == bindings_.end()) {
        return;
    }
    AbnormalEvent event;
    event.kind = AbnormalKind::ConnectionClosed;
    event.roomId = roomId;
    event.role = role;
    event.sessionId = sessionId;
    event.connectionId = binding->second.connectionId;
    event.generation = binding->second.generation;
    enqueueAbnormal(event);
}

void ServerSessionService::tick(protocol::MonoUs nowMonoUs)
{
    // 进房/切房请求队列：会话层侧异步消费，处理完沿 JoinReply 回结果。
    drainPendingJoins();
    // 会话层自己那部分：连接状态观察、存活判定、事件上报（不碰房内状态）。
    tickLiveness(nowMonoUs);
    // 按序处理本层异常事务（关闭连接、清归属/登记）；房内状态交给事件消费方。
    drainAbnormal();
    // 编排层旧节拍：房内业务推进仍由旧路径负责，接管后逐步迁出。
    host_.onTick(nowMonoUs);
    // R-24/D1：加载回执重问由会话层统一计数与裁定。
    drainLoadRetries(nowMonoUs);
    // R-19/F-08：被拒/切房失败后的 3 秒异步轮询，找到房间再推结果。
    drainRoomPolls(nowMonoUs);
    // v5.5 拉取式：连接层只通知“可以拉了”，时间与存活数据由房间管理者主动查询。
    // 旧推送出口（roomTickSink_）保留：只有未安装拉取出口时才走旧推送。
    if (roomPullSink_ != nullptr) {
        roomPullSink_->onRoomPull();
    } else if (roomTickSink_ != nullptr) {
        roomTickSink_->onRoomTick(nowMonoUs);
    }
}

void ServerSessionService::tickLiveness(protocol::MonoUs nowMonoUs)
{
    for (auto& entry : rooms_) {
        RoomRuntime& runtime = *entry.second;
        // 断链已在 onClosed 立即 evict，不再有离线保留期，无需周期清理。
        runtime.heartbeat.tick(nowMonoUs);

        // 主播存活检测：复用同一组心跳间隔；超时按“主播死机”收尾。
        auto& live = runtime.hostLiveness;
        const ServerSessionRecord* hostRecord = runtime.registry.findHost(runtime.roomId);
        const bool hostOnline = hostRecord != nullptr && hostRecord->generation != 0;
        const Guid hostGuid = hostOnline ? hostRecord->key.sessionId : protocol::kNullGuid;
        if (!hostOnline) {
            live = RoomRuntime::HostLiveness{};
            continue;
        }
        if (!live.active) {
            live.active = true;
            live.missed = 0;
            live.nextQueryAtUs = nowMonoUs;
            live.deadlineUs = 0;
            live.roundId = 0;
        }
        if (live.deadlineUs != 0 && nowMonoUs >= live.deadlineUs) {
            ++live.missed;
            // 与分播调度器同口径：连续缺失“达到”阈值即判死机（missed >= maxMissedRounds）。
            if (live.missed >= config_.heartbeat.maxMissedRounds) {
                const RoomId timedOutRoom = runtime.roomId;
                live = RoomRuntime::HostLiveness{};
                const ServerSessionKey hostKey{timedOutRoom, Role::Host, hostGuid};
                const auto hostBinding = bindings_.find(hostKey);
                if (roomAdmission_ != nullptr) {
                    // 新路径：主播超时只入本层异常队列，由 drainAbnormal 统一上报并清本层事务。
                    AbnormalEvent event;
                    event.kind = AbnormalKind::HeartbeatTimeout;
                    event.roomId = timedOutRoom;
                    event.role = Role::Host;
                    event.sessionId = hostGuid;
                    event.generation =
                        hostBinding != bindings_.end() ? hostBinding->second.generation : 0;
                    event.connectionId =
                        hostBinding != bindings_.end() ? hostBinding->second.connectionId : 0;
                    enqueueAbnormal(event);
                } else {
                    // 会话层到此为止：只上报存活超时事件，不触碰房内状态。
                    reportSessionTimeout(
                        timedOutRoom, Role::Host, hostGuid,
                        hostBinding != bindings_.end() ? hostBinding->second.generation : 0,
                        nowMonoUs);
                    // 旧路径兜底：未接管房间准入时，主播死机与被踢同一条收尾。
                    (void)kickSession(timedOutRoom, Role::Host, hostGuid);
                }
                continue;
            }
            // 本轮未回：立即补发查询并重新开始响应窗口。
            live.deadlineUs = 0;
            live.nextQueryAtUs = nowMonoUs;
        }
        if (live.nextQueryAtUs != 0 && nowMonoUs >= live.nextQueryAtUs) {
            ++live.roundId;
            sendHeartbeatToHost(runtime.roomId, live.roundId);
            live.deadlineUs = nowMonoUs + config_.heartbeat.responseWindowUs;
            live.nextQueryAtUs = nowMonoUs + config_.heartbeat.roundIntervalUs;
        }
    }
}

void ServerSessionService::reportSessionTimeout(protocol::RoomId roomId,
                                          protocol::Role role,
                                          protocol::Guid sessionId,
                                          std::uint64_t generation,
                                          protocol::MonoUs atMonoUs)
{
    // 会话层存活职责仅此：上报 HeartbeatTimeout；房内收尾由事件消费方负责。
    pushRoomEvent(roomId, role, sessionId, generation,
                  ServerRoomSessionEventReason::HeartbeatTimeout, atMonoUs);
}

void ServerSessionService::enqueueAbnormal(const AbnormalEvent& event)
{
    // 回调内只入队；统一由 tick → drainAbnormal 按入队顺序处理。
    abnormalQueue_.push_back(event);
}

void ServerSessionService::drainAbnormal()
{
    // 单线程按序处理：每条只做本层事务（上报事件、清绑定归属、摘除登记、关闭连接）。
    // 房内状态一律不在此修改，交给事件消费方（RoomCatalog → RoomManager）处理。
    while (!abnormalQueue_.empty()) {
        const AbnormalEvent event = abnormalQueue_.front();
        abnormalQueue_.pop_front();

        const ServerSessionKey key{event.roomId, event.role, event.sessionId};
        const auto binding = bindings_.find(key);
        if (binding == bindings_.end()) {
            // 已清理或重复入队：跳过，避免重复上报与重复清理。
            continue;
        }
        if (binding->second.connectionId != event.connectionId ||
            binding->second.generation != event.generation) {
            // 归属/代际已被新连接接管：旧事件丢弃。
            ++metrics_.staleConnectionEvents;
            continue;
        }

        // 1) 事件上报（本层只上报，不改房内状态）。
        pushRoomEvent(event.roomId, event.role, event.sessionId, event.generation,
                      event.kind == AbnormalKind::HeartbeatTimeout
                          ? ServerRoomSessionEventReason::HeartbeatTimeout
                          : ServerRoomSessionEventReason::Disconnected,
                      clock_());
        // 主播离开即解散房间：房内分播收到踢出通知并保留连接进入走廊轮询，
        // 等下一任主播入房后由服务端推送 JoinReply 自动回房。
        if (event.role == Role::Host) {
            std::vector<ServerSessionInfo> replicas;
            for (const ServerSessionInfo& info : sessions(event.roomId)) {
                if (info.role == Role::Replica) {
                    replicas.push_back(info);
                }
            }
            for (const ServerSessionInfo& info : replicas) {
                ServerRoomSessionEvent kick;
                kick.roomId = event.roomId;
                kick.role = Role::Replica;
                kick.sessionId = info.sessionId;
                kick.generation = info.generation;
                kick.reason = ServerRoomSessionEventReason::Disconnected;
                kick.atMonoUs = clock_();
                onRoomSessionKick(kick);
            }
        }

        // 2) 清绑定归属。
        bindings_.erase(binding);

        // 3) 摘除身份/存活登记。
        const auto room = rooms_.find(event.roomId);
        if (room != rooms_.end()) {
            room->second->registry.evict(event.roomId, event.role, event.sessionId);
            if (event.role == Role::Replica) {
                room->second->heartbeat.onSessionRemoved(event.sessionId);
            }
        }
        if (event.kind == AbnormalKind::HeartbeatTimeout) {
            ++metrics_.evictions;
        }

        // 4) 关闭连接（已关闭/换代则跳过；关闭会回调 onClosed，此时绑定已清，不会重复入队）。
        const auto connection = connections_.find(event.connectionId);
        if (connection != connections_.end() &&
            connection->second->generation() == event.generation &&
            connection->second->state() == transport::ConnectionState::Open) {
            connection->second->close(event.kind == AbnormalKind::HeartbeatTimeout
                                          ? transport::CloseReason::HeartbeatTimeout
                                          : transport::CloseReason::LocalClose);
        }
    }
}

void ServerSessionService::stopAll(transport::CloseReason reason)
{
    for (auto& entry : connections_) {
        entry.second->close(reason);
    }
    // 关服前把异常队列排空，保证本层绑定/登记收尾不丢。
    drainAbnormal();
}

bool ServerSessionService::hasSession(RoomId roomId, Role role, Guid sessionId) const
{
    const auto entry = rooms_.find(roomId);
    if (entry == rooms_.end()) {
        return false;
    }
    return entry->second->registry.find(roomId, role, sessionId) != nullptr;
}

bool ServerSessionService::authenticateSession(const protocol::AuthBlock& auth) const
{
    if (auth.roomId == 0 || auth.token == 0) {
        return false;
    }
    const auto room = rooms_.find(auth.roomId);
    if (room == rooms_.end()) {
        return false;
    }
    const ServerSessionRecord* record =
        room->second->registry.find(auth.roomId, auth.role, auth.sessionId);
    if (record == nullptr || record->generation == 0) {
        return false;
    }
    return record->tokenHash == room->second->registry.hashToken(auth.token);
}

std::vector<ServerSessionInfo> ServerSessionService::sessions(RoomId roomId) const
{
    std::vector<ServerSessionInfo> result;
    const auto entry = rooms_.find(roomId);
    if (entry == rooms_.end()) {
        return result;
    }
    for (const ServerSessionRecord& record : entry->second->registry.records(roomId)) {
        ServerSessionInfo info;
        info.role = record.key.role;
        info.sessionId = record.key.sessionId;
        info.mac = record.mac;
        info.name = record.name;
        info.configJson = record.configJson;
        info.online = record.generation != 0;
        info.lastSeenMonoUs = record.lastSeenMonoUs;
        info.volume = record.volume;
        info.muted = record.muted;
        info.volumeKnown = record.volumeKnown;
        info.generation = record.generation;
        // 能力标记取自当前绑定连接的对端次版本；离线会话视为不支持（滑块置灰）。
        if (info.online) {
            const transport::Connection* connection =
                boundConnection(roomId, record.key.role, record.key.sessionId);
            info.volumeSupported = connection != nullptr &&
                connection->peerVersionMinor() >= protocol::kPortVolumeMinMinor;
            info.protocolMinor = connection != nullptr ? connection->peerVersionMinor() : 0;
        }
        result.push_back(std::move(info));
    }
    return result;
}

std::vector<RoomId> ServerSessionService::roomIds() const
{
    // v5.5：准入接管时房间集合唯一真相在 Catalog。
    if (roomAdmission_ != nullptr) {
        return roomAdmission_->roomIds();
    }
    // 旧路径：不持有房间集合副本，按“配置房间全集 ∪ 已有会话归属的房间”即时拼出，
    // 与接管态一样是无副本的即时查询结果。
    std::set<RoomId> unique;
    unique.insert(config_.allowedRoomIds.begin(), config_.allowedRoomIds.end());
    unique.insert(config_.autoRoomIds.begin(), config_.autoRoomIds.end());
    unique.erase(0);
    for (const auto& entry : rooms_) {
        unique.insert(entry.first);
    }
    return std::vector<RoomId>(unique.begin(), unique.end());
}

void ServerSessionService::setShutdownHandler(std::function<void()> handler)
{
    shutdownHandler_ = std::move(handler);
}

void ServerSessionService::onMessage(transport::Connection& connection, const Message& message)
{
    // 退出指令不需要会话鉴权：只接受固定口令，供新实例接管已挂起的旧实例。
    if (const auto* shutdown = std::get_if<protocol::ShutdownRequest>(&message)) {
        if (shutdown->magic == protocol::kShutdownMagic && shutdownHandler_) {
            shutdownHandler_();
        }
        return;
    }
    if (std::holds_alternative<protocol::JoinRequest>(message)) {
        handleJoin(connection, std::get<protocol::JoinRequest>(message));
        return;
    }
    if (std::holds_alternative<protocol::ResumeRequest>(message)) {
        handleResume(connection, std::get<protocol::ResumeRequest>(message));
        return;
    }
    if (std::holds_alternative<protocol::LeaveRequest>(message)) {
        handleLeave(connection, std::get<protocol::LeaveRequest>(message));
        return;
    }
    if (std::holds_alternative<protocol::HeartbeatReply>(message)) {
        handleHeartbeat(connection, std::get<protocol::HeartbeatReply>(message));
        return;
    }
    if (std::holds_alternative<protocol::ClockSyncRequest>(message)) {
        handleClockSync(connection, std::get<protocol::ClockSyncRequest>(message));
        return;
    }
    // Timecode 没有 auth 字段，必须按已认证连接身份处理。
    if (std::holds_alternative<protocol::Timecode>(message)) {
        handleTimecode(connection, std::get<protocol::Timecode>(message));
        return;
    }

    if (!authenticateMessage(connection, message)) {
        return;
    }
    // R-24/D1：只有与本轮 Prepare 同轮次的回执才清除重问计数；
    // 旧轮次回执一律作废，不得清掉新一轮的重问登记。
    if (const auto* ready = std::get_if<protocol::Ready>(&message)) {
        clearLoadRetryIfRound(connection.connectionId(), ready->epoch, ready->playbackId);
    } else if (const auto* stopped = std::get_if<protocol::Stopped>(&message)) {
        clearLoadRetryIfRound(connection.connectionId(), stopped->epoch, stopped->playbackId);
    }
    const transport::ConnectionIdentity& identity = connection.identity();
    // 逐端音量回执：只更新本会话缓存，不进入房间快照与广播。
    if (const auto* report = std::get_if<protocol::PortVolumeReport>(&message)) {
        RoomRuntime& runtime = roomFor(identity.roomId);
        runtime.registry.setVolumeState(identity.roomId, identity.role, identity.sessionId,
                                        report->volume, report->muted, true);
        return;
    }
    // 主播快照里的音量仅用于首次填充（客户端上报优先）。
    if (const auto* snapshot = std::get_if<protocol::HostPlaybackSnapshot>(&message)) {
        RoomRuntime& runtime = roomFor(identity.roomId);
        const ServerSessionRecord* record = runtime.registry.find(
            identity.roomId, identity.role, identity.sessionId);
        if (record != nullptr && !record->volumeKnown) {
            runtime.registry.setVolumeState(identity.roomId, identity.role, identity.sessionId,
                                            snapshot->volume, snapshot->muted, true);
        }
    }
    host_.onSessionMessage(identity.roomId,
                           identity.role,
                           identity.sessionId,
                           message);
}

bool ServerSessionService::isConfiguredRoom(RoomId roomId) const
{
    if (config_.allowedRoomIds.find(roomId) != config_.allowedRoomIds.end()) {
        return true;
    }
    return std::find(config_.autoRoomIds.begin(), config_.autoRoomIds.end(), roomId) !=
        config_.autoRoomIds.end();
}

RoomId ServerSessionService::pickAutoRoom(const protocol::JoinRequest& request) const
{
    const std::vector<RoomId>& candidates = config_.autoRoomIds;

    // 同一 role+mac 已有会话时优先回到原房，让 Join 走 ResumeRequired。
    // 主播例外：同机再启动一个主播实例时 mac 相同，但那是另一个主播，
    // 不能塞回已有在线主播的房间（房间内的 host 槽位唯一）。
    // 断链立即 evict，不存在离线主播记录，故主播同 mac 一律不回原房。
    for (const auto& roomEntry : rooms_) {
        const RoomId roomId = roomEntry.first;
        for (const ServerSessionRecord& record : roomEntry.second->registry.records(roomId)) {
            if (record.key.role != request.role || record.mac != request.mac) {
                continue;
            }
            if (request.role == Role::Host) {
                continue;
            }
            return roomId;
        }
    }

    struct Candidate {
        RoomId roomId = 0;
        bool hasHost = false;
        std::size_t sessions = 0;
        bool full = false;
    };

    std::vector<Candidate> infos;
    infos.reserve(candidates.size());
    for (RoomId roomId : candidates) {
        Candidate info;
        info.roomId = roomId;
        const auto entry = rooms_.find(roomId);
        if (entry != rooms_.end()) {
            const ServerSessionRegistry& registry = entry->second->registry;
            for (const ServerSessionRecord& record : registry.records(roomId)) {
                if (record.key.role == Role::Host) {
                    info.hasHost = true;
                }
                ++info.sessions;
            }
            info.full = registry.replicaCount(roomId) >= config_.maxReplicas;
        }
        infos.push_back(info);
    }

    const auto better = [](const Candidate& lhs, const Candidate& rhs) {
        if (lhs.hasHost != rhs.hasHost) {
            return !lhs.hasHost;
        }
        if (lhs.sessions != rhs.sessions) {
            return lhs.sessions < rhs.sessions;
        }
        return lhs.roomId < rhs.roomId;
    };

    const auto choose = [&](bool requireUsable) -> const Candidate* {
        const Candidate* best = nullptr;
        for (const Candidate& info : infos) {
            // 分播只进有主播的房间：没主播的房间对分播不开放。
            const bool usable = request.role == Role::Host
                ? !info.hasHost
                : (!info.full && info.hasHost);
            if (requireUsable && !usable) {
                continue;
            }
            if (best == nullptr || better(info, *best)) {
                best = &info;
            }
        }
        return best;
    };

    const Candidate* best = choose(true);
    if (config_.allowRuntimeRoomCreation && best == nullptr && request.role == Role::Host &&
        candidates.size() < config_.maxRooms) {
        // 配置房间都已有主播：在总房间上限内为新主播分配一个空闲房间号。
        const auto hasHost = [this](RoomId roomId) {
            const auto entry = rooms_.find(roomId);
            if (entry == rooms_.end()) {
                return false;
            }
            for (const ServerSessionRecord& record : entry->second->registry.records(roomId)) {
                if (record.key.role == Role::Host) {
                    return true;
                }
            }
            return false;
        };
        const std::size_t remaining =
            config_.maxRooms > candidates.size()
                ? config_.maxRooms - candidates.size()
                : 0;
        std::size_t allocated = 0;
        for (RoomId roomId = 1;
             roomId <= static_cast<RoomId>(config_.maxRooms) &&
             allocated < remaining;
             ++roomId) {
            if (std::find(candidates.begin(), candidates.end(), roomId) != candidates.end()) {
                continue;
            }
            if (!hasHost(roomId)) {
                return roomId;
            }
        }
    }
    if (best == nullptr) {
        if (request.role == Role::Replica) {
            // 没有任何开放房间：分播留在走廊，由后台 3 秒轮询等待主播入房。
            return 0;
        }
        best = choose(false);
    }
    return best == nullptr ? candidates.front() : best->roomId;
}

void ServerSessionService::handleJoin(transport::Connection& connection,
                                      const protocol::JoinRequest& request)
{
    if (connection.authenticated()) {
        connection.close(transport::CloseReason::ProtocolError);
        return;
    }
    if (!config_.queueJoinRequests) {
        processJoin(connection, request);
        return;
    }
    // 口径：进房/切房请求不直接冲进会话层检查逻辑，先入队由 tick 异步消费，
    // 处理完再沿既有 JoinReply 路径把结果回给客户端。
    PendingJoin pending;
    pending.connectionId = connection.connectionId();
    pending.generation = connection.generation();
    pending.request = request;
    pendingJoins_.push_back(pending);
}

void ServerSessionService::drainPendingJoins()
{
    while (!pendingJoins_.empty()) {
        const PendingJoin pending = pendingJoins_.front();
        pendingJoins_.pop_front();
        const auto connection = connections_.find(pending.connectionId);
        if (connection == connections_.end() ||
            connection->second->generation() != pending.generation ||
            connection->second->state() == transport::ConnectionState::Closed) {
            continue;
        }
        processJoin(*connection->second, pending.request);
    }
}

void ServerSessionService::scheduleRoomPoll(std::uint64_t connectionId,
                                            std::uint64_t generation,
                                            const protocol::JoinRequest& request,
                                            protocol::MonoUs nowMonoUs)
{
    PollEntry entry;
    entry.connectionId = connectionId;
    entry.generation = generation;
    entry.role = request.role;
    entry.request = request;
    entry.dueMonoUs = nowMonoUs + 3'000'000;
    entry.attempts = 0;
    pollQueue_[connectionId] = entry;
}

void ServerSessionService::drainRoomPolls(protocol::MonoUs nowMonoUs)
{
    for (auto it = pollQueue_.begin(); it != pollQueue_.end();) {
        PollEntry& entry = it->second;
        if (nowMonoUs < entry.dueMonoUs) {
            ++it;
            continue;
        }
        const auto connection = connections_.find(entry.connectionId);
        if (connection == connections_.end() ||
            connection->second->generation() != entry.generation ||
            connection->second->state() == transport::ConnectionState::Closed) {
            // 断线期间不轮询；恢复后由新的 Join 重新入队。
            it = pollQueue_.erase(it);
            continue;
        }
        protocol::JoinResultCode reason = protocol::JoinResultCode::RoomNotOpened;
        const protocol::RoomId target = host_.findOpenRoomForReplica(protocol::kNullGuid, &reason);
        if (target == 0) {
            // 无房一直等：保持 3 秒节拍，不退出、不提示失败。
            entry.dueMonoUs += 3'000'000;
            ++entry.attempts;
            ++it;
            continue;
        }
        protocol::JoinRequest request = entry.request;
        request.roomId = target;
        request.role = entry.role;
        it = pollQueue_.erase(it);
        processJoin(*connection->second, request);
    }
}

void ServerSessionService::evictDuplicateEndpoint(transport::Connection& connection,
                                                   const protocol::JoinRequest& request)
{
    // v5.9：endpointGuid 由客户端进程生成，进程重启后（甚至每次重连）都会变化，
    // 单靠它无法识别“同一台设备”。因此再用 mac + name、最后用对端地址兜底，
    // 避免旧绑定继续占名额，让重启后的分播被 members=max 拒绝。
    const bool hasEndpoint = !protocol::isNullGuid(request.endpointGuid);
    const bool hasPeer = !connection.peerAddress().empty();
    if (!hasEndpoint && request.mac.empty() && !hasPeer) {
        // 旧客户端既不上报实例 GUID 也不上报 mac：保留原行为，无法安全判断。
        return;
    }
    std::vector<ServerSessionKey> stale;
    for (const auto& entry : bindings_) {
        if (entry.first.role != request.role ||
            entry.second.connectionId == connection.connectionId()) {
            continue;
        }
        const bool sameEndpoint = hasEndpoint &&
            entry.second.endpointGuid == request.endpointGuid;
        const bool sameDevice = !request.mac.empty() &&
            entry.second.mac == request.mac &&
            (request.name.empty() || entry.second.name == request.name);
        const bool samePeer = hasPeer && !entry.second.peerAddress.empty() &&
            entry.second.peerAddress == connection.peerAddress();
        if (!sameEndpoint && !sameDevice && !samePeer) {
            continue;
        }
        stale.push_back(entry.first);
    }
    for (const ServerSessionKey& key : stale) {
        const auto binding = bindings_.find(key);
        if (binding == bindings_.end()) {
            continue;
        }
        const Binding previous = binding->second;
        pushRoomEvent(key.roomId, key.role, key.sessionId, previous.generation,
                      ServerRoomSessionEventReason::Disconnected, clock_());
        bindings_.erase(binding);
        leaveCorridor(previous.connectionId);
        pollQueue_.erase(previous.connectionId);
        const auto room = rooms_.find(key.roomId);
        if (room != rooms_.end()) {
            room->second->registry.evict(key.roomId, key.role, key.sessionId);
            if (key.role == Role::Replica) {
                room->second->heartbeat.onSessionRemoved(key.sessionId);
                host_.removeReplica(key.roomId, key.sessionId);
            }
        }
        host_.onSessionClosed(key.roomId, key.role, key.sessionId);
        ++metrics_.evictions;
        // 绑定已摘除，关闭回调不会再触发重复清理。
        const auto oldConnection = connections_.find(previous.connectionId);
        if (oldConnection != connections_.end() &&
            oldConnection->second->generation() == previous.generation &&
            oldConnection->second->state() == transport::ConnectionState::Open) {
            oldConnection->second->close(transport::CloseReason::ReplacedByNewConnection);
        }
    }
}

void ServerSessionService::processJoin(transport::Connection& connection,
                                       const protocol::JoinRequest& request)
{    if (connection.authenticated()) {
        connection.close(transport::CloseReason::ProtocolError);
        return;
    }

    // v5.9：同一实例重连可能留下半开的旧控制连接；先按 endpointGuid 替换旧会话，
    // 否则每次重连都会新增一个房内成员（幽灵成员）。
    evictDuplicateEndpoint(connection, request);

    // R-40：新协议不向后兼容。主播必须支持 HostAck（v5.6），
    // 不支持应答的旧版主播直接拒绝接入，返回独立错误码，不做降级。
    if (request.role == protocol::Role::Host &&
        connection.peerVersionMinor() < protocol::kHostAckMinMinor) {
        protocol::JoinReply reply;
        reply.result = protocol::JoinResultCode::HostAckUnsupported;
        reply.roomId = request.roomId;
        reply.epoch = 0;
        reply.serverEpoch = serverEpoch_;
        connection.send(reply);
        connection.close(transport::CloseReason::LocalClose);
        ++metrics_.joinRejected;
        return;
    }

    const bool autoAssigned = request.roomId == protocol::kAutoRoomId;

    // R-43：准入先判房间是否开放（主播在房），未开放直接失败；
    // 容量、窗口、阶段等其余条件只在房间开放的前提下再判。
    if (!autoAssigned && request.role == protocol::Role::Replica &&
        !host_.isRoomOpen(request.roomId)) {
        protocol::JoinReply reply;
        reply.result = protocol::JoinResultCode::RoomNotOpened;
        reply.roomId = request.roomId;
        reply.sessionId = protocol::kNullGuid;
        reply.epoch = host_.epoch(request.roomId);
        reply.serverEpoch = serverEpoch_;
        connection.send(reply);
        if (roomOpsDelegated()) {
            // 与 JoinWindowClosed 一致：可重试，保连接并交给后台 3 秒轮询。
            enterCorridor(connection, request.role, clock_());
            scheduleRoomPoll(connection.connectionId(), connection.generation(),
                             request, clock_());
        } else {
            connection.close(transport::CloseReason::LocalClose);
        }
        ++metrics_.joinRejected;
        return;
    }

    // v5.6：全局在线人数上限由会话层统一守（全局 id 占用数即在线会话数），
    // 房层只负责每房人数；切房沿用旧 id、不新增在线，跳过。
    {
        RoomId existingRoom = 0;
        for (const auto& entry : bindings_) {
            if (entry.second.connectionId == connection.connectionId() &&
                entry.first.roomId != request.roomId) {
                existingRoom = entry.first.roomId;
                break;
            }
        }
        if (existingRoom == 0 &&
            bindings_.size() >= config_.maxTotalMembers) {
            protocol::JoinReply reply;
            reply.result = protocol::JoinResultCode::SessionFull;
            reply.roomId = request.roomId;
            reply.epoch = 0;
            reply.serverEpoch = serverEpoch_;
            connection.send(reply);
            if (roomOpsDelegated() && request.role == protocol::Role::Replica) {
                enterCorridor(connection, request.role, clock_());
                scheduleRoomPoll(connection.connectionId(), connection.generation(),
                                 request, clock_());
            } else {
                connection.close(transport::CloseReason::LocalClose);
            }
            ++metrics_.joinRejected;
            return;
        }
    }

    if (roomAdmission_ != nullptr && commandQueue_ == nullptr) {
        // 准入已由 Catalog 接管、但命令队列缺失：直接拒绝，绝不回退同步旧路径，
        // 否则切房会绕过队列在调用线程并发执行。
        session::ServerRoomCommandOutcome unavailable;
        unavailable.status = session::ServerRoomCommandOutcomeStatus::QueueClosed;
        completeJoin(connection, request, autoAssigned, 0, protocol::kNullGuid,
                     protocol::kNullGuid, unavailable);
        return;
    }

    if (roomOpsDelegated()) {
        // v5.5 作业队列：进房/切房提交为作业，工作线程执行，结果回事件循环复核。
        RoomId previousRoom = 0;
        Guid previousGuid{};
        for (const auto& entry : bindings_) {
            if (entry.second.connectionId == connection.connectionId() &&
                entry.first.roomId != request.roomId) {
                previousRoom = entry.first.roomId;
                previousGuid = entry.first.sessionId;
                break;
            }
        }

        const std::uint64_t connectionId = connection.connectionId();
        const std::uint64_t generation = connection.generation();

        if (previousRoom != 0) {
            // 切房准入：播放中一律拒绝；Follow 主播不允许切房，分播仅停播后/轮间。
            const protocol::JoinResultCode switchCheck =
                host_.switchRoomCheck(previousRoom, request.role, previousGuid);
            if (switchCheck != protocol::JoinResultCode::Ok) {
                protocol::JoinReply reply;
                reply.result = switchCheck;
                reply.roomId = previousRoom;
                reply.sessionId = previousGuid;
                reply.epoch = 0;
                reply.serverEpoch = serverEpoch_;
                connection.send(reply);
                ++metrics_.joinRejected;
                return;
            }
            if (!autoAssigned) {
                // 目标房预检：阶段、窗口、容量、角色；不通过直接保留旧房。
                const protocol::JoinResultCode targetCheck =
                    host_.switchTargetCheck(request.roomId, request.role, previousGuid);
                if (targetCheck != protocol::JoinResultCode::Ok) {
                    protocol::JoinReply reply;
                    reply.result = targetCheck;
                    reply.roomId = request.roomId;
                    reply.sessionId = previousGuid;
                    reply.epoch = 0;
                    reply.serverEpoch = serverEpoch_;
                    connection.send(reply);
                    ++metrics_.joinRejected;
                    return;
                }
            }
        }

        if (previousRoom != 0 && !kRoomSwitchEnabled) {
            // 切房总开关关闭：不进入队列，直接回“未开放”，会话保持原房间。
            protocol::JoinReply reply;
            reply.result = protocol::JoinResultCode::RoomUnavailable;
            reply.roomId = previousRoom;
            reply.sessionId = protocol::kNullGuid;
            reply.epoch = 0;
            reply.serverEpoch = serverEpoch_;
            connection.send(reply);
            ++metrics_.joinRejected;
            return;
        }

        // 入队前即时查询该会话是否在线：不在线/查询异常一律直接拒绝，
        // 不进队列、不改绑定、不占房间名额。
        bool sessionOnline = false;
        try {
            sessionOnline = isSessionBindingCurrent(connectionId, generation);
        } catch (...) {
            sessionOnline = false;
        }
        if (!sessionOnline) {
            protocol::JoinReply reply;
            reply.result = protocol::JoinResultCode::SessionOffline;
            reply.roomId = 0;
            reply.sessionId = protocol::kNullGuid;
            reply.epoch = 0;
            reply.serverEpoch = serverEpoch_;
            connection.send(reply);
            ++metrics_.joinRejected;
            return;
        }

        // v5.9：会话身份为 GUID；切房沿用旧 GUID，新会话随机生成，不做 id 分配/转换。
        protocol::Guid pendingGuid = previousGuid;
        if (protocol::isNullGuid(pendingGuid)) {
            pendingGuid = protocol::newGuid();
        }

        auto onDone = [this, connectionId, generation, request, autoAssigned,
                       previousRoom, previousGuid, pendingGuid](
                          session::ServerRoomCommandOutcome outcome) {
            // 作业结果已回到事件循环：重新查找连接，断线/换代直接丢弃。
            transport::Connection* current = findConnection(connectionId);
            if (current == nullptr || current->generation() != generation ||
                current->authenticated()) {
                // 作业可能已在房内完成绑定，而发起连接已断开/换代：这里必须补一次
                // 释放，否则房内会残留一个永不回收的幽灵成员，逐步占满名额，
                // 让后续分播全部 bind=failed。释放对未绑定会话是空操作。
                const auto room = rooms_.find(request.roomId);
                if (room != rooms_.end()) {
                    room->second->registry.evict(request.roomId, request.role, pendingGuid);
                }
                host_.onSessionClosed(request.roomId, request.role, pendingGuid);
                return;
            }
            completeJoin(*current, request, autoAssigned, previousRoom,
                         previousGuid, pendingGuid, outcome);
        };

        session::ServerRoomCommandOutcome immediate;
        if (previousRoom != 0) {
            // 切房：先出后进由 Catalog 作业串行协调。
            immediate = commandQueue_->switchRoom(previousRoom,
                                                  autoAssigned ? 0 : request.roomId,
                                                  request.role,
                                                  previousGuid,
                                                  connectionId,
                                                  generation,
                                                  onDone);
        } else {
            immediate = commandQueue_->enter(autoAssigned ? 0 : request.roomId,
                                             request.role,
                                             pendingGuid,
                                             connectionId,
                                             generation,
                                             onDone);
        }
        if (immediate.status != session::ServerRoomCommandOutcomeStatus::Queued) {
            // 未接纳（两条队列都满/已关服）：不等待回调，按走廊或保留旧房落地。
            completeJoin(connection, request, autoAssigned, previousRoom,
                         previousGuid, pendingGuid, immediate);
        }
        return;
    }

    // 旧路径：未启用作队列时保持原有同步校验与进房流程。
    RoomId roomId = request.roomId;
    protocol::JoinRequest effective = request;
    if (autoAssigned) {
        roomId = pickAutoRoom(request);
        effective.roomId = roomId;
    }

    // 房间号白名单：显式房号必须属于配置房间全集或已有会话归属的房间，避免客户端手填房号
    // 无限建房；自动分配（roomId==0）的结果由 pickAutoRoom 约束，必须放行。
    bool roomAllowed = autoAssigned || isConfiguredRoom(roomId);
    if (!roomAllowed) {
        roomAllowed = rooms_.find(roomId) != rooms_.end();
    }
    // 房间创建收口：默认只允许配置房间全集与已有会话归属的房间，不在运行期懒创建；
    // 未命中一律按 RoomNotFound 拒绝。旧懒创建行为由 allowRuntimeRoomCreation 保留。
    // 注：配置房间现在按需创建 rooms_，不能再以 rooms_ 是否存在作为“启动已建”的判据。
    if (!roomAllowed) {
        protocol::JoinReply reply;
        reply.result = protocol::JoinResultCode::RoomNotFound;
        reply.roomId = roomId;
        reply.sessionId = protocol::kNullGuid;
        reply.epoch = 0;
        reply.serverEpoch = serverEpoch_;
        connection.send(reply);
        connection.close(transport::CloseReason::LocalClose);
        ++metrics_.joinRejected;
        return;
    }
    // 旧路径与作业成功路径共用同一段收尾：epoch/成员/绑定/回包/快照。
    completeJoin(connection, request, autoAssigned, 0, protocol::kNullGuid,
                 protocol::kNullGuid,
                 session::ServerRoomCommandOutcome{
                     session::ServerRoomCommandOutcomeStatus::Succeeded, roomId,
                     protocol::kUnassignedSlot});
}

void ServerSessionService::completeJoin(transport::Connection& connection,
                                  const protocol::JoinRequest& request,
                                  bool autoAssigned,
                                  RoomId previousRoom,
                                  Guid previousGuid,
                                  Guid pendingGuid,
                                  const session::ServerRoomCommandOutcome& outcome)
{
    RoomId roomId = autoAssigned ? 0 : request.roomId;
    protocol::JoinRequest effective = request;
    bool roomAllowed = true;
    // v5.9：会话身份为 GUID；切房沿用旧 GUID，新会话随机生成，不做 id 分配/转换。
    Guid finalGuid = !protocol::isNullGuid(previousGuid) ? previousGuid : pendingGuid;
    if (protocol::isNullGuid(finalGuid)) {
        finalGuid = protocol::newGuid();
    }

    // 作业可能已在目标房完成绑定，但收尾阶段失败（走廊轮询/队列失败）：这类连接
    // 不会再携带身份，断线回调无法映射回会话，必须在这里释放试探性绑定，
    // 否则房内会残留永不回收的幽灵成员，逐步占满名额。
    const auto releaseTentativeBinding = [this, &request, &outcome, &finalGuid] {
        const RoomId target = outcome.roomId != 0 ? outcome.roomId : request.roomId;
        const auto room = rooms_.find(target);
        if (room != rooms_.end()) {
            room->second->registry.evict(target, request.role, finalGuid);
        }
        host_.onSessionClosed(target, request.role, finalGuid);
    };

    switch (outcome.status) {
    case session::ServerRoomCommandOutcomeStatus::Succeeded:
        roomId = outcome.roomId;
        effective.roomId = roomId;
        roomAllowed = roomId != 0;
        if (previousRoom != 0) {
            // 管家侧已释放旧房；会话层只解绑，房间数据保持不继承。
            for (auto it = bindings_.begin(); it != bindings_.end();) {
                if (it->second.connectionId == connection.connectionId() &&
                    it->first.roomId == previousRoom) {
                    it = bindings_.erase(it);
                } else {
                    ++it;
                }
            }
            if (request.role == protocol::Role::Replica) {
                host_.removeReplica(previousRoom, previousGuid);
            }
        }
        break;
    case session::ServerRoomCommandOutcomeStatus::ReleaseFailed:
    case session::ServerRoomCommandOutcomeStatus::NotFound:
    case session::ServerRoomCommandOutcomeStatus::AtCapacity: {
        const bool atCapacity =
            outcome.status == session::ServerRoomCommandOutcomeStatus::AtCapacity;
        if (previousRoom != 0) {
            // 切房未真正完成：保留旧房绑定，不关连接。
            protocol::JoinReply reply;
            reply.result = protocol::JoinResultCode::RoomUnavailable;
            reply.roomId = previousRoom;
            reply.sessionId = protocol::kNullGuid;
            reply.epoch = 0;
            reply.serverEpoch = serverEpoch_;
            connection.send(reply);
            ++metrics_.joinRejected;
            return;
        }
        // 无旧房：按既有错误语义明确区分“不存在”和“已满”，便于客户端提示。
        protocol::JoinReply reply;
        reply.result = atCapacity ? protocol::JoinResultCode::SessionFull
                                  : protocol::JoinResultCode::RoomNotFound;
        reply.roomId = roomId;
        reply.sessionId = protocol::kNullGuid;
        reply.epoch = 0;
        reply.serverEpoch = serverEpoch_;
        connection.send(reply);
        connection.close(transport::CloseReason::LocalClose);
        ++metrics_.joinRejected;
        return;
    }
    case session::ServerRoomCommandOutcomeStatus::QueueFull:
    case session::ServerRoomCommandOutcomeStatus::QueueClosed:
    case session::ServerRoomCommandOutcomeStatus::RejectedSwitchDisabled:
    case session::ServerRoomCommandOutcomeStatus::Timeout:
    case session::ServerRoomCommandOutcomeStatus::RoomDestroying:
    case session::ServerRoomCommandOutcomeStatus::StaleSession:
        if (previousRoom != 0) {
            // 切房未真正完成：保留旧房绑定，不关连接。
            releaseTentativeBinding();
            protocol::JoinReply reply;
            reply.result = protocol::JoinResultCode::RoomUnavailable;
            reply.roomId = previousRoom;
            reply.sessionId = protocol::kNullGuid;
            reply.epoch = 0;
            reply.serverEpoch = serverEpoch_;
            connection.send(reply);
            ++metrics_.joinRejected;
            return;
        }
        // 无旧房：进入走廊，保持连接、可重试进房。
        {
            releaseTentativeBinding();
            protocol::JoinReply reply;
            reply.result = protocol::JoinResultCode::RoomUnavailable;
            reply.roomId = roomId;
            reply.sessionId = protocol::kNullGuid;
            reply.epoch = 0;
            reply.serverEpoch = serverEpoch_;
            connection.send(reply);
            enterCorridor(connection, request.role, clock_());
            ++metrics_.joinRejected;
            return;
        }
    case session::ServerRoomCommandOutcomeStatus::BindFailed:
    case session::ServerRoomCommandOutcomeStatus::Queued:
    default:
        // R-21：目标房绑定失败即失败；旧房在预检通过后已先出，
        // 这里只清残留绑定，随后按 F-08 等 3 秒轮询。
        if (previousRoom != 0) {
            for (auto it = bindings_.begin(); it != bindings_.end();) {
                if (it->second.connectionId == connection.connectionId() &&
                    it->first.roomId == previousRoom) {
                    it = bindings_.erase(it);
                } else {
                    ++it;
                }
            }
            if (request.role == protocol::Role::Replica) {
                host_.removeReplica(previousRoom, previousGuid);
            }
        }
        {
            releaseTentativeBinding();
            protocol::JoinReply reply;
            reply.result = protocol::JoinResultCode::RoomUnavailable;
            reply.roomId = roomId;
            reply.sessionId = protocol::kNullGuid;
            reply.epoch = 0;
            reply.serverEpoch = serverEpoch_;
            connection.send(reply);
            enterCorridor(connection, request.role, clock_());
            if (request.role == protocol::Role::Replica) {
                scheduleRoomPoll(connection.connectionId(), connection.generation(),
                                 request, clock_());
            }
            ++metrics_.joinRejected;
            return;
        }
    }

    if (!roomAllowed) {
        protocol::JoinReply reply;
        reply.result = protocol::JoinResultCode::RoomUnavailable;
        reply.roomId = roomId;
        reply.sessionId = protocol::kNullGuid;
        reply.epoch = 0;
        reply.serverEpoch = serverEpoch_;
        connection.send(reply);
        enterCorridor(connection, request.role, clock_());
        if (request.role == protocol::Role::Replica) {
            scheduleRoomPoll(connection.connectionId(), connection.generation(),
                             request, clock_());
        }
        ++metrics_.joinRejected;
        return;
    }

    const Epoch currentEpoch = host_.epoch(roomId);
    if (!host_.isLeader(roomId)) {
        protocol::JoinReply reply;
        reply.result = protocol::JoinResultCode::NotLeader;
        reply.roomId = roomId;
        reply.sessionId = protocol::kNullGuid;
        reply.epoch = currentEpoch;
        reply.serverEpoch = serverEpoch_;
        connection.send(reply);
        connection.close(transport::CloseReason::LocalClose);
        ++metrics_.joinRejected;
        return;
    }

    RoomRuntime& runtime = roomFor(roomId);
    // Follow：加入资格在会话层拦截，禁止“先放进来、再在播放层拒绝”。
    if (request.role == Role::Replica) {
        const protocol::JoinResultCode joinCode = host_.replicaJoinCheck(roomId);
        if (joinCode != protocol::JoinResultCode::Ok) {
            protocol::JoinReply reply;
            reply.result = joinCode;
            reply.roomId = roomId;
            reply.sessionId = protocol::kNullGuid;
            reply.epoch = currentEpoch;
            reply.serverEpoch = serverEpoch_;
            connection.send(reply);
            // 作业路径可能已完成房层绑定；复核被拦时必须撤销，避免无主播房被分播占位。
            (void)host_.removeReplica(roomId, finalGuid);
            if (roomOpsDelegated()) {
                // v5.5 走廊：加入窗口/轮次暂不可用属于可重试，保持连接。
                enterCorridor(connection, request.role, clock_());
                // R-19/F-08：由会话层后台 3 秒轮询任意开放空位房，客户端不再自建轮询。
                scheduleRoomPoll(connection.connectionId(), connection.generation(),
                                 request, clock_());
                ++metrics_.joinRejected;
                return;
            }
            connection.close(transport::CloseReason::LocalClose);
            ++metrics_.joinRejected;
            return;
        }
    }
    // 每房人数上限（含主播）由配置驱动：未接管房间准入时也必须在此守住。
    if (previousRoom == 0 &&
        runtime.registry.sessionCount() >= config_.maxMembersPerRoom) {
        protocol::JoinReply reply;
        reply.result = protocol::JoinResultCode::SessionFull;
        reply.roomId = roomId;
        reply.serverEpoch = serverEpoch_;
        connection.send(reply);
        if (roomOpsDelegated() && request.role == protocol::Role::Replica) {
            enterCorridor(connection, request.role, clock_());
            scheduleRoomPoll(connection.connectionId(), connection.generation(),
                             request, clock_());
        } else {
            connection.close(transport::CloseReason::LocalClose);
        }
        ++metrics_.joinRejected;
        return;
    }

    ServerJoinDecision decision;
    if (previousRoom != 0 && !protocol::isNullGuid(previousGuid)) {
        // 切房：从旧房登记摘除但保留 id，再挂到新房（槽位由新房重新分配）。
        ServerSessionRecord previous;
        (void)roomFor(previousRoom).registry.detach(previousRoom, request.role,
                                                    previousGuid, &previous);
    }
    decision = runtime.registry.joinWithId(effective, finalGuid, outcome.slot,
                                           connection.generation(), clock_());
    // 断链立即 evict，登记表不存在 generation==0 的离线会话，ResumeRequired 一律交给客户端 Resume。
    if (decision.error == ServerSessionError::ResumeRequired) {
        protocol::JoinReply reply;
        reply.result = protocol::JoinResultCode::ResumeRequired;
        reply.roomId = roomId;
        reply.sessionId = decision.session.key.sessionId;
        reply.epoch = currentEpoch;
        reply.serverEpoch = serverEpoch_;
        connection.send(reply);
        ++metrics_.joinRejected;
        return;
    }
    if (decision.error != ServerSessionError::Ok) {
        protocol::JoinReply reply;
        reply.result = decision.error == ServerSessionError::SessionFull
            ? protocol::JoinResultCode::SessionFull
            : protocol::JoinResultCode::Rejected;
        reply.roomId = roomId;
        reply.sessionId = protocol::kNullGuid;
        reply.epoch = currentEpoch;
        reply.serverEpoch = serverEpoch_;
        connection.send(reply);
        if (roomOpsDelegated()) {
            // v5.5 走廊：槽位满/被拒仍属可重试，保持连接并由后台继续找房。
            enterCorridor(connection, request.role, clock_());
            if (request.role == protocol::Role::Replica) {
                scheduleRoomPoll(connection.connectionId(), connection.generation(),
                                 request, clock_());
            }
            ++metrics_.joinRejected;
            return;
        }
        connection.close(transport::CloseReason::LocalClose);
        ++metrics_.joinRejected;
        return;
    }

    if (request.role == Role::Replica &&
        !host_.addReplica(roomId, decision.session.key.sessionId)) {
        runtime.registry.evict(roomId, Role::Replica, decision.session.key.sessionId);
        protocol::JoinReply reply;
        reply.result = protocol::JoinResultCode::Rejected;
        reply.roomId = roomId;
        reply.sessionId = decision.session.key.sessionId;
        reply.epoch = currentEpoch;
        reply.serverEpoch = serverEpoch_;
        connection.send(reply);
        if (roomOpsDelegated()) {
            enterCorridor(connection, request.role, clock_());
            scheduleRoomPoll(connection.connectionId(), connection.generation(),
                             request, clock_());
        } else {
            connection.close(transport::CloseReason::LocalClose);
        }
        ++metrics_.joinRejected;
        return;
    }

    ServerSessionKey key{roomId, request.role, decision.session.key.sessionId};
    // v5.9：绑定会话 GUID 由会话登记给出，并记录客户端上报的实例 GUID。
    bindings_[key] = Binding{connection.connectionId(), connection.generation(),
                             decision.session.key.sessionId, request.endpointGuid, request.mac, request.name,
                             connection.peerAddress()};
    // v5.5：走廊会话成功进房，转正绑定并离开走廊。
    leaveCorridor(connection.connectionId());
    // v5.6：槽位由管家在本次 enter 中分配；房间层只做计数与展示，不参与心跳判定。
    const std::uint8_t assignedSlot = outcome.slot != protocol::kUnassignedSlot
        ? outcome.slot
        : decision.session.slot;
    if (assignedSlot != protocol::kUnassignedSlot) {
        (void)runtime.registry.setSlot(roomId, request.role, key.sessionId, assignedSlot);
    }
    connection.bindIdentity(key.roomId, key.role, key.sessionId, assignedSlot);
    if (key.role == Role::Replica) {
        runtime.heartbeat.onSessionOnline(key.sessionId);
    }
    ++metrics_.joins;

    protocol::JoinReply reply;
    reply.result = protocol::JoinResultCode::Ok;
    reply.roomId = key.roomId;
    reply.sessionId = key.sessionId;
    reply.slot = assignedSlot;
    reply.token = decision.token;
    reply.epoch = currentEpoch;
    reply.serverEpoch = serverEpoch_;
    if (connection.send(reply) == transport::SendStatus::Closed) {
        return;
    }
    sendSnapshot(connection, key.roomId, false);
    host_.onSessionBound(key.roomId, key.role, key.sessionId, request.endpointGuid);
}

void ServerSessionService::handleResume(transport::Connection& connection,
                                  const protocol::ResumeRequest& request)
{
    if (connection.authenticated()) {
        connection.close(transport::CloseReason::ProtocolError);
        return;
    }

    const Epoch currentEpoch = host_.epoch(request.auth.roomId);
    if (!host_.isLeader(request.auth.roomId) || request.epoch > currentEpoch) {
        protocol::ResumeReply reply;
        reply.result = protocol::JoinResultCode::NotLeader;
        reply.roomId = request.auth.roomId;
        reply.sessionId = request.auth.sessionId;
        reply.epoch = currentEpoch;
        connection.send(reply);
        connection.close(transport::CloseReason::LocalClose);
        ++metrics_.resumeRejected;
        return;
    }

    const ServerSessionKey key{request.auth.roomId, request.auth.role, request.auth.sessionId};
    // 会话层全局在线上限：只有恢复一个未占用的会话才等价于新增在线。
    if (bindings_.find(key) == bindings_.end() &&
        bindings_.size() >= config_.maxTotalMembers) {
        protocol::ResumeReply reply;
        reply.result = protocol::JoinResultCode::SessionFull;
        reply.roomId = request.auth.roomId;
        reply.sessionId = request.auth.sessionId;
        reply.epoch = currentEpoch;
        connection.send(reply);
        connection.close(transport::CloseReason::LocalClose);
        ++metrics_.resumeRejected;
        return;
    }

    RoomRuntime& runtime = roomFor(request.auth.roomId);
    ServerResumeDecision decision = runtime.registry.resume(
        request, connection.generation(), clock_());
    if (decision.error != ServerSessionError::Ok) {
        protocol::ResumeReply reply;
        reply.result = decision.error == ServerSessionError::TokenInvalid
            ? protocol::JoinResultCode::TokenInvalid
            : protocol::JoinResultCode::ResumeRequired;
        reply.roomId = request.auth.roomId;
        reply.sessionId = request.auth.sessionId;
        reply.epoch = currentEpoch;
        connection.send(reply);
        connection.close(transport::CloseReason::LocalClose);
        ++metrics_.resumeRejected;
        return;
    }

    if (request.auth.role == Role::Replica &&
        !host_.addReplica(key.roomId, key.sessionId)) {
        runtime.registry.evict(key.roomId, Role::Replica, key.sessionId);
        protocol::ResumeReply reply;
        reply.result = protocol::JoinResultCode::Rejected;
        reply.roomId = key.roomId;
        reply.sessionId = key.sessionId;
        reply.epoch = currentEpoch;
        connection.send(reply);
        connection.close(transport::CloseReason::LocalClose);
        ++metrics_.resumeRejected;
        return;
    }

    std::uint64_t replacedConnectionId = 0;
    const auto previous = bindings_.find(key);
    if (previous != bindings_.end() &&
        previous->second.connectionId != connection.connectionId()) {
        replacedConnectionId = previous->second.connectionId;
    }

    // v5.9：Resume 直接沿用会话 GUID；仅补端实例 GUID。
    protocol::Guid endpointGuid{};
    if (previous != bindings_.end()) {
        endpointGuid = previous->second.endpointGuid;
    }
    bindings_[key] = Binding{connection.connectionId(), connection.generation(),
                             key.sessionId, endpointGuid,
                             decision.session.mac, decision.session.name};
    // v5.6：Resume 复用登记中的槽位（会话未重建，槽位不变）。
    const std::uint8_t resumedSlot = decision.session.slot;
    connection.bindIdentity(key.roomId, key.role, key.sessionId, resumedSlot);
    if (key.role == Role::Replica) {
        runtime.heartbeat.onSessionOnline(key.sessionId);
    }
    ++metrics_.resumes;

    // v5.5 生命周期命令：恢复成功后同样经目录队列把会话绑定交给房间管家，
    // 与 completeJoin 的最终绑定口径一致；会话层不直接操作房间管家。
    // 队列未注入时保持旧路径（不提交）。
    if (roomOpsDelegated()) {
        (void)commandQueue_->enter(key.roomId, key.role, key.sessionId,
                                   connection.connectionId(), connection.generation(),
                                   {});
    }

    const protocol::RoomSnapshot snapshot = host_.snapshot(key.roomId);
    protocol::ResumeReply reply;
    reply.result = protocol::JoinResultCode::Ok;
    reply.roomId = key.roomId;
    reply.sessionId = key.sessionId;
    reply.slot = resumedSlot;
    reply.token = request.auth.token;
    reply.epoch = snapshot.epoch == 0 ? currentEpoch : snapshot.epoch;
    reply.controlRev = snapshot.controlRev;
    reply.playbackId = snapshot.playbackId;
    reply.phase = snapshot.phase;

    if (replacedConnectionId != 0) {
        const auto old = connections_.find(replacedConnectionId);
        if (old != connections_.end()) {
            old->second->close(transport::CloseReason::ReplacedByNewConnection);
        }
    }

    if (connection.send(reply) == transport::SendStatus::Closed) {
        return;
    }
    sendSnapshot(connection, key.roomId, false);
    host_.onSessionBound(key.roomId, key.role, key.sessionId, endpointGuid);
}

void ServerSessionService::handleLeave(transport::Connection& connection,
                                 const protocol::LeaveRequest& request)
{
    const transport::ConnectionIdentity& identity = connection.identity();
    if (!identity.authenticated ||
        request.auth.roomId != identity.roomId ||
        request.auth.role != identity.role ||
        request.auth.sessionId != identity.sessionId) {
        sendUnauthorized(connection);
        return;
    }

    if (roomAdmission_ != nullptr && commandQueue_ == nullptr) {
        // 错配态：准入已交给 Catalog，但生命周期命令队列未注入。
        // 与进房/切房同口径硬拒绝，禁止回退旧 leave 路径（否则会在两套房间
        // 真相之间产生不一致）。本次出房不生效，连接与当前房间归属保持不变。
        protocol::ErrorReply reply;
        reply.code = protocol::ErrorCode::Unavailable;
        reply.retryable = false;
        reply.message = "room lifecycle queue unavailable";
        connection.send(reply);
        return;
    }

    RoomRuntime& runtime = roomFor(identity.roomId);
    const ServerSessionError error = runtime.registry.leave(request, connection.generation());
    protocol::LeaveReply reply;
    switch (error) {
    case ServerSessionError::Ok:
        // v5.5 生命周期命令：只有在鉴权通过且本层出房成功后才把释放作业提交给
        // Catalog（房间本身保留）。未认证/无效请求不得触发房间管家释放。
        if (roomOpsDelegated()) {
            (void)commandQueue_->leave(identity.roomId, identity.role, identity.sessionId,
                                       connection.connectionId(), connection.generation(),
                                       {});
        }
        if (identity.role == Role::Replica) {
            // 主动退出（含切房）：立即摘成员/掩码并广播；不适用 90 秒离线保留。
            host_.removeReplica(identity.roomId, identity.sessionId);
            const auto room = rooms_.find(identity.roomId);
            if (room != rooms_.end()) {
                room->second->heartbeat.onSessionRemoved(identity.sessionId);
            }
        } else {
            // 主播主动退出：房间回 Idle、清播放状态，并向旧房分播广播 Idle 快照。
            host_.onSessionClosed(identity.roomId, identity.role, identity.sessionId);
        }
        bindings_.erase(ServerSessionKey{identity.roomId, identity.role, identity.sessionId});
        reply.result = protocol::LeaveResultCode::Ok;
        ++metrics_.leaves;
        break;
    case ServerSessionError::TokenInvalid:
    case ServerSessionError::InvalidRequest:
        reply.result = protocol::LeaveResultCode::TokenInvalid;
        break;
    default:
        reply.result = protocol::LeaveResultCode::NotFound;
        break;
    }
    connection.send(reply);
    if (roomOpsDelegated() && reply.result == protocol::LeaveResultCode::Ok) {
        // v5.5 走廊：主动离房不关连接，会话转入无房间归属状态，可重新进房。
        enterCorridor(connection, identity.role, clock_());
        return;
    }
    connection.close(transport::CloseReason::LocalClose);
}

void ServerSessionService::handleHeartbeat(transport::Connection& connection,
                                     const protocol::HeartbeatReply& reply)
{
    const transport::ConnectionIdentity& identity = connection.identity();
    if (!identity.authenticated ||
        (identity.role != Role::Replica && identity.role != Role::Host)) {
        connection.close(transport::CloseReason::ProtocolError);
        return;
    }
    if (identity.role == Role::Host) {
        // 主播心跳：逐连接单播，只校验轮次，不再依赖任何位。
        const MonoUs now = clock_();
        RoomRuntime& runtime = roomFor(identity.roomId);
        runtime.hostLiveness.deadlineUs = 0;
        runtime.hostLiveness.missed = 0;
        runtime.hostLiveness.nextQueryAtUs = now + config_.heartbeat.roundIntervalUs;
        runtime.registry.touchHeartbeat(
            ServerSessionKey{identity.roomId, identity.role, identity.sessionId}, now);
        ++metrics_.heartbeatReplies;
        return;
    }

    RoomRuntime& runtime = roomFor(identity.roomId);
    // v5.6：按连接绑定的会话 id 判定，禁止代答其他分播。
    if (runtime.heartbeat.onReply(identity.sessionId, reply)) {
        ++metrics_.heartbeatReplies;
    }
    runtime.registry.touchHeartbeat(
        ServerSessionKey{identity.roomId, identity.role, identity.sessionId}, clock_());
}

void ServerSessionService::handleClockSync(transport::Connection& connection,
                                     const protocol::ClockSyncRequest& request)
{
    if (!connection.authenticated()) {
        connection.close(transport::CloseReason::ProtocolError);
        return;
    }
    protocol::ClockSyncReply reply;
    reply.t0 = request.t0;
    reply.t1 = clock_();
    reply.t2 = reply.t1;
    connection.send(reply);
}

void ServerSessionService::handleTimecode(transport::Connection& connection,
                                    const protocol::Timecode& timecode)
{
    const transport::ConnectionIdentity& identity = connection.identity();
    if (!identity.authenticated ||
        (identity.role != Role::Host && identity.role != Role::Replica)) {
        connection.close(transport::CloseReason::ProtocolError);
        return;
    }

    const auto room = rooms_.find(identity.roomId);
    if (room == rooms_.end()) {
        connection.close(transport::CloseReason::ProtocolError);
        return;
    }
    room->second->registry.touch(
        ServerSessionKey{identity.roomId, identity.role, identity.sessionId}, clock_());

    const protocol::Message message = timecode;
    host_.onSessionMessage(identity.roomId, identity.role, identity.sessionId, message);
}

transport::Connection* ServerSessionService::boundConnection(RoomId roomId,
                                                       Role role,
                                                       Guid sessionId) const
{
    const auto binding = bindings_.find(ServerSessionKey{roomId, role, sessionId});
    if (binding == bindings_.end()) {
        return nullptr;
    }
    const auto connection = connections_.find(binding->second.connectionId);
    if (connection == connections_.end()) {
        return nullptr;
    }
    transport::Connection* raw = connection->second.get();
    if (raw->generation() != binding->second.generation) {
        return nullptr;
    }
    if (raw->state() != transport::ConnectionState::Open || !raw->authenticated()) {
        return nullptr;
    }
    return raw;
}

bool ServerSessionService::sendToSession(RoomId roomId,
                                   Role role,
                                   Guid sessionId,
                                   const protocol::Message& message)
{
    transport::Connection* connection = boundConnection(roomId, role, sessionId);
    if (connection == nullptr) {
        return false;
    }
    const bool sent =
        connection->send(message) == transport::SendStatus::Sent;
    if (sent) {
        // R-24/D1：仅 Follow 的 Prepare 由会话层登记重问计数与截止点。
        if (const auto* prepare = std::get_if<protocol::Prepare>(&message);
            prepare != nullptr && prepare->syncStrictness == 0) {
            noteLoadPrepare(*connection, roomId, role, sessionId, *prepare);
        }
    }
    return sent;
}

void ServerSessionService::noteLoadPrepare(transport::Connection& connection,
                                           RoomId roomId,
                                           Role role,
                                           Guid sessionId,
                                           const protocol::Prepare& prepare)
{
    LoadRetry retry;
    retry.connectionId = connection.connectionId();
    retry.generation = connection.generation();
    retry.roomId = roomId;
    retry.role = role;
    retry.sessionId = sessionId;
    retry.prepare = prepare;
    retry.asks = 1;
    retry.dueMonoUs = (clock_ ? clock_() : 0) + config_.followLoadRetryIntervalUs;
    loadRetries_[retry.connectionId] = retry;
}

void ServerSessionService::clearLoadRetry(std::uint64_t connectionId)
{
    loadRetries_.erase(connectionId);
}

void ServerSessionService::clearLoadRetryIfRound(std::uint64_t connectionId,
                                                 protocol::Epoch epoch,
                                                 protocol::PlaybackId playbackId)
{
    const auto it = loadRetries_.find(connectionId);
    if (it == loadRetries_.end()) {
        return;
    }
    // 旧轮次回执作废：轮次不一致不改变新一轮的重问计数与截止点。
    if (it->second.prepare.epoch != epoch ||
        it->second.prepare.playbackId != playbackId) {
        return;
    }
    loadRetries_.erase(it);
}

void ServerSessionService::drainLoadRetries(protocol::MonoUs nowMonoUs)
{
    if (config_.followLoadRetryIntervalUs == 0 || config_.followLoadMaxAsks == 0) {
        return;
    }
    for (auto it = loadRetries_.begin(); it != loadRetries_.end();) {
        LoadRetry& retry = it->second;
        if (nowMonoUs < retry.dueMonoUs) {
            ++it;
            continue;
        }
        const auto connection = connections_.find(retry.connectionId);
        if (connection == connections_.end() ||
            connection->second->generation() != retry.generation ||
            connection->second->state() == transport::ConnectionState::Closed) {
            it = loadRetries_.erase(it);
            continue;
        }
        if (retry.asks >= config_.followLoadMaxAsks) {
            const LoadRetry kick = retry;
            it = loadRetries_.erase(it);
            (void)kickSession(kick.roomId, kick.role, kick.sessionId);
            continue;
        }
        (void)connection->second->send(retry.prepare);
        ++retry.asks;
        retry.dueMonoUs += config_.followLoadRetryIntervalUs;
        ++it;
    }
}

bool ServerSessionService::setPortVolume(RoomId roomId,
                                   Role role,
                                   Guid sessionId,
                                   std::uint8_t volume,
                                   bool muted)
{
    transport::Connection* connection = boundConnection(roomId, role, sessionId);
    if (connection == nullptr) {
        return false;
    }
    // 旧版本客户端不认识 0x002A，收到会按协议错误断开：必须按 minor 门限拦截。
    if (connection->peerVersionMinor() < protocol::kPortVolumeMinMinor) {
        return false;
    }
    protocol::SetPortVolume message;
    message.volume = volume > protocol::kMaxVolume ? protocol::kMaxVolume : volume;
    message.muted = muted;
    return connection->send(message) == transport::SendStatus::Sent;
}

bool ServerSessionService::resetLightingToInitialState(RoomId roomId,
                                                 Role role,
                                                 Guid sessionId)
{
    transport::Connection* connection = boundConnection(roomId, role, sessionId);
    if (connection == nullptr) {
        return false;
    }
    // 旧版本客户端不认识 0x002E，收到会按协议错误断开：必须按 minor 门限拦截。
    if (connection->peerVersionMinor() < protocol::kLightingResetMinMinor) {
        return false;
    }
    protocol::LightingResetToInitialState message;
    return connection->send(message) == transport::SendStatus::Sent;
}

bool ServerSessionService::sendSnapshotToSession(RoomId roomId,
                                           Role role,
                                           Guid sessionId,
                                           const protocol::RoomSnapshot& snapshot,
                                           bool supersedePending)
{
    transport::Connection* connection = boundConnection(roomId, role, sessionId);
    return connection != nullptr &&
        connection->sendSnapshot(snapshot, supersedePending) == transport::SendStatus::Sent;
}

std::size_t ServerSessionService::broadcastToRoom(RoomId roomId,
                                            const protocol::Message& message,
                                            bool includeHost)
{
    std::vector<transport::Connection*> targets;
    for (const auto& entry : bindings_) {
        if (entry.first.roomId != roomId) {
            continue;
        }
        if (!includeHost && entry.first.role == Role::Host) {
            continue;
        }
        transport::Connection* connection =
            boundConnection(entry.first.roomId, entry.first.role, entry.first.sessionId);
        if (connection != nullptr) {
            targets.push_back(connection);
        }
    }

    std::size_t sent = 0;
    for (transport::Connection* connection : targets) {
        if (connection->state() == transport::ConnectionState::Open &&
            connection->send(message) == transport::SendStatus::Sent) {
            ++sent;
        }
    }
    return sent;
}

std::size_t ServerSessionService::broadcastTimecode(RoomId roomId,
                                              const protocol::Timecode& timecode)
{
    std::vector<transport::Connection*> targets;
    for (const auto& entry : bindings_) {
        if (entry.first.roomId != roomId || entry.first.role != Role::Replica) {
            continue;
        }
        transport::Connection* connection =
            boundConnection(entry.first.roomId, entry.first.role, entry.first.sessionId);
        if (connection != nullptr) {
            targets.push_back(connection);
        }
    }

    std::size_t sent = 0;
    for (transport::Connection* connection : targets) {
        if (connection->state() == transport::ConnectionState::Open &&
            connection->sendTimecode(timecode) == transport::SendStatus::Sent) {
            ++sent;
        }
    }
    return sent;
}

bool ServerSessionService::authenticateMessage(transport::Connection& connection,
                                         const Message& message)
{
    const protocol::AuthBlock* auth = authOf(message);
    const transport::ConnectionIdentity& identity = connection.identity();
    if (auth == nullptr || !identity.authenticated) {
        sendUnauthorized(connection);
        return false;
    }
    if (auth->roomId != identity.roomId || auth->role != identity.role ||
        auth->sessionId != identity.sessionId) {
        sendUnauthorized(connection);
        return false;
    }
    const auto room = rooms_.find(identity.roomId);
    if (room == rooms_.end()) {
        sendUnauthorized(connection);
        return false;
    }
    const ServerSessionError status = room->second->registry.authenticate(
        *auth, connection.generation());
    if (status != ServerSessionError::Ok) {
        sendUnauthorized(connection);
        return false;
    }
    room->second->registry.touch(
        ServerSessionKey{identity.roomId, identity.role, identity.sessionId}, clock_());
    return true;
}

void ServerSessionService::sendUnauthorized(transport::Connection& connection)
{
    protocol::ErrorReply reply;
    reply.code = protocol::ErrorCode::Unauthorized;
    reply.retryable = false;
    reply.message = "session authentication failed";
    connection.send(reply);
    connection.close(transport::CloseReason::LocalClose);
}

void ServerSessionService::sendSnapshot(transport::Connection& connection,
                                  RoomId roomId,
                                  bool supersede)
{
    const protocol::RoomSnapshot snapshot = host_.snapshot(roomId);
    if (snapshot.epoch == 0) {
        return;
    }
    connection.sendSnapshot(snapshot, supersede);
}

void ServerSessionService::onClosed(transport::Connection& connection,
                              transport::CloseReason reason)
{
    clearLoadRetry(connection.connectionId());
    if (reason == transport::CloseReason::QueueOverflow) {
        ++metrics_.slowConnectionCloses;
    }

    const transport::ConnectionIdentity& identity = connection.identity();
    if (!identity.authenticated) {
        return;
    }
    // v5.5：走廊会话断线只需摘除走廊记录，不影响任何房间。
    leaveCorridor(connection.connectionId());

    const ServerSessionKey key{identity.roomId, identity.role, identity.sessionId};
    const auto binding = bindings_.find(key);
    if (binding == bindings_.end()) {
        return;
    }
    if (binding->second.connectionId != connection.connectionId() ||
        binding->second.generation != connection.generation()) {
        ++metrics_.staleConnectionEvents;
        return;
    }

    const std::uint64_t closedGeneration = binding->second.generation;
    if (roomAdmission_ != nullptr) {
        // 新路径：断线只入本层异常队列，由 drainAbnormal 按序做本层事务
        // （事件上报、清归属/登记、关闭连接），不在回调里同步做重活或改房内状态。
        AbnormalEvent event;
        event.kind = AbnormalKind::ConnectionClosed;
        event.roomId = identity.roomId;
        event.role = identity.role;
        event.sessionId = identity.sessionId;
        event.generation = closedGeneration;
        event.connectionId = connection.connectionId();
        enqueueAbnormal(event);
        return;
    }
    bindings_.erase(binding);
    // v5.5 推送：断线事件带代际先推给房间管理者（事件优先于后续查询）。
    pushRoomEvent(identity.roomId, identity.role, identity.sessionId,
                  closedGeneration, ServerRoomSessionEventReason::Disconnected, clock_());
    host_.onSessionClosed(identity.roomId, identity.role, identity.sessionId);
    const auto room = rooms_.find(identity.roomId);
    if (room != rooms_.end()) {
        // 不再保留 90 秒离线兜底：连接断开即视为离开，会话立即清除。
        room->second->registry.evict(identity.roomId,
                                     identity.role,
                                     identity.sessionId);
        if (identity.role == Role::Replica) {
            room->second->heartbeat.onSessionRemoved(identity.sessionId);
            // 掉线分播必须立即离开成员/Ready 掩码；离线记录只为同 mac 恢复保留。
            host_.removeReplica(identity.roomId, identity.sessionId);
        }
    }
}

void ServerSessionService::onQueueHighWatermark(transport::Connection&)
{
    ++metrics_.queueHighWatermarkEvents;
}

void ServerSessionService::onQueueRejected(transport::Connection&)
{
    ++metrics_.queueRejected;
}

std::vector<Guid> ServerSessionService::RoomSink::activeSessions() const
{
    // v5.6：逐会话在线集合（该房分播），由连接绑定与连接状态实时判定。
    std::vector<Guid> ids;
    for (const auto& entry : service.bindings_) {
        const ServerSessionKey& key = entry.first;
        if (key.roomId != roomId || key.role != Role::Replica) {
            continue;
        }
        const auto connection = service.connections_.find(entry.second.connectionId);
        if (connection == service.connections_.end()) {
            continue;
        }
        if (connection->second->state() != transport::ConnectionState::Open ||
            !connection->second->authenticated()) {
            continue;
        }
        ids.push_back(key.sessionId);
    }
    return ids;
}

void ServerSessionService::sendHeartbeat(RoomId roomId,
                                   std::uint32_t roundId,
                                   const std::vector<Guid>& targets)
{
    ++metrics_.heartbeatRounds;
    if (targets.empty()) {
        return;
    }

    protocol::HeartbeatQuery query;
    query.roundId = roundId;
    for (const Guid sessionId : targets) {
        const ServerSessionKey key{roomId, Role::Replica, sessionId};
        const auto binding = bindings_.find(key);
        if (binding == bindings_.end()) {
            continue;
        }
        const auto connection = connections_.find(binding->second.connectionId);
        if (connection == connections_.end()) {
            continue;
        }
        if (connection->second->state() == transport::ConnectionState::Open) {
            connection->second->send(query);
        }
    }
}

void ServerSessionService::sendHeartbeatToHost(RoomId roomId, std::uint32_t roundId)
{
    RoomRuntime& runtime = roomFor(roomId);
    const ServerSessionRecord* host = runtime.registry.findHost(roomId);
    if (host == nullptr) {
        return;
    }
    const auto binding =
        bindings_.find(ServerSessionKey{roomId, Role::Host, host->key.sessionId});
    if (binding == bindings_.end()) {
        return;
    }
    const auto connection = connections_.find(binding->second.connectionId);
    if (connection == connections_.end()) {
        return;
    }
    if (connection->second->state() != transport::ConnectionState::Open) {
        return;
    }
    protocol::HeartbeatQuery query;
    query.roundId = roundId;
    connection->second->send(query);
}

bool ServerSessionService::revokeReplica(RoomId roomId, Guid sessionId)
{
    return kickSession(roomId, Role::Replica, sessionId);
}

bool ServerSessionService::kickSession(RoomId roomId, Role role, Guid sessionId)
{
    const ServerSessionKey key{roomId, role, sessionId};
    const auto binding = bindings_.find(key);
    if (binding == bindings_.end()) {
        return false;
    }
    const std::uint64_t connectionId = binding->second.connectionId;
    const auto connection = connections_.find(connectionId);

    // R-25：9 秒无回执是会话级“判离线”，由会话层统一处理。
    // 先完成会话层关闭，再经 host_.onSessionClosed 走 房间层→管家 删除房内数据；
    // 起播收口只做房内除名，不走这里，因此不会重复关闭或重复计数。

    // 先发踢出通知再关连接：新客户端据此重连但不自动进房；
    // 旧客户端不认识 0x002D，按 minor 门限跳过，只感受到普通断开。
    if (connection != connections_.end() &&
        connection->second->peerVersionMinor() >= protocol::kSessionKickedMinMinor) {
        protocol::SessionKicked notice;
        connection->second->send(notice);
    }

    bindings_.erase(binding);
    const auto room = rooms_.find(roomId);
    if (room != rooms_.end()) {
        room->second->registry.evict(roomId, role, sessionId);
        if (role == Role::Replica) {
            room->second->heartbeat.onSessionRemoved(sessionId);
            host_.removeReplica(roomId, sessionId);
        }
    }
    // 主播离开的回调会清空房间播放状态（回到 Idle）；分播则关闭其文件通道会话。
    host_.onSessionClosed(roomId, role, sessionId);
    ++metrics_.evictions;

    if (connection != connections_.end()) {
        connection->second->close(transport::CloseReason::LocalClose);
    }
    return true;
}

std::size_t ServerSessionService::dismissRoomReplicas(RoomId roomId, std::uint8_t reason)
{
    std::vector<Guid> replicaIds;
    for (const ServerSessionInfo& info : sessions(roomId)) {
        if (info.role == Role::Replica) {
            replicaIds.push_back(info.sessionId);
        }
    }

    std::size_t dismissed = 0;
    for (const Guid sessionId : replicaIds) {
        const ServerSessionKey key{roomId, Role::Replica, sessionId};
        const auto binding = bindings_.find(key);
        if (roomAdmission_ != nullptr) {
            // Catalog 接管踢人归属：批量解散也只上报事件，不重复发起房内收尾。
            if (binding != bindings_.end()) {
                pushRoomEvent(roomId, Role::Replica, sessionId,
                              binding->second.generation,
                              ServerRoomSessionEventReason::Disconnected, clock_());
                ++dismissed;
            }
            continue;
        }
        if (binding != bindings_.end()) {
            const auto connection = connections_.find(binding->second.connectionId);
            if (connection != connections_.end() &&
                connection->second->peerVersionMinor() >= protocol::kSessionKickedMinMinor) {
                protocol::SessionKicked notice;
                notice.reason = reason;
                connection->second->send(notice);
            }
            bindings_.erase(binding);
            if (connection != connections_.end()) {
                connection->second->close(transport::CloseReason::LocalClose);
            }
        }

        const auto room = rooms_.find(roomId);
        if (room != rooms_.end()) {
            room->second->registry.evict(roomId, Role::Replica, sessionId);
            room->second->heartbeat.onSessionRemoved(sessionId);
        }
        // 文件通道会话与房间成员一次性收尾（不保留 90 秒离线记录）。
        host_.onSessionClosed(roomId, Role::Replica, sessionId);
        host_.removeReplica(roomId, sessionId);
        ++dismissed;
        ++metrics_.evictions;
    }
    return dismissed;
}

void ServerSessionService::onRoomSessionKick(const ServerRoomSessionEvent& event)
{
    // 房内绑定释放与镜像复位已由 Catalog 完成；这里只做会话层收尾。
    const ServerSessionKey key{event.roomId, event.role, event.sessionId};
    const auto binding = bindings_.find(key);
    if (binding != bindings_.end()) {
        // 旧事件不误伤重建后的新绑定。
        if (event.generation != 0 && binding->second.generation != 0 &&
            event.generation != binding->second.generation) {
            return;
        }
        const std::uint64_t connectionId = binding->second.connectionId;
        protocol::JoinRequest pollRequest;
        pollRequest.roomId = event.roomId;
        pollRequest.role = event.role;
        pollRequest.mac = binding->second.mac;
        pollRequest.name = binding->second.name;
        pollRequest.endpointGuid = binding->second.endpointGuid;
        const auto connection = connections_.find(connectionId);
        if (connection != connections_.end() &&
            connection->second->peerVersionMinor() >= protocol::kSessionKickedMinMinor) {
            protocol::SessionKicked notice;
            // 2 = 房间解散（主播离开）：分播允许 3 秒后重新轮询房间并请求进入。
            // 1 = 管理员踢出：仍不得自动回房。
            if (event.role == protocol::Role::Replica) {
                notice.reason = 2;
            }
            connection->second->send(notice);
        }
        bindings_.erase(binding);
        if (connection != connections_.end()) {
            // D3：踢房不等于断线。被踢出的分播保留连接，请求进会话层队列轮询；
            // 仅主播被踢、或分播心跳超时（真实断线）才关闭连接。
            const bool pollAfterKick =
                event.role == Role::Replica &&
                event.reason != ServerRoomSessionEventReason::HeartbeatTimeout;
            if (pollAfterKick) {
                enterCorridor(*connection->second, event.role, clock_());
                scheduleRoomPoll(connection->second->connectionId(),
                                 connection->second->generation(),
                                 pollRequest,
                                 clock_());
            } else {
                connection->second->close(
                    event.reason == ServerRoomSessionEventReason::HeartbeatTimeout
                        ? transport::CloseReason::HeartbeatTimeout
                        : transport::CloseReason::LocalClose);
            }
        }
    }
    // 会话层自己的存活/成员视图。
    const auto room = rooms_.find(event.roomId);
    if (room != rooms_.end()) {
        room->second->registry.evict(event.roomId, event.role, event.sessionId);
        if (event.role == Role::Replica) {
            room->second->heartbeat.onSessionRemoved(event.sessionId);
        }
    }
    if (event.role == Role::Replica) {
        host_.removeReplica(event.roomId, event.sessionId);
    }
    host_.onSessionClosed(event.roomId, event.role, event.sessionId);
    ++metrics_.evictions;
}

void ServerSessionService::evictReplica(RoomId roomId, Guid sessionId)
{
    const auto room = rooms_.find(roomId);
    if (room == rooms_.end()) {
        return;
    }
    const ServerSessionKey timedOutKey{roomId, Role::Replica, sessionId};
    const auto timedOutBinding = bindings_.find(timedOutKey);
    const std::uint64_t timedOutGeneration =
        timedOutBinding != bindings_.end() ? timedOutBinding->second.generation : 0;
    if (roomAdmission_ != nullptr) {
        // 新路径：心跳超时只入本层异常队列，由 drainAbnormal 统一上报并清本层事务。
        AbnormalEvent event;
        event.kind = AbnormalKind::HeartbeatTimeout;
        event.roomId = roomId;
        event.role = Role::Replica;
        event.sessionId = sessionId;
        event.generation = timedOutGeneration;
        event.connectionId =
            timedOutBinding != bindings_.end() ? timedOutBinding->second.connectionId : 0;
        enqueueAbnormal(event);
        return;
    }
    reportSessionTimeout(roomId, Role::Replica, sessionId, timedOutGeneration, clock_());
    room->second->registry.evict(roomId, Role::Replica, sessionId);
    // 文件通道会话一并收尾；成员摘除会触发房间快照广播。
    host_.onSessionClosed(roomId, Role::Replica, sessionId);
    host_.removeReplica(roomId, sessionId);
    ++metrics_.evictions;

    const ServerSessionKey key{roomId, Role::Replica, sessionId};
    const auto binding = bindings_.find(key);
    if (binding == bindings_.end()) {
        return;
    }
    const std::uint64_t connectionId = binding->second.connectionId;
    bindings_.erase(binding);
    const auto connection = connections_.find(connectionId);
    if (connection != connections_.end()) {
        connection->second->close(transport::CloseReason::HeartbeatTimeout);
    }
}

void ServerSessionService::recordHeartbeatRound(std::size_t missingCount)
{
    metrics_.heartbeatMisses += static_cast<std::uint64_t>(missingCount);
}

void ServerSessionService::RoomSink::onHeartbeatQuery(std::uint32_t roundId,
                                                const std::vector<Guid>& targets)
{
    service.sendHeartbeat(roomId, roundId, targets);
}

void ServerSessionService::RoomSink::evictSession(const Guid& sessionId)
{
    service.evictReplica(roomId, sessionId);
}

void ServerSessionService::RoomSink::onHeartbeatRoundFinished(
    std::uint32_t roundId,
    const std::vector<Guid>& expected,
    const std::vector<Guid>& received,
    const std::vector<Guid>& missing)
{
    (void)roundId;
    (void)expected;
    (void)received;
    service.recordHeartbeatRound(missing.size());
}

bool ServerSessionService::sessionOnline(const ServerSessionKey& key) const
{
    const auto binding = bindings_.find(key);
    if (binding == bindings_.end()) {
        return false;
    }
    const auto connection = connections_.find(binding->second.connectionId);
    if (connection == connections_.end()) {
        return false;
    }
    return connection->second->state() == transport::ConnectionState::Open &&
           connection->second->authenticated();
}

void ServerSessionService::pushRoomEvent(RoomId roomId,
                                   Role role,
                                   Guid sessionId,
                                   std::uint64_t generation,
                                   ServerRoomSessionEventReason reason,
                                   protocol::MonoUs atMonoUs)
{
    if (roomEventSink_ == nullptr) {
        return;
    }
    ServerRoomSessionEvent event;
    event.roomId = roomId;
    event.role = role;
    event.sessionId = sessionId;
    event.generation = generation;
    event.reason = reason;
    event.atMonoUs = atMonoUs;
    roomEventSink_->onServerRoomSessionEvent(event);
}

protocol::MonoUs ServerSessionService::nowMonoUs() const
{
    return clock_();
}

bool ServerSessionService::querySession(RoomId roomId,
                                  Role role,
                                  Guid sessionId,
                                  ServerSessionLiveness& out) const
{
    out = ServerSessionLiveness{};
    out.roomId = roomId;
    out.role = role;
    out.sessionId = sessionId;
    const auto room = rooms_.find(roomId);
    if (room == rooms_.end()) {
        return false;
    }
    const ServerSessionRecord* record = room->second->registry.find(roomId, role, sessionId);
    if (record == nullptr) {
        return false;
    }
    out.generation = record->generation;
    out.online = sessionOnline(ServerSessionKey{roomId, role, sessionId});
    out.hasActivity = record->lastSeenMonoUs != 0;
    out.lastActivityMonoUs = record->lastSeenMonoUs;
    out.hasHeartbeat = record->lastHeartbeatMonoUs != 0;
    out.lastHeartbeatMonoUs = record->lastHeartbeatMonoUs;
    return true;
}

std::vector<ServerSessionLiveness> ServerSessionService::queryRoom(RoomId roomId) const
{
    std::vector<ServerSessionLiveness> result;
    const auto room = rooms_.find(roomId);
    if (room == rooms_.end()) {
        return result;
    }
    const std::vector<ServerSessionRecord> records = room->second->registry.records(roomId);
    result.reserve(records.size());
    for (const ServerSessionRecord& record : records) {
        ServerSessionLiveness live;
        live.roomId = roomId;
        live.role = record.key.role;
        live.sessionId = record.key.sessionId;
        live.generation = record.generation;
        live.online = sessionOnline(record.key);
        live.hasActivity = record.lastSeenMonoUs != 0;
        live.lastActivityMonoUs = record.lastSeenMonoUs;
        live.hasHeartbeat = record.lastHeartbeatMonoUs != 0;
        live.lastHeartbeatMonoUs = record.lastHeartbeatMonoUs;
        result.push_back(live);
    }
    return result;
}

void ServerSessionService::enterCorridor(transport::Connection& connection,
                                   Role role,
                                   protocol::MonoUs nowMonoUs)
{
    connection.clearIdentity();
    CorridorSession session;
    session.connectionId = connection.connectionId();
    session.role = role;
    session.sinceMonoUs = nowMonoUs;
    corridor_[session.connectionId] = session;
    // 走廊语义：连接保持、心跳/活动继续，但不绑定房间、不登记房间成员、
    // 不接收房间内时间码/控制，也不占任何房间名额。
}

void ServerSessionService::leaveCorridor(std::uint64_t connectionId)
{
    corridor_.erase(connectionId);
}

} // namespace syncplayer::session

