#include "syncplayer/session/ServerSessionRegistry.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <random>
#include <utility>

#include "syncplayer/protocol/WireTypes.h"

namespace syncplayer::session {
namespace {

std::uint64_t splitMix64(std::uint64_t value) noexcept
{
    value += 0x9E3779B97F4A7C15ULL;
    value = (value ^ (value >> 30)) * 0xBF58476D1CE4E5B9ULL;
    value = (value ^ (value >> 27)) * 0x94D049BB133111EBULL;
    return value ^ (value >> 31);
}

std::uint64_t randomSeed() noexcept
{
    static std::atomic<std::uint64_t> counter{0};
    std::random_device device;
    std::uint64_t seed = (static_cast<std::uint64_t>(device()) << 32) ^ device();
    seed ^= static_cast<std::uint64_t>(
        std::chrono::steady_clock::now().time_since_epoch().count());
    seed ^= counter.fetch_add(0x9E3779B97F4A7C15ULL, std::memory_order_relaxed);
    return splitMix64(seed);
}

bool validSessionForRole(Role role, const Guid& sessionId) noexcept
{
    if (role != Role::Host && role != Role::Replica) {
        return false;
    }
    return !protocol::isNullGuid(sessionId);
}

} // namespace

ServerSessionRegistry::ServerSessionRegistry(std::size_t maxReplicas,
                                 std::uint64_t tokenSalt,
                                 std::uint64_t (*tokenGenerator)())
    : maxReplicas_(maxReplicas == 0 ? 5 : maxReplicas)
    , tokenSalt_(tokenSalt == 0 ? randomSeed() : tokenSalt)
    , tokenGenerator_(tokenGenerator)
{
    // 容量由房层（管家）按配置校验；会话身份为 GUID，无 id 空间上限。
}

std::uint64_t ServerSessionRegistry::hashToken(Token token) const noexcept
{
    return splitMix64(token ^ tokenSalt_);
}

Token ServerSessionRegistry::randomToken() const
{
    std::random_device device;
    Token token = (static_cast<Token>(device()) << 32) ^ device();
    token ^= static_cast<Token>(std::chrono::steady_clock::now().time_since_epoch().count());
    return splitMix64(token);
}

bool ServerSessionRegistry::tokenHashExists(std::uint64_t hash) const
{
    for (const auto& entry : sessions_) {
        if (entry.second.tokenHash == hash) {
            return true;
        }
    }
    return false;
}

Token ServerSessionRegistry::makeToken() const
{
    for (int attempt = 0; attempt < 16; ++attempt) {
        Token token = tokenGenerator_ != nullptr ? tokenGenerator_() : randomToken();
        if (token == 0) {
            continue;
        }
        if (!tokenHashExists(hashToken(token))) {
            return token;
        }
    }
    return 0;
}

const ServerSessionRecord* ServerSessionRegistry::findByMac(RoomId roomId,
                                                Role role,
                                                const std::string& mac) const
{
    for (const auto& entry : sessions_) {
        const ServerSessionRecord& record = entry.second;
        if (record.key.roomId == roomId && record.key.role == role && record.mac == mac) {
            return &record;
        }
    }
    return nullptr;
}

ServerJoinDecision ServerSessionRegistry::insertRecord(const protocol::JoinRequest& request,
                                                       Guid sessionId,
                                                       std::uint8_t slot,
                                                       std::uint64_t generation,
                                                       MonoUs nowMonoUs)
{
    ServerJoinDecision decision;
    Token token = makeToken();
    if (token == 0) {
        decision.error = ServerSessionError::InvalidRequest;
        return decision;
    }

    ServerSessionRecord record;
    record.key.roomId = request.roomId;
    record.key.role = request.role;
    record.key.sessionId = sessionId;
    record.slot = slot;
    record.tokenHash = hashToken(token);
    record.mac = request.mac;
    record.name = request.name;
    record.configJson = request.configJson;
    record.generation = generation;
    record.lastSeenMonoUs = nowMonoUs;

    sessions_.emplace(record.key, record);
    decision.error = ServerSessionError::Ok;
    decision.session = std::move(record);
    decision.token = token;
    return decision;
}

ServerJoinDecision ServerSessionRegistry::join(const protocol::JoinRequest& request,
                                   std::uint64_t generation,
                                   MonoUs nowMonoUs)
{
    ServerJoinDecision decision;
    if (request.roomId == 0 || request.mac.empty() ||
        (request.role != Role::Host && request.role != Role::Replica)) {
        decision.error = ServerSessionError::InvalidRequest;
        return decision;
    }

    if (const ServerSessionRecord* existing = findByMac(request.roomId, request.role, request.mac)) {
        // 在线分播允许同 mac 多实例共存（每实例分配独立会话 GUID）；
        // 离线会话或 Host 仍要求 Resume，避免丢失原会话凭证。
        bool onlineReplica = false;
        if (request.role == Role::Replica) {
            for (const auto& entry : sessions_) {
                const ServerSessionRecord& record = entry.second;
                if (record.key.roomId == request.roomId && record.key.role == Role::Replica &&
                    record.mac == request.mac && record.generation != 0) {
                    onlineReplica = true;
                    break;
                }
            }
        }
        if (!onlineReplica) {
            decision.error = ServerSessionError::ResumeRequired;
            decision.resumeRequired = true;
            decision.session = *existing;
            return decision;
        }
    }

    // 主播不再固定身份：同房仅允许一个主播记录。
    if (request.role == Role::Host && findHost(request.roomId) != nullptr) {
        decision.error = ServerSessionError::SessionFull;
        return decision;
    }

    // GUID 直接承担身份，容量仍按房内分播记录数约束。
    if (request.role == Role::Replica && replicaCount(request.roomId) >= maxReplicas_) {
        decision.error = ServerSessionError::SessionFull;
        return decision;
    }

    // v5.9：会话 GUID 直接作为身份，随机生成并保证表内唯一。
    Guid assigned = protocol::newGuid();
    while (find(request.roomId, request.role, assigned) != nullptr) {
        assigned = protocol::newGuid();
    }
    return insertRecord(request, assigned, protocol::kUnassignedSlot, generation, nowMonoUs);
}

ServerJoinDecision ServerSessionRegistry::adopt(const protocol::JoinRequest& request,
                                                const ServerSessionRecord& previous,
                                                std::uint64_t generation,
                                                MonoUs nowMonoUs)
{
    ServerJoinDecision decision;
    if (request.roomId == 0 || request.mac.empty() ||
        (request.role != Role::Host && request.role != Role::Replica)) {
        decision.error = ServerSessionError::InvalidRequest;
        return decision;
    }
    if (request.role == Role::Host && findHost(request.roomId) != nullptr) {
        decision.error = ServerSessionError::SessionFull;
        return decision;
    }
    // 沿用旧会话 GUID。
    return insertRecord(request, previous.key.sessionId, previous.slot, generation, nowMonoUs);
}

ServerJoinDecision ServerSessionRegistry::joinWithId(const protocol::JoinRequest& request,
                                                     const Guid& sessionId,
                                                     std::uint8_t slot,
                                                     std::uint64_t generation,
                                                     MonoUs nowMonoUs)
{
    ServerJoinDecision decision;
    if (request.roomId == 0 || request.mac.empty() || protocol::isNullGuid(sessionId) ||
        (request.role != Role::Host && request.role != Role::Replica)) {
        decision.error = ServerSessionError::InvalidRequest;
        return decision;
    }
    // 主播同 mac 再次 Join（同机第二实例）先要求 Resume，避免重复占用 host 槽位；
    // 分播允许多实例（同机多开），容量由房层判定。
    if (request.role == Role::Host) {
        if (const ServerSessionRecord* existing =
                findByMac(request.roomId, Role::Host, request.mac)) {
            decision.error = ServerSessionError::ResumeRequired;
            decision.resumeRequired = true;
            decision.session = *existing;
            return decision;
        }
    }
    if (request.role == Role::Host && findHost(request.roomId) != nullptr) {
        decision.error = ServerSessionError::SessionFull;
        return decision;
    }
    return insertRecord(request, sessionId, slot, generation, nowMonoUs);
}

bool ServerSessionRegistry::detach(RoomId roomId,
                                   Role role,
                                   const Guid& sessionId,
                                   ServerSessionRecord* out)
{
    const ServerSessionKey key{roomId, role, sessionId};
    const auto entry = sessions_.find(key);
    if (entry == sessions_.end()) {
        return false;
    }
    if (out != nullptr) {
        *out = entry->second;
    }
    sessions_.erase(entry);
    return true;
}

ServerResumeDecision ServerSessionRegistry::resume(const protocol::ResumeRequest& request,
                                       std::uint64_t generation,
                                       MonoUs nowMonoUs)
{
    ServerResumeDecision decision;
    const protocol::AuthBlock& auth = request.auth;
    if (!validSessionForRole(auth.role, auth.sessionId) || auth.roomId == 0 ||
        auth.token == 0) {
        decision.error = ServerSessionError::InvalidRequest;
        return decision;
    }

    ServerSessionKey key{auth.roomId, auth.role, auth.sessionId};
    const auto entry = sessions_.find(key);
    if (entry == sessions_.end()) {
        decision.error = ServerSessionError::NotFound;
        return decision;
    }

    if (entry->second.tokenHash != hashToken(auth.token)) {
        decision.error = ServerSessionError::TokenInvalid;
        return decision;
    }

    decision.previousGeneration = entry->second.generation;
    entry->second.generation = generation;
    entry->second.lastSeenMonoUs = nowMonoUs;

    decision.error = ServerSessionError::Ok;
    decision.session = entry->second;
    decision.token = auth.token;
    return decision;
}

ServerSessionError ServerSessionRegistry::leave(const protocol::LeaveRequest& request,
                                    std::uint64_t generation)
{
    const protocol::AuthBlock& auth = request.auth;
    if (!validSessionForRole(auth.role, auth.sessionId) || auth.roomId == 0 ||
        auth.token == 0) {
        return ServerSessionError::InvalidRequest;
    }

    ServerSessionKey key{auth.roomId, auth.role, auth.sessionId};
    const auto entry = sessions_.find(key);
    if (entry == sessions_.end()) {
        return ServerSessionError::NotFound;
    }
    if (entry->second.tokenHash != hashToken(auth.token)) {
        return ServerSessionError::TokenInvalid;
    }
    if (entry->second.generation != generation) {
        return ServerSessionError::GenerationMismatch;
    }

    sessions_.erase(entry);
    return ServerSessionError::Ok;
}

ServerSessionError ServerSessionRegistry::authenticate(const protocol::AuthBlock& auth,
                                           std::uint64_t generation) const
{
    if (!validSessionForRole(auth.role, auth.sessionId) || auth.roomId == 0 ||
        auth.token == 0) {
        return ServerSessionError::InvalidRequest;
    }

    ServerSessionKey key{auth.roomId, auth.role, auth.sessionId};
    const auto entry = sessions_.find(key);
    if (entry == sessions_.end()) {
        return ServerSessionError::NotFound;
    }
    if (entry->second.tokenHash != hashToken(auth.token)) {
        return ServerSessionError::TokenInvalid;
    }
    if (entry->second.generation != generation) {
        return ServerSessionError::GenerationMismatch;
    }
    return ServerSessionError::Ok;
}

bool ServerSessionRegistry::touch(const ServerSessionKey& key, MonoUs nowMonoUs)
{
    const auto entry = sessions_.find(key);
    if (entry == sessions_.end()) {
        return false;
    }
    entry->second.lastSeenMonoUs = nowMonoUs;
    return true;
}

bool ServerSessionRegistry::touchHeartbeat(const ServerSessionKey& key, MonoUs nowMonoUs)
{
    const auto entry = sessions_.find(key);
    if (entry == sessions_.end()) {
        return false;
    }
    entry->second.lastSeenMonoUs = nowMonoUs;
    entry->second.lastHeartbeatMonoUs = nowMonoUs;
    return true;
}

bool ServerSessionRegistry::setVolumeState(RoomId roomId,
                                     Role role,
                                     const Guid& sessionId,
                                     std::uint8_t volume,
                                     bool muted,
                                     bool markKnown)
{
    const auto entry = sessions_.find(ServerSessionKey{roomId, role, sessionId});
    if (entry == sessions_.end()) {
        return false;
    }
    entry->second.volume = volume > 100 ? 100 : volume;
    entry->second.muted = muted;
    if (markKnown) {
        entry->second.volumeKnown = true;
    }
    return true;
}

bool ServerSessionRegistry::evict(RoomId roomId, Role role, const Guid& sessionId)
{
    ServerSessionKey key{roomId, role, sessionId};
    const auto entry = sessions_.find(key);
    if (entry == sessions_.end()) {
        return false;
    }
    sessions_.erase(entry);
    return true;
}

const ServerSessionRecord* ServerSessionRegistry::find(RoomId roomId,
                                           Role role,
                                           const Guid& sessionId) const
{
    ServerSessionKey key{roomId, role, sessionId};
    const auto entry = sessions_.find(key);
    return entry == sessions_.end() ? nullptr : &entry->second;
}

const ServerSessionRecord* ServerSessionRegistry::findHost(RoomId roomId) const
{
    for (const auto& entry : sessions_) {
        if (entry.second.key.roomId == roomId && entry.second.key.role == Role::Host) {
            return &entry.second;
        }
    }
    return nullptr;
}

std::vector<ServerSessionRecord> ServerSessionRegistry::records(RoomId roomId) const
{
    std::vector<ServerSessionRecord> result;
    for (const auto& entry : sessions_) {
        if (entry.first.roomId == roomId) {
            result.push_back(entry.second);
        }
    }
    std::sort(result.begin(), result.end(), [](const ServerSessionRecord& lhs,
                                               const ServerSessionRecord& rhs) {
        if (lhs.key.role != rhs.key.role) {
            return static_cast<std::uint8_t>(lhs.key.role) <
                   static_cast<std::uint8_t>(rhs.key.role);
        }
        return lhs.key.sessionId < rhs.key.sessionId;
    });
    return result;
}

std::vector<Guid> ServerSessionRegistry::onlineReplicaSessions(RoomId roomId) const
{
    std::vector<Guid> result;
    for (const auto& entry : sessions_) {
        const ServerSessionRecord& record = entry.second;
        if (record.key.roomId == roomId && record.key.role == Role::Replica &&
            record.generation != 0) {
            result.push_back(record.key.sessionId);
        }
    }
    return result;
}

std::vector<Guid> ServerSessionRegistry::memberReplicaSessions(RoomId roomId) const
{
    std::vector<Guid> result;
    for (const auto& entry : sessions_) {
        const ServerSessionRecord& record = entry.second;
        if (record.key.roomId == roomId && record.key.role == Role::Replica) {
            result.push_back(record.key.sessionId);
        }
    }
    return result;
}

bool ServerSessionRegistry::setSlot(RoomId roomId,
                                    Role role,
                                    const Guid& sessionId,
                                    std::uint8_t slot)
{
    const auto entry = sessions_.find(ServerSessionKey{roomId, role, sessionId});
    if (entry == sessions_.end()) {
        return false;
    }
    entry->second.slot = slot;
    return true;
}

std::size_t ServerSessionRegistry::replicaCount(RoomId roomId) const
{
    std::size_t count = 0;
    for (const auto& entry : sessions_) {
        if (entry.second.key.roomId == roomId && entry.second.key.role == Role::Replica) {
            ++count;
        }
    }
    return count;
}

} // namespace syncplayer::session
