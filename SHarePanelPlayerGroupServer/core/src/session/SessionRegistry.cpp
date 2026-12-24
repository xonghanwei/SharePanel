#include "syncplayer/session/SessionRegistry.h"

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

bool validSessionForRole(Role role, SessionId sessionId, bool allowUnassigned) noexcept
{
    if (allowUnassigned && sessionId == protocol::kUnassignedSessionId) {
        return true;
    }
    if (role == Role::Host) {
        return sessionId == 0;
    }
    if (role == Role::Replica) {
        return sessionId <= protocol::kMaxReplicaSessionId;
    }
    return false;
}

} // namespace

SessionRegistry::SessionRegistry(std::size_t maxReplicas,
                                 std::uint64_t tokenSalt,
                                 std::uint64_t (*tokenGenerator)())
    : maxReplicas_(maxReplicas == 0 ? 8 : maxReplicas)
    , tokenSalt_(tokenSalt == 0 ? randomSeed() : tokenSalt)
    , tokenGenerator_(tokenGenerator)
{
    if (maxReplicas_ > protocol::kMaxReplicaSessionId + 1) {
        maxReplicas_ = protocol::kMaxReplicaSessionId + 1;
    }
}

std::uint64_t SessionRegistry::hashToken(Token token) const noexcept
{
    return splitMix64(token ^ tokenSalt_);
}

Token SessionRegistry::randomToken() const
{
    std::random_device device;
    Token token = (static_cast<Token>(device()) << 32) ^ device();
    token ^= static_cast<Token>(std::chrono::steady_clock::now().time_since_epoch().count());
    return splitMix64(token);
}

bool SessionRegistry::tokenHashExists(std::uint64_t hash) const
{
    for (const auto& entry : sessions_) {
        if (entry.second.tokenHash == hash) {
            return true;
        }
    }
    return false;
}

Token SessionRegistry::makeToken() const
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

const SessionRecord* SessionRegistry::findByMac(RoomId roomId,
                                                Role role,
                                                const std::string& mac) const
{
    for (const auto& entry : sessions_) {
        const SessionRecord& record = entry.second;
        if (record.key.roomId == roomId && record.key.role == role && record.mac == mac) {
            return &record;
        }
    }
    return nullptr;
}

JoinDecision SessionRegistry::join(const protocol::JoinRequest& request,
                                   std::uint64_t generation,
                                   MonoUs nowMonoUs)
{
    JoinDecision decision;
    if (request.roomId == 0 || request.sessionId != protocol::kUnassignedSessionId ||
        request.mac.empty() ||
        (request.role != Role::Host && request.role != Role::Replica)) {
        decision.error = SessionError::InvalidRequest;
        return decision;
    }

    if (const SessionRecord* existing = findByMac(request.roomId, request.role, request.mac)) {
        decision.error = SessionError::ResumeRequired;
        decision.resumeRequired = true;
        decision.session = *existing;
        return decision;
    }

    SessionKey key;
    key.roomId = request.roomId;
    key.role = request.role;

    if (request.role == Role::Host) {
        key.sessionId = 0;
        const auto host = sessions_.find(key);
        if (host != sessions_.end()) {
            decision.error = SessionError::SessionFull;
            return decision;
        }
    } else {
        bool assigned = false;
        for (std::size_t index = 0; index < maxReplicas_; ++index) {
            key.sessionId = static_cast<SessionId>(index);
            if (sessions_.find(key) == sessions_.end()) {
                assigned = true;
                break;
            }
        }
        if (!assigned) {
            decision.error = SessionError::SessionFull;
            return decision;
        }
    }

    Token token = makeToken();
    if (token == 0) {
        decision.error = SessionError::InvalidRequest;
        return decision;
    }

    SessionRecord record;
    record.key = key;
    record.tokenHash = hashToken(token);
    record.mac = request.mac;
    record.name = request.name;
    record.generation = generation;
    record.lastSeenMonoUs = nowMonoUs;

    sessions_.emplace(key, record);
    decision.error = SessionError::Ok;
    decision.session = std::move(record);
    decision.token = token;
    return decision;
}

ResumeDecision SessionRegistry::resume(const protocol::ResumeRequest& request,
                                       std::uint64_t generation,
                                       MonoUs nowMonoUs)
{
    ResumeDecision decision;
    const protocol::AuthBlock& auth = request.auth;
    if (!validSessionForRole(auth.role, auth.sessionId, false) || auth.roomId == 0 ||
        auth.token == 0) {
        decision.error = SessionError::InvalidRequest;
        return decision;
    }

    SessionKey key{auth.roomId, auth.role, auth.sessionId};
    const auto entry = sessions_.find(key);
    if (entry == sessions_.end()) {
        decision.error = SessionError::NotFound;
        return decision;
    }

    if (entry->second.tokenHash != hashToken(auth.token)) {
        decision.error = SessionError::TokenInvalid;
        return decision;
    }

    decision.previousGeneration = entry->second.generation;
    entry->second.generation = generation;
    entry->second.lastSeenMonoUs = nowMonoUs;

    decision.error = SessionError::Ok;
    decision.session = entry->second;
    decision.token = auth.token;
    return decision;
}

