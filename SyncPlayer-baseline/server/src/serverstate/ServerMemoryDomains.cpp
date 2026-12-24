#include "syncplayer/serverstate/ServerMemoryDomains.h"

#include <algorithm>
#include <iomanip>
#include <sstream>
#include <string_view>
#include <utility>

namespace syncplayer::serverstate {
namespace {

std::int64_t asInt(const Row& row, std::string_view field, std::int64_t fallback = 0)
{
    const auto it = row.fields.find(std::string(field));
    if (it == row.fields.end()) {
        return fallback;
    }
    if (const auto* value = std::get_if<std::int64_t>(&it->second)) {
        return *value;
    }
    if (const auto* value = std::get_if<double>(&it->second)) {
        return static_cast<std::int64_t>(*value);
    }
    if (const auto* value = std::get_if<bool>(&it->second)) {
        return *value ? 1 : 0;
    }
    return fallback;
}

std::string asText(const Row& row, std::string_view field)
{
    const auto it = row.fields.find(std::string(field));
    if (it == row.fields.end()) {
        return {};
    }
    if (const auto* value = std::get_if<std::string>(&it->second)) {
        return *value;
    }
    return {};
}

bool asBool(const Row& row, std::string_view field, bool fallback = false)
{
    const auto it = row.fields.find(std::string(field));
    if (it == row.fields.end()) {
        return fallback;
    }
    if (const auto* value = std::get_if<bool>(&it->second)) {
        return *value;
    }
    return asInt(row, field, fallback ? 1 : 0) != 0;
}

void setInt(Row& row, std::string_view field, std::int64_t value)
{
    row.fields[std::string(field)] = value;
}

void setText(Row& row, std::string_view field, std::string value)
{
    row.fields[std::string(field)] = std::move(value);
}

void setBool(Row& row, std::string_view field, bool value)
{
    row.fields[std::string(field)] = value;
}

std::string sessionKey(protocol::RoomId roomId,
                       protocol::Role role,
                       const protocol::Guid& sessionId)
{
    std::ostringstream stream;
    stream << roomId << ':' << static_cast<int>(role) << ':' << protocol::guidToHex(sessionId);
    return stream.str();
}

TableSpec roomTableSpec()
{
    TableSpec spec;
    spec.name = RoomRuntimeDomain::kTable;
    spec.primaryKey = {"room_id"};
    spec.columns = {
        {"room_id", ColumnType::Int, true, false, true, {}},
        {"phase", ColumnType::Int, false, false, true, "0"},
        {"epoch", ColumnType::Int, false, false, true, "0"},
        {"playback_id", ColumnType::Int, false, false, true, "0"},
        {"ready_count", ColumnType::Int, false, false, true, "0"},
        {"expected_count", ColumnType::Int, false, false, true, "0"},
        {"sync_strictness", ColumnType::Int, false, false, true, "1"},
        {"material_id", ColumnType::Text, false, false, true, "''"},
        {"material_hash", ColumnType::Text, false, false, true, "''"},
        {"position_us", ColumnType::Int, false, false, true, "0"},
        {"playing", ColumnType::Bool, false, false, true, "FALSE"},
        {"stale", ColumnType::Bool, false, false, true, "FALSE"},
        {"updated_at_us", ColumnType::Int, false, false, true, "0"},
    };
    return spec;
}

TableSpec sessionTableSpec()
{
    TableSpec spec;
    spec.name = SessionStateDomain::kTable;
    spec.primaryKey = {"session_key"};
    spec.columns = {
        {"session_key", ColumnType::Text, true, false, true, {}},
        {"room_id", ColumnType::Int, false, false, true, "0"},
        {"role", ColumnType::Int, false, false, true, "0"},
        {"session_id", ColumnType::Text, false, false, true, "''"},
        {"generation", ColumnType::Int, false, false, true, "0"},
        {"name", ColumnType::Text, false, false, true, "''"},
        {"mac", ColumnType::Text, false, false, true, "''"},
        {"online", ColumnType::Bool, false, false, true, "FALSE"},
        {"volume_supported", ColumnType::Bool, false, false, true, "FALSE"},
        {"volume_known", ColumnType::Bool, false, false, true, "FALSE"},
        {"volume", ColumnType::Int, false, false, true, "100"},
        {"muted", ColumnType::Bool, false, false, true, "FALSE"},
        {"protocol_minor", ColumnType::Int, false, false, true, "0"},
        {"updated_at_us", ColumnType::Int, false, false, true, "0"},
    };
    return spec;
}

TableSpec materialTableSpec()
{
    TableSpec spec;
    spec.name = MaterialIndexDomain::kTable;
    spec.primaryKey = {"material_id"};
    spec.columns = {
        {"material_id", ColumnType::Text, true, false, true, {}},
        {"sha256", ColumnType::Text, false, false, true, "''"},
        {"size_bytes", ColumnType::Int, false, false, true, "0"},
        {"in_use", ColumnType::Bool, false, false, true, "FALSE"},
        {"updated_at_us", ColumnType::Int, false, false, true, "0"},
    };
    return spec;
}

TableSpec countersTableSpec()
{
    TableSpec spec;
    spec.name = StatsExceptionDomain::kCountersTable;
    spec.primaryKey = {"key_name"};
    spec.columns = {
        {"key_name", ColumnType::Text, true, false, true, {}},
        {"value", ColumnType::Int, false, false, true, "0"},
    };
    return spec;
}

TableSpec exceptionsTableSpec()
{
    TableSpec spec;
    spec.name = StatsExceptionDomain::kExceptionsTable;
    spec.primaryKey = {"seq"};
    spec.columns = {
        {"seq", ColumnType::Int, true, false, true, {}},
        {"layer", ColumnType::Int, false, false, true, "0"},
        {"type", ColumnType::Int, false, false, true, "0"},
        {"room_id", ColumnType::Int, false, false, true, "0"},
        {"session_id", ColumnType::Text, false, false, true, "''"},
        {"connection_id", ColumnType::Int, false, false, true, "0"},
        {"job_id", ColumnType::Int, false, false, true, "0"},
        {"status_code", ColumnType::Int, false, false, true, "0"},
        {"at_mono_us", ColumnType::Int, false, false, true, "0"},
    };
    return spec;
}

Row roomToRow(const RoomRuntimeRecord& record)
{
    Row row;
    setInt(row, "room_id", static_cast<std::int64_t>(record.roomId));
    setInt(row, "phase", static_cast<std::int64_t>(record.phase));
    setInt(row, "epoch", static_cast<std::int64_t>(record.epoch));
    setInt(row, "playback_id", static_cast<std::int64_t>(record.playbackId));
    setInt(row, "ready_count", record.readyCount);
    setInt(row, "expected_count", record.expectedCount);
    setInt(row, "sync_strictness", record.syncStrictness);
    setText(row, "material_id", record.materialId);
    setText(row, "material_hash", record.materialHash);
    setInt(row, "position_us", static_cast<std::int64_t>(record.positionUs));
    setBool(row, "playing", record.playing);
    setBool(row, "stale", record.stale);
    setInt(row, "updated_at_us", static_cast<std::int64_t>(record.updatedAtUs));
    return row;
}

RoomRuntimeRecord rowToRoom(const Row& row)
{
    RoomRuntimeRecord record;
    record.roomId = static_cast<protocol::RoomId>(asInt(row, "room_id"));
    record.phase = static_cast<protocol::Phase>(asInt(row, "phase"));
    record.epoch = static_cast<protocol::Epoch>(asInt(row, "epoch"));
    record.playbackId = static_cast<protocol::PlaybackId>(asInt(row, "playback_id"));
    record.readyCount = static_cast<std::uint8_t>(asInt(row, "ready_count"));
    record.expectedCount = static_cast<std::uint8_t>(asInt(row, "expected_count"));
    record.syncStrictness = static_cast<std::uint8_t>(asInt(row, "sync_strictness", 1));
    record.materialId = asText(row, "material_id");
    record.materialHash = asText(row, "material_hash");
    record.positionUs = static_cast<protocol::PositionUs>(asInt(row, "position_us"));
    record.playing = asBool(row, "playing");
    record.stale = asBool(row, "stale");
    record.updatedAtUs = static_cast<protocol::MonoUs>(asInt(row, "updated_at_us"));
    return record;
}

Row sessionToRow(const SessionRuntimeRecord& record)
{
    Row row;
    setText(row, "session_key", sessionKey(record.roomId, record.role, record.sessionId));
    setInt(row, "room_id", static_cast<std::int64_t>(record.roomId));
    setInt(row, "role", static_cast<std::int64_t>(record.role));
    setText(row, "session_id", protocol::guidToHex(record.sessionId));
    setInt(row, "generation", static_cast<std::int64_t>(record.generation));
    setText(row, "name", record.name);
    setText(row, "mac", record.mac);
    setBool(row, "online", record.online);
    setBool(row, "volume_supported", record.volumeSupported);
    setBool(row, "volume_known", record.volumeKnown);
    setInt(row, "volume", record.volume);
    setBool(row, "muted", record.muted);
    setInt(row, "protocol_minor", record.protocolMinor);
    setInt(row, "updated_at_us", static_cast<std::int64_t>(record.updatedAtUs));
    return row;
}

SessionRuntimeRecord rowToSession(const Row& row)
{
    SessionRuntimeRecord record;
    record.roomId = static_cast<protocol::RoomId>(asInt(row, "room_id"));
    record.role = static_cast<protocol::Role>(asInt(row, "role"));
    protocol::guidFromHex(asText(row, "session_id"), record.sessionId);
    record.generation = static_cast<std::uint64_t>(asInt(row, "generation"));
    record.name = asText(row, "name");
    record.mac = asText(row, "mac");
    record.online = asBool(row, "online");
    record.volumeSupported = asBool(row, "volume_supported");
    record.volumeKnown = asBool(row, "volume_known");
    record.volume = static_cast<std::uint8_t>(asInt(row, "volume", 100));
    record.muted = asBool(row, "muted");
    record.protocolMinor = static_cast<std::uint8_t>(asInt(row, "protocol_minor"));
    record.updatedAtUs = static_cast<protocol::MonoUs>(asInt(row, "updated_at_us"));
    return record;
}

Row materialToRow(const MaterialRecord& record)
{
    Row row;
    setText(row, "material_id", record.materialId);
    setText(row, "sha256", record.sha256);
    setInt(row, "size_bytes", static_cast<std::int64_t>(record.sizeBytes));
    setBool(row, "in_use", record.inUse);
    setInt(row, "updated_at_us", static_cast<std::int64_t>(record.updatedAtUs));
    return row;
}

MaterialRecord rowToMaterial(const Row& row)
{
    MaterialRecord record;
    record.materialId = asText(row, "material_id");
    record.sha256 = asText(row, "sha256");
    record.sizeBytes = static_cast<std::uint64_t>(asInt(row, "size_bytes"));
    record.inUse = asBool(row, "in_use");
    record.updatedAtUs = static_cast<protocol::MonoUs>(asInt(row, "updated_at_us"));
    return record;
}

Row exceptionToRow(const observability::ExceptionRecord& record)
{
    Row row;
    setInt(row, "layer", static_cast<std::int64_t>(record.layer));
    setInt(row, "type", static_cast<std::int64_t>(record.type));
    setInt(row, "room_id", static_cast<std::int64_t>(record.roomId));
    setText(row, "session_id", protocol::guidToHex(record.sessionId));
    setInt(row, "connection_id", static_cast<std::int64_t>(record.connectionId));
    setInt(row, "job_id", static_cast<std::int64_t>(record.jobId));
    setInt(row, "status_code", static_cast<std::int64_t>(record.statusCode));
    setInt(row, "at_mono_us", static_cast<std::int64_t>(record.atMonoUs));
    return row;
}

observability::ExceptionRecord rowToException(const Row& row)
{
    observability::ExceptionRecord record;
    record.layer = static_cast<observability::ExceptionLayer>(asInt(row, "layer"));
    record.type = static_cast<observability::ExceptionType>(asInt(row, "type"));
    record.roomId = static_cast<protocol::RoomId>(asInt(row, "room_id"));
    protocol::guidFromHex(asText(row, "session_id"), record.sessionId);
    record.connectionId = static_cast<std::uint64_t>(asInt(row, "connection_id"));
    record.jobId = static_cast<std::uint64_t>(asInt(row, "job_id"));
    record.statusCode = static_cast<std::uint32_t>(asInt(row, "status_code"));
    record.atMonoUs = static_cast<protocol::MonoUs>(asInt(row, "at_mono_us"));
    return record;
}

std::string exceptionKey(std::size_t index)
{
    std::ostringstream stream;
    stream << std::setw(20) << std::setfill('0') << index;
    return stream.str();
}

} // namespace

// ---- RoomRuntimeDomain ----

RoomRuntimeDomain::RoomRuntimeDomain(IDatabase& db) : db_(db)
{
    db_.ensureSchema({roomTableSpec()});
}

void RoomRuntimeDomain::upsert(RoomRuntimeRecord record)
{
    db_.put(kTable, std::to_string(record.roomId), roomToRow(record));
}

bool RoomRuntimeDomain::remove(protocol::RoomId roomId)
{
    return db_.erase(kTable, std::to_string(roomId));
}

void RoomRuntimeDomain::clear()
{
    db_.eraseAll(kTable);
}

bool RoomRuntimeDomain::get(protocol::RoomId roomId, RoomRuntimeRecord& out) const
{
    Row row;
    if (!db_.get(kTable, std::to_string(roomId), row)) {
        return false;
    }
    out = rowToRoom(row);
    return true;
}

std::vector<RoomRuntimeRecord> RoomRuntimeDomain::snapshot() const
{
    std::vector<RoomRuntimeRecord> records;
    for (const Row& row : db_.query(kTable, Query{})) {
        records.push_back(rowToRoom(row));
    }
    return records;
}

std::vector<protocol::RoomId> RoomRuntimeDomain::roomIds() const
{
    std::vector<protocol::RoomId> ids;
    for (const std::string& key : db_.keys(kTable)) {
        ids.push_back(static_cast<protocol::RoomId>(std::stoull(key)));
    }
    return ids;
}

std::size_t RoomRuntimeDomain::count() const
{
    return db_.count(kTable);
}

// ---- SessionStateDomain ----

SessionStateDomain::SessionStateDomain(IDatabase& db) : db_(db)
{
    db_.ensureSchema({sessionTableSpec()});
}

void SessionStateDomain::upsert(SessionRuntimeRecord record)
{
    db_.put(kTable, sessionKey(record.roomId, record.role, record.sessionId),
            sessionToRow(record));
}

bool SessionStateDomain::remove(protocol::RoomId roomId,
                                protocol::Role role,
                                protocol::Guid sessionId)
{
    return db_.erase(kTable, sessionKey(roomId, role, sessionId));
}

std::size_t SessionStateDomain::removeRoom(protocol::RoomId roomId)
{
    Query query;
    query.conditions.push_back(
        Condition{"room_id", CompareOp::Eq, static_cast<std::int64_t>(roomId)});
    const std::vector<std::string> keys = db_.queryKeys(kTable, query);
    for (const std::string& key : keys) {
        db_.erase(kTable, key);
    }
    return keys.size();
}

void SessionStateDomain::clear()
{
    db_.eraseAll(kTable);
}

bool SessionStateDomain::get(protocol::RoomId roomId,
                             protocol::Role role,
                             protocol::Guid sessionId,
                             SessionRuntimeRecord& out) const
{
    Row row;
    if (!db_.get(kTable, sessionKey(roomId, role, sessionId), row)) {
        return false;
    }
    out = rowToSession(row);
    return true;
}

std::vector<SessionRuntimeRecord> SessionStateDomain::snapshot() const
{
    std::vector<SessionRuntimeRecord> records;
    for (const Row& row : db_.query(kTable, Query{})) {
        records.push_back(rowToSession(row));
    }
    return records;
}

std::size_t SessionStateDomain::count() const
{
    return db_.count(kTable);
}

// ---- MaterialIndexDomain ----

MaterialIndexDomain::MaterialIndexDomain(IDatabase& db) : db_(db)
{
    db_.ensureSchema({materialTableSpec()});
}

void MaterialIndexDomain::upsert(MaterialRecord record)
{
    db_.put(kTable, record.materialId, materialToRow(record));
}

bool MaterialIndexDomain::remove(const std::string& materialId)
{
    return db_.erase(kTable, materialId);
}

void MaterialIndexDomain::clear()
{
    db_.eraseAll(kTable);
}

bool MaterialIndexDomain::get(const std::string& materialId, MaterialRecord& out) const
{
    Row row;
    if (!db_.get(kTable, materialId, row)) {
        return false;
    }
    out = rowToMaterial(row);
    return true;
}

std::vector<MaterialRecord> MaterialIndexDomain::snapshot() const
{
    std::vector<MaterialRecord> records;
    for (const Row& row : db_.query(kTable, Query{})) {
        records.push_back(rowToMaterial(row));
    }
    return records;
}

std::size_t MaterialIndexDomain::count() const
{
    return db_.count(kTable);
}

// ---- StatsExceptionDomain ----

StatsExceptionDomain::StatsExceptionDomain(IDatabase& db) : db_(db)
{
    db_.ensureSchema({countersTableSpec(), exceptionsTableSpec()});
}

void StatsExceptionDomain::increment(const std::string& key, std::uint64_t by)
{
    Row row;
    std::uint64_t current = 0;
    if (db_.get(kCountersTable, key, row)) {
        current = static_cast<std::uint64_t>(asInt(row, "value"));
    }
    Row updated;
    setInt(updated, "value", static_cast<std::int64_t>(current + by));
    db_.put(kCountersTable, key, updated);
}

void StatsExceptionDomain::set(const std::string& key, std::uint64_t value)
{
    Row row;
    setInt(row, "value", static_cast<std::int64_t>(value));
    db_.put(kCountersTable, key, row);
}

void StatsExceptionDomain::resetCounters()
{
    db_.eraseAll(kCountersTable);
}

void StatsExceptionDomain::appendException(const observability::ExceptionRecord& record)
{
    std::size_t count = db_.count(kExceptionsTable);
    if (count >= kExceptionCapacity) {
        const std::vector<std::string> keys = db_.keys(kExceptionsTable);
        const std::size_t drop = count - kExceptionCapacity + 1;
        for (std::size_t i = 0; i < drop && i < keys.size(); ++i) {
            db_.erase(kExceptionsTable, keys[i]);
        }
        count = db_.count(kExceptionsTable);
    }
    db_.put(kExceptionsTable, exceptionKey(count + 1), exceptionToRow(record));
}

void StatsExceptionDomain::clearExceptions()
{
    db_.eraseAll(kExceptionsTable);
}

StatsSnapshot StatsExceptionDomain::stats() const
{
    StatsSnapshot snapshot;
    for (const std::string& key : db_.keys(kCountersTable)) {
        Row row;
        if (db_.get(kCountersTable, key, row)) {
            snapshot.counters[key] = static_cast<std::uint64_t>(asInt(row, "value"));
        }
    }
    return snapshot;
}

std::vector<observability::ExceptionRecord> StatsExceptionDomain::recentExceptions(
    std::size_t max) const
{
    std::vector<std::string> keys = db_.keys(kExceptionsTable);
    std::sort(keys.begin(), keys.end());
    const std::size_t take = std::min(max, keys.size());
    std::vector<observability::ExceptionRecord> records;
    records.reserve(take);
    for (std::size_t i = keys.size() - take; i < keys.size(); ++i) {
        Row row;
        if (db_.get(kExceptionsTable, keys[i], row)) {
            records.push_back(rowToException(row));
        }
    }
    return records;
}

std::size_t StatsExceptionDomain::exceptionCount() const
{
    return db_.count(kExceptionsTable);
}

} // namespace syncplayer::serverstate
