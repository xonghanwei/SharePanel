#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "syncplayer/protocol/WireTypes.h"

namespace syncplayer::session {

using protocol::Epoch;
using protocol::Guid;
using protocol::MonoUs;
using protocol::Role;
using protocol::RoomId;
using protocol::Token;

enum class ServerSessionError {
    Ok,
    InvalidRequest,
    SessionFull,
    ResumeRequired,
    TokenInvalid,
    NotFound,
    GenerationMismatch,
};

inline const char* serverSessionErrorName(ServerSessionError error) noexcept
{
    switch (error) {
    case ServerSessionError::Ok:
        return "Ok";
    case ServerSessionError::InvalidRequest:
        return "InvalidRequest";
    case ServerSessionError::SessionFull:
        return "SessionFull";
    case ServerSessionError::ResumeRequired:
        return "ResumeRequired";
    case ServerSessionError::TokenInvalid:
        return "TokenInvalid";
    case ServerSessionError::NotFound:
        return "NotFound";
    case ServerSessionError::GenerationMismatch:
        return "GenerationMismatch";
    }
    return "Unknown";
}

// v5.9：会话身份直接用 GUID；不再有 id 分配器与 Guid。
struct ServerSessionKey {
    RoomId roomId = 0;
    Role role = Role::Replica;
    Guid sessionId{};

    bool operator<(const ServerSessionKey& other) const noexcept
    {
        if (roomId != other.roomId) {
            return roomId < other.roomId;
        }
        if (role != other.role) {
            return static_cast<std::uint8_t>(role) < static_cast<std::uint8_t>(other.role);
        }
        return sessionId < other.sessionId;
    }

    bool operator==(const ServerSessionKey& other) const noexcept
    {
        return roomId == other.roomId && role == other.role
            && sessionId == other.sessionId;
    }
};

struct ServerSessionRecord {
    ServerSessionKey key;
    // 房内槽位（v5.6）：由管家进房时分配；未分配为 kUnassignedSlot。
    std::uint8_t slot = protocol::kUnassignedSlot;
    std::uint64_t tokenHash = 0;
    std::string mac;
    std::string name;
    // v5.10：JoinRequest 上报的本端配置 JSON（原样保存，供状态接口展示）。
    std::string configJson;
    // 绑定的连接代际；断链即删除记录，登记表内不存在 0 代际会话。
    std::uint64_t generation = 0;
    MonoUs lastSeenMonoUs = 0;
    // v5.5：最后一次心跳回复时刻；0 表示从未收到（与“很久以前”区分）。
    MonoUs lastHeartbeatMonoUs = 0;
    // 逐端音量：volumeKnown 为 false 时表示客户端尚未上报。
    std::uint8_t volume = 100;
    bool muted = false;
    bool volumeKnown = false;
};

struct ServerJoinDecision {
    ServerSessionError error = ServerSessionError::Ok;
    ServerSessionRecord session;
    Token token = 0;
    bool resumeRequired = false;
};

struct ServerResumeDecision {
    ServerSessionError error = ServerSessionError::Ok;
    ServerSessionRecord session;
    Token token = 0;
    std::uint64_t previousGeneration = 0;
};

// 单房间会话登记。会话身份由 Guid 直接承担；槽位由房层回填。
// 所有方法要求在房间执行线程串行调用。
class ServerSessionRegistry {
public:
    explicit ServerSessionRegistry(std::size_t maxReplicas = 0,
                             std::uint64_t tokenSalt = 0,
                             std::uint64_t (*tokenGenerator)() = nullptr);

    // 新建会话：生成随机 GUID；同一 role+mac 已存在时返回 ResumeRequired。
    ServerJoinDecision join(const protocol::JoinRequest& request,
                      std::uint64_t generation,
                      MonoUs nowMonoUs);

    // 切房沿用原会话 GUID：把旧房登记摘除后的记录挂到新房，重新发 token。
    ServerJoinDecision adopt(const protocol::JoinRequest& request,
                       const ServerSessionRecord& previous,
                       std::uint64_t generation,
                       MonoUs nowMonoUs);

    // 会话层先确定 GUID、房层分配 slot 后落登记。
    ServerJoinDecision joinWithId(const protocol::JoinRequest& request,
                                  const Guid& sessionId,
                                  std::uint8_t slot,
                                  std::uint64_t generation,
                                  MonoUs nowMonoUs);

    // 摘除登记但保留身份（切换/重连由调用方决定生命周期）。
    bool detach(RoomId roomId, Role role, const Guid& sessionId, ServerSessionRecord* out);

    // 校验 token 哈希与角色命名空间，成功后把会话重新绑定到新代际。
    // token 回显客户端提交值，服务端不保存明文。
    ServerResumeDecision resume(const protocol::ResumeRequest& request,
                          std::uint64_t generation,
                          MonoUs nowMonoUs);

    // 校验 token 与代际后销毁会话；Leave 成功表示 token 立即失效。
    ServerSessionError leave(const protocol::LeaveRequest& request, std::uint64_t generation);

    // 校验 auth 与代际，不修改状态。
    ServerSessionError authenticate(const protocol::AuthBlock& auth, std::uint64_t generation) const;

    bool touch(const ServerSessionKey& key, MonoUs nowMonoUs);
    // 心跳回复：同时刷新上行活动与最后心跳时刻。
    bool touchHeartbeat(const ServerSessionKey& key, MonoUs nowMonoUs);
    // 记录客户端上报的逐端音量；会话不存在时返回 false。
    bool setVolumeState(RoomId roomId,
                        Role role,
                        const Guid& sessionId,
                        std::uint8_t volume,
                        bool muted,
                        bool markKnown);
    bool evict(RoomId roomId, Role role, const Guid& sessionId);

    const ServerSessionRecord* find(RoomId roomId, Role role, const Guid& sessionId) const;
    // 按角色查找该房当前绑定（主播不再固定 id=0）。
    const ServerSessionRecord* findHost(RoomId roomId) const;

    // 只读枚举房间内全部会话，按 (role, sessionId) 排序。
    std::vector<ServerSessionRecord> records(RoomId roomId) const;

    // 房内在线分播 GUID 列表（心跳使用）；不再返回位图。
    std::vector<Guid> onlineReplicaSessions(RoomId roomId) const;
    // 房内成员 GUID 列表。
    std::vector<Guid> memberReplicaSessions(RoomId roomId) const;
    bool setSlot(RoomId roomId, Role role, const Guid& sessionId, std::uint8_t slot);

    std::size_t sessionCount() const noexcept { return sessions_.size(); }
    std::size_t replicaCount(RoomId roomId) const;

    std::uint64_t hashToken(Token token) const noexcept;

private:
    Token makeToken() const;
    Token randomToken() const;
    const ServerSessionRecord* findByMac(RoomId roomId, Role role, const std::string& mac) const;
    bool tokenHashExists(std::uint64_t hash) const;
    ServerJoinDecision insertRecord(const protocol::JoinRequest& request,
                                    Guid sessionId,
                                    std::uint8_t slot,
                                    std::uint64_t generation,
                                    MonoUs nowMonoUs);

    std::size_t maxReplicas_;
    std::uint64_t tokenSalt_;
    std::uint64_t (*tokenGenerator_)();
    std::map<ServerSessionKey, ServerSessionRecord> sessions_;
};

} // namespace syncplayer::session
