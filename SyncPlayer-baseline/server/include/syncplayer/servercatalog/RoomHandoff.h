#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "syncplayer/servercatalog/RoomRuntime.h"
#include "syncplayer/session/IRoomLivenessQuery.h"

namespace syncplayer::servercatalog {

// 切房交接契约（v5.5，灰度）。
// 交出方（旧房）：Leave/Closed 时交出该会话在本房的占用；镜像按“主播离房”复位，
//   未确认的播完通知随旧房运行时一起失效（幂等记录不搬到新房）。
// 接管方（新房）：Join/Bound 时接管；新房镜像一律从 Idle 起步，绝不继承旧房位置。
// 互斥：同一 (role, session) 在任何时刻最多只有一个房间处于 Acquired；
//   交出方先登记 Releasing，接管方登记 Acquired 时完成交接；超时未接管则丢弃 Releasing。
enum class HandoffState : std::uint8_t {
    Idle = 0,
    Releasing = 1,
    Acquired = 2,
    Expired = 3,
};

struct HandoffRecord {
    protocol::RoomId roomId = 0;
    protocol::Role role = protocol::Role::Host;
    protocol::Guid sessionId{};
    HandoffState state = HandoffState::Idle;
    protocol::MonoUs updatedAtUs = 0;
};

// 每会话一份的交接台账：只做归属互斥与超时，不搬运镜像数据。
class RoomHandoffLedger {
public:
    struct Key {
        protocol::Role role = protocol::Role::Host;
        protocol::Guid sessionId{};

        bool operator<(const Key& other) const
        {
            if (role != other.role) {
                return role < other.role;
            }
            return sessionId < other.sessionId;
        }
    };

    void setEnabled(bool enabled) noexcept { enabled_ = enabled; }
    bool enabled() const noexcept { return enabled_; }
    void setTimeoutUs(protocol::MonoUs timeoutUs) noexcept { timeoutUs_ = timeoutUs; }

    // 交出方登记（Leave/Closed）。返回 false 表示未启用，调用方保持旧路径。
    // 旧房迟到的释放不得覆盖更新的新房归属：同 (role, session) 已被其他房间
    // Acquired 时忽略本次释放，避免切房时序错位把归属改回旧房。
    bool onRelease(protocol::RoomId roomId,
                   protocol::Role role,
                   protocol::Guid sessionId,
                   protocol::MonoUs nowMonoUs)
    {
        if (!enabled_) {
            return false;
        }
        const auto it = records_.find(Key{role, sessionId});
        if (it != records_.end() && it->second.state == HandoffState::Acquired &&
            it->second.roomId != roomId) {
            return true;
        }
        HandoffRecord& record = records_[Key{role, sessionId}];
        record.roomId = roomId;
        record.role = role;
        record.sessionId = sessionId;
        record.state = HandoffState::Releasing;
        record.updatedAtUs = nowMonoUs;
        return true;
    }

    // 接管方登记（Join/Bound）。同一 (role, session) 只允许一个 Acquired。
    bool onAcquire(protocol::RoomId roomId,
                   protocol::Role role,
                   protocol::Guid sessionId,
                   protocol::MonoUs nowMonoUs)
    {
        if (!enabled_) {
            return false;
        }
        HandoffRecord& record = records_[Key{role, sessionId}];
        record.roomId = roomId;
        record.role = role;
        record.sessionId = sessionId;
        record.state = HandoffState::Acquired;
        record.updatedAtUs = nowMonoUs;
        return true;
    }

    // 超时未接管：交出方记录作废（旧房保持已释放的 Idle，不做回迁）。
    void tick(protocol::MonoUs nowMonoUs)
    {
        if (!enabled_) {
            return;
        }
        for (auto& entry : records_) {
            HandoffRecord& record = entry.second;
            if (record.state != HandoffState::Releasing) {
                continue;
            }
            if (nowMonoUs >= record.updatedAtUs &&
                nowMonoUs - record.updatedAtUs > timeoutUs_) {
                record.state = HandoffState::Expired;
                record.updatedAtUs = nowMonoUs;
            }
        }
    }

    // 拉取式超时推进（v5.5）：时刻与存活数据都向连接层查询，台账不自己维护计时。
    // 满足任一条件即视为交接超时：会话已离线；会话在线但最后活动早于超时；
    // 或释放后经过超时仍无人接管。
    void refresh(const session::IRoomLivenessQuery& liveness, protocol::MonoUs nowMonoUs)
    {
        if (!enabled_) {
            return;
        }
        for (auto& entry : records_) {
            HandoffRecord& record = entry.second;
            if (record.state != HandoffState::Releasing) {
                continue;
            }
            bool expired = false;
            session::SessionLiveness live;
            if (liveness.querySession(record.roomId, record.role, record.sessionId, live)) {
                if (!live.online) {
                    expired = true;
                } else if (live.hasActivity && nowMonoUs >= live.lastActivityMonoUs &&
                           nowMonoUs - live.lastActivityMonoUs > timeoutUs_) {
                    expired = true;
                }
            }
            if (!expired && nowMonoUs >= record.updatedAtUs &&
                nowMonoUs - record.updatedAtUs > timeoutUs_) {
                expired = true;
            }
            if (expired) {
                record.state = HandoffState::Expired;
                record.updatedAtUs = nowMonoUs;
            }
        }
    }

    bool isHeldBy(protocol::RoomId roomId,
                  protocol::Role role,
                  protocol::Guid sessionId) const
    {
        const auto it = records_.find(Key{role, sessionId});
        return it != records_.end() && it->second.state == HandoffState::Acquired &&
               it->second.roomId == roomId;
    }

    std::vector<HandoffRecord> snapshot() const
    {
        std::vector<HandoffRecord> records;
        records.reserve(records_.size());
        for (const auto& entry : records_) {
            records.push_back(entry.second);
        }
        return records;
    }

private:
    bool enabled_ = false;
    protocol::MonoUs timeoutUs_ = 2'000'000;
    std::map<Key, HandoffRecord> records_;
};

} // namespace syncplayer::servercatalog
