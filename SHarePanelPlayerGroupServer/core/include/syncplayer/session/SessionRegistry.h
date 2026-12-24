#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "syncplayer/protocol/WireTypes.h"

namespace syncplayer::session {

using protocol::Epoch;
using protocol::MonoUs;
using protocol::Role;
using protocol::RoomId;
using protocol::SessionId;
using protocol::Token;

enum class SessionError {
    Ok,
    InvalidRequest,
    SessionFull,
    ResumeRequired,
    TokenInvalid,
    NotFound,
    GenerationMismatch,
};

inline const char* sessionErrorName(SessionError error) noexcept
{
    switch (error) {
    case SessionError::Ok:
        return "Ok";
    case SessionError::InvalidRequest:
        return "InvalidRequest";
    case SessionError::SessionFull:
        return "SessionFull";
    case SessionError::ResumeRequired:
        return "ResumeRequired";
    case SessionError::TokenInvalid:
        return "TokenInvalid";
    case SessionError::NotFound:
        return "NotFound";
    case SessionError::GenerationMismatch:
        return "GenerationMismatch";
    }
    return "Unknown";
}

struct SessionKey {
    RoomId roomId = 0;
    Role role = Role::Replica;
    SessionId sessionId = 0;

    bool operator<(const SessionKey& other) const noexcept
    {
        if (roomId != other.roomId) {
            return roomId < other.roomId;
        }
        if (role != other.role) {
            return static_cast<std::uint8_t>(role) < static_cast<std::uint8_t>(other.role);
        }
        return sessionId < other.sessionId;
    }

    bool operator==(const SessionKey& other) const noexcept
    {
        return roomId == other.roomId && role == other.role && sessionId == other.sessionId;
    }
};

struct SessionRecord {
    SessionKey key;
    std::uint64_t tokenHash = 0;
    std::string mac;
    std::string name;
    // 0 表示当前无连接；非 0 为最后一次绑定的连接代际。
    std::uint64_t generation = 0;
    MonoUs lastSeenMonoUs = 0;
};

struct JoinDecision {
    SessionError error = SessionError::Ok;
    SessionRecord session;
    Token token = 0;
    bool resumeRequired = false;
};

struct ResumeDecision {
    SessionError error = SessionError::Ok;
    SessionRecord session;
    Token token = 0;
    std::uint64_t previousGeneration = 0;
};

// 单房间会话登记。所有方法要求在房间执行线程串行调用。
class SessionRegistry {
public:
    explicit SessionRegistry(std::size_t maxReplicas = 8,
                             std::uint64_t tokenSalt = 0,
                             std::uint64_t (*tokenGenerator)() = nullptr);

    // JoinRequest.sessionId 必须为 0xFF；同一 role+mac 已存在时返回 ResumeRequired。
    JoinDecision join(const protocol::JoinRequest& request,
                      std::uint64_t generation,
                      MonoUs nowMonoUs);

    // 校验 token 哈希与角色命名空间，成功后把会话重新绑定到新代际。
    // token 回显客户端提交值，服务端不保存明文。
    ResumeDecision resume(const protocol::ResumeRequest& request,
                          std::uint64_t generation,
                          MonoUs nowMonoUs);

    // 校验 token 与代际后销毁会话；Leave 成功表示 token 立即失效。
    SessionError leave(const protocol::LeaveRequest& request, std::uint64_t generation);

    // 校验 auth 与代际，不修改状态。
    SessionError authenticate(const protocol::AuthBlock& auth, std::uint64_t generation) const;

    bool touch(const SessionKey& key, MonoUs nowMonoUs);
    bool unbind(RoomId roomId, Role role, SessionId sessionId, std::uint64_t generation);
    bool evict(RoomId roomId, Role role, SessionId sessionId);

    // 清理长时间无连接的会话；返回被删除的键。
    std::vector<SessionKey> expireOffline(MonoUs nowMonoUs, MonoUs retentionUs);

    const SessionRecord* find(RoomId roomId, Role role, SessionId sessionId) const;

    // 当前绑定了连接的会话掩码（心跳使用）。
    std::uint8_t onlineReplicaMask(RoomId roomId) const;
    // 包含离线待恢复会话的成员掩码（房间预期掩码使用）。
    std::uint8_t memberReplicaMask(RoomId roomId) const;

    std::size_t sessionCount() const noexcept { return sessions_.size(); }
    std::size_t replicaCount(RoomId roomId) const;

    std::uint64_t hashToken(Token token) const noexcept;

private:
    Token makeToken() const;
    Token randomToken() const;
    const SessionRecord* findByMac(RoomId roomId, Role role, const std::string& mac) const;
    bool tokenHashExists(std::uint64_t hash) const;

    std::size_t maxReplicas_;
    std::uint64_t tokenSalt_;
    std::uint64_t (*tokenGenerator_)();
    std::map<SessionKey, SessionRecord> sessions_;
};

} // namespace syncplayer::session
