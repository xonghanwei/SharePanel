#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "syncplayer/observability/ExceptionLog.h"
#include "syncplayer/protocol/WireTypes.h"
#include "syncplayer/serverstate/ServerDatabase.h"

namespace syncplayer::serverstate {

// 服务器内存数据按域拆分：房间运行态、会话运行态、素材索引、统计与异常记录。
// 四个域只依赖 IDatabase 抽象，不直接接触内存/SQLite/Postgres 任何具体后端。
// 读写都走值拷贝，域之间不共享内部结构。

// ---- 房间运行态 ----
// 表名沿用示例库 player_runtime；字段差异见阶段说明。
struct RoomRuntimeRecord {
    protocol::RoomId roomId = 0;
    protocol::Phase phase = protocol::Phase::Idle;
    protocol::Epoch epoch = 0;
    protocol::PlaybackId playbackId = 0;
    // [LEGACY-MASKLESS] 原期望/就绪掩码；记录层只保留成员计数用于展示。
    std::uint8_t readyCount = 0;
    std::uint8_t expectedCount = 0;
    std::uint8_t syncStrictness = 1;
    std::string materialId;
    std::string materialHash;
    protocol::PositionUs positionUs = 0;
    bool playing = false;
    bool stale = false;
    protocol::MonoUs updatedAtUs = 0;
};

class IRoomRuntimeDomain {
public:
    virtual ~IRoomRuntimeDomain() = default;

    virtual bool get(protocol::RoomId roomId, RoomRuntimeRecord& out) const = 0;
    virtual std::vector<RoomRuntimeRecord> snapshot() const = 0;
    virtual std::vector<protocol::RoomId> roomIds() const = 0;
    virtual std::size_t count() const = 0;
};

// 写者：房间运行时推进方（每房唯一）。读者只经接口取值拷贝。
class RoomRuntimeDomain final : public IRoomRuntimeDomain {
public:
    explicit RoomRuntimeDomain(IDatabase& db);

    void upsert(RoomRuntimeRecord record);
    bool remove(protocol::RoomId roomId);
    void clear();

    bool get(protocol::RoomId roomId, RoomRuntimeRecord& out) const override;
    std::vector<RoomRuntimeRecord> snapshot() const override;
    std::vector<protocol::RoomId> roomIds() const override;
    std::size_t count() const override;

    static constexpr const char* kTable = "room_runtime";

private:
    IDatabase& db_;
};

// ---- 会话运行态 ----
// 表名沿用示例库 server_sessions；device_id 一列承载复合键，差异见阶段说明。
struct SessionRuntimeRecord {
    protocol::RoomId roomId = 0;
    protocol::Role role = protocol::Role::Replica;
    protocol::Guid sessionId{};
    std::uint64_t generation = 0;
    std::string name;
    std::string mac;
    bool online = false;
    bool volumeSupported = false;
    bool volumeKnown = false;
    std::uint8_t volume = 100;
    bool muted = false;
    std::uint8_t protocolMinor = 0;
    protocol::MonoUs updatedAtUs = 0;
};

class ISessionStateDomain {
public:
    virtual ~ISessionStateDomain() = default;

    virtual bool get(protocol::RoomId roomId,
                     protocol::Role role,
                     protocol::Guid sessionId,
                     SessionRuntimeRecord& out) const = 0;
    virtual std::vector<SessionRuntimeRecord> snapshot() const = 0;
    virtual std::size_t count() const = 0;
};

// 写者：会话层（唯一）。房间层只读，不持有会话内部结构。
class SessionStateDomain final : public ISessionStateDomain {
public:
    explicit SessionStateDomain(IDatabase& db);

    void upsert(SessionRuntimeRecord record);
    bool remove(protocol::RoomId roomId,
                protocol::Role role,
                protocol::Guid sessionId);
    std::size_t removeRoom(protocol::RoomId roomId);
    void clear();

    bool get(protocol::RoomId roomId,
             protocol::Role role,
             protocol::Guid sessionId,
             SessionRuntimeRecord& out) const override;
    std::vector<SessionRuntimeRecord> snapshot() const override;
    std::size_t count() const override;

    static constexpr const char* kTable = "session_runtime";

private:
    IDatabase& db_;
};

// ---- 素材索引 ----
// 表名沿用示例库 materials；uri 作为唯一键，差异见阶段说明。
struct MaterialRecord {
    std::string materialId;
    std::string sha256;
    std::uint64_t sizeBytes = 0;
    bool inUse = false;
    protocol::MonoUs updatedAtUs = 0;
};

class IMaterialIndexDomain {
public:
    virtual ~IMaterialIndexDomain() = default;

    virtual bool get(const std::string& materialId, MaterialRecord& out) const = 0;
    virtual std::vector<MaterialRecord> snapshot() const = 0;
    virtual std::size_t count() const = 0;
};

// 写者：素材库扫描/导入方（唯一）。界面只读拷贝。
class MaterialIndexDomain final : public IMaterialIndexDomain {
public:
    explicit MaterialIndexDomain(IDatabase& db);

    void upsert(MaterialRecord record);
    bool remove(const std::string& materialId);
    void clear();

    bool get(const std::string& materialId, MaterialRecord& out) const override;
    std::vector<MaterialRecord> snapshot() const override;
    std::size_t count() const override;

    static constexpr const char* kTable = "material_index";

private:
    IDatabase& db_;
};

// ---- 统计与异常记录 ----
// 示例库没有对应表，先使用独立表名，差异见阶段说明。
struct StatsSnapshot {
    std::map<std::string, std::uint64_t> counters;
};

class IStatsExceptionDomain {
public:
    virtual ~IStatsExceptionDomain() = default;

    virtual StatsSnapshot stats() const = 0;
    virtual std::vector<observability::ExceptionRecord> recentExceptions(
        std::size_t max) const = 0;
    virtual std::size_t exceptionCount() const = 0;
};

// 写者：各层日志/统计上报点（只追加，不回写业务状态）。
class StatsExceptionDomain final : public IStatsExceptionDomain {
public:
    explicit StatsExceptionDomain(IDatabase& db);

    void increment(const std::string& key, std::uint64_t by = 1);
    void set(const std::string& key, std::uint64_t value);
    void resetCounters();
    void appendException(const observability::ExceptionRecord& record);
    void clearExceptions();

    StatsSnapshot stats() const override;
    std::vector<observability::ExceptionRecord> recentExceptions(
        std::size_t max) const override;
    std::size_t exceptionCount() const override;

    static constexpr const char* kCountersTable = "stats_counters";
    static constexpr const char* kExceptionsTable = "stats_exceptions";

private:
    static constexpr std::size_t kExceptionCapacity = 512;
    IDatabase& db_;
};

} // namespace syncplayer::serverstate