SessionError SessionRegistry::leave(const protocol::LeaveRequest& request,
                                    std::uint64_t generation)
{
    const protocol::AuthBlock& auth = request.auth;
    if (!validSessionForRole(auth.role, auth.sessionId, false) || auth.roomId == 0 ||
        auth.token == 0) {
        return SessionError::InvalidRequest;
    }

    SessionKey key{auth.roomId, auth.role, auth.sessionId};
    const auto entry = sessions_.find(key);
    if (entry == sessions_.end()) {
        return SessionError::NotFound;
    }
    if (entry->second.tokenHash != hashToken(auth.token)) {
        return SessionError::TokenInvalid;
    }
    if (entry->second.generation != generation) {
        return SessionError::GenerationMismatch;
    }

    sessions_.erase(entry);
    return SessionError::Ok;
}

SessionError SessionRegistry::authenticate(const protocol::AuthBlock& auth,
                                           std::uint64_t generation) const
{
    if (!validSessionForRole(auth.role, auth.sessionId, false) || auth.roomId == 0 ||
        auth.token == 0) {
        return SessionError::InvalidRequest;
    }

    SessionKey key{auth.roomId, auth.role, auth.sessionId};
    const auto entry = sessions_.find(key);
    if (entry == sessions_.end()) {
        return SessionError::NotFound;
    }
    if (entry->second.tokenHash != hashToken(auth.token)) {
        return SessionError::TokenInvalid;
    }
    if (entry->second.generation != generation) {
        return SessionError::GenerationMismatch;
    }
    return SessionError::Ok;
}

bool SessionRegistry::touch(const SessionKey& key, MonoUs nowMonoUs)
{
    const auto entry = sessions_.find(key);
    if (entry == sessions_.end()) {
        return false;
    }
    entry->second.lastSeenMonoUs = nowMonoUs;
    return true;
}

bool SessionRegistry::unbind(RoomId roomId,
                             Role role,
                             SessionId sessionId,
                             std::uint64_t generation)
{
    SessionKey key{roomId, role, sessionId};
    const auto entry = sessions_.find(key);
    if (entry == sessions_.end() || entry->second.generation != generation) {
        return false;
    }
    entry->second.generation = 0;
    return true;
}

bool SessionRegistry::evict(RoomId roomId, Role role, SessionId sessionId)
{
    SessionKey key{roomId, role, sessionId};
    return sessions_.erase(key) > 0;
}

std::vector<SessionKey> SessionRegistry::expireOffline(MonoUs nowMonoUs, MonoUs retentionUs)
{
    std::vector<SessionKey> expired;
    for (auto entry = sessions_.begin(); entry != sessions_.end();) {
        SessionRecord& record = entry->second;
        if (record.generation != 0) {
            ++entry;
            continue;
        }
        const bool due = nowMonoUs >= record.lastSeenMonoUs &&
            nowMonoUs - record.lastSeenMonoUs >= retentionUs;
        if (!due) {
            ++entry;
            continue;
        }
        expired.push_back(record.key);
        entry = sessions_.erase(entry);
    }
    return expired;
}

const SessionRecord* SessionRegistry::find(RoomId roomId,
                                           Role role,
                                           SessionId sessionId) const
{
    SessionKey key{roomId, role, sessionId};
    const auto entry = sessions_.find(key);
    return entry == sessions_.end() ? nullptr : &entry->second;
}

std::uint8_t SessionRegistry::onlineReplicaMask(RoomId roomId) const
{
    std::uint8_t mask = 0;
    for (const auto& entry : sessions_) {
        const SessionRecord& record = entry.second;
        if (record.key.roomId == roomId && record.key.role == Role::Replica &&
            record.generation != 0) {
            mask |= static_cast<std::uint8_t>(1u << record.key.sessionId);
        }
    }
    return mask;
}

std::uint8_t SessionRegistry::memberReplicaMask(RoomId roomId) const
{
    std::uint8_t mask = 0;
    for (const auto& entry : sessions_) {
        const SessionRecord& record = entry.second;
        if (record.key.roomId == roomId && record.key.role == Role::Replica) {
            mask |= static_cast<std::uint8_t>(1u << record.key.sessionId);
        }
    }
    return mask;
}

std::size_t SessionRegistry::replicaCount(RoomId roomId) const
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
