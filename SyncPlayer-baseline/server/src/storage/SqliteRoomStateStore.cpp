#include "syncplayer/storage/SqliteRoomStateStore.h"

#include <sqlite3.h>

#include <cstdint>
#include <string>
#include <utility>

namespace syncplayer::storage {
namespace {

StoreStatus sqliteStatus(int rc)
{
    switch (rc) {
    case SQLITE_OK:
    case SQLITE_DONE:
    case SQLITE_ROW:
        return StoreStatus::Ok;
    case SQLITE_BUSY:
    case SQLITE_LOCKED:
        return StoreStatus::TimeoutUnknown;
    case SQLITE_CORRUPT:
    case SQLITE_NOTADB:
        return StoreStatus::Corrupt;
    default:
        return StoreStatus::Unavailable;
    }
}

struct Statement {
    sqlite3_stmt* handle = nullptr;

    ~Statement()
    {
        if (handle != nullptr) {
            sqlite3_finalize(handle);
        }
    }

    bool prepare(sqlite3* db, const char* sql)
    {
        return sqlite3_prepare_v2(db, sql, -1, &handle, nullptr) == SQLITE_OK;
    }
};

} // namespace

SqliteRoomStateStore::SqliteRoomStateStore(std::string path)
    : path_(std::move(path))
{
}

SqliteRoomStateStore::~SqliteRoomStateStore()
{
    close();
}

StoreResult SqliteRoomStateStore::open()
{
    if (db_ != nullptr) {
        return {};
    }

    sqlite3* db = nullptr;
    const int rc = sqlite3_open_v2(
        path_.c_str(), &db,
        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX, nullptr);
    if (rc != SQLITE_OK) {
        std::string detail = db != nullptr ? sqlite3_errmsg(db) : "sqlite open 失败";
        if (db != nullptr) {
            sqlite3_close(db);
        }
        return {sqliteStatus(rc), 0, std::move(detail)};
    }

    db_ = db;
    sqlite3_busy_timeout(db_, 1000);

    const char* setup[] = {
        "PRAGMA journal_mode=WAL",
        "PRAGMA synchronous=FULL",
        "CREATE TABLE IF NOT EXISTS room_state ("
        "room_id INTEGER PRIMARY KEY, revision INTEGER NOT NULL, "
        "epoch INTEGER NOT NULL, payload BLOB NOT NULL)",
    };
    for (const char* sql : setup) {
        StoreResult result = exec(sql);
        if (result.status != StoreStatus::Ok) {
            close();
            return result;
        }
    }
    return {};
}

void SqliteRoomStateStore::close()
{
    if (db_ != nullptr) {
        sqlite3_close(db_);
        db_ = nullptr;
    }
}

StoreLoadResult SqliteRoomStateStore::load(RoomId roomId)
{
    StoreLoadResult result;
    if (db_ == nullptr) {
        result.status = StoreStatus::Unavailable;
        result.detail = "store 未打开";
        return result;
    }

    Statement statement;
    if (!statement.prepare(db_, "SELECT revision, payload FROM room_state WHERE room_id = ?")) {
        result.status = StoreStatus::Unavailable;
        result.detail = sqlite3_errmsg(db_);
        return result;
    }
    sqlite3_bind_int64(statement.handle, 1, static_cast<sqlite3_int64>(roomId));

    const int rc = sqlite3_step(statement.handle);
    if (rc == SQLITE_DONE) {
        result.status = StoreStatus::NotFound;
        return result;
    }
    if (rc != SQLITE_ROW) {
        result.status = sqliteStatus(rc);
        result.detail = sqlite3_errmsg(db_);
        return result;
    }

    result.status = StoreStatus::Ok;
    result.revision = static_cast<std::uint64_t>(sqlite3_column_int64(statement.handle, 0));
    const auto* bytes =
        static_cast<const std::uint8_t*>(sqlite3_column_blob(statement.handle, 1));
    const int count = sqlite3_column_bytes(statement.handle, 1);
    if (count > 0 && bytes != nullptr) {
        result.payload.assign(bytes, bytes + count);
    }
    return result;
}

StoreResult SqliteRoomStateStore::compareAndSwap(const RoomCasRequest& request)
{
    if (db_ == nullptr) {
        return {StoreStatus::Unavailable, 0, "store 未打开"};
    }

    StoreResult begin = exec("BEGIN IMMEDIATE");
    if (begin.status != StoreStatus::Ok) {
        return begin;
    }

    bool exists = false;
    std::uint64_t currentRevision = 0;
    std::uint64_t currentEpoch = 0;
    {
        Statement select;
        if (!select.prepare(db_,
                            "SELECT revision, epoch FROM room_state WHERE room_id = ?")) {
            const std::string detail = sqlite3_errmsg(db_);
            rollback();
            return {StoreStatus::Unavailable, 0, detail};
        }
        sqlite3_bind_int64(select.handle, 1, static_cast<sqlite3_int64>(request.roomId));

        const int rc = sqlite3_step(select.handle);
        if (rc == SQLITE_ROW) {
            exists = true;
            currentRevision =
                static_cast<std::uint64_t>(sqlite3_column_int64(select.handle, 0));
            currentEpoch = static_cast<std::uint64_t>(sqlite3_column_int64(select.handle, 1));
        } else if (rc != SQLITE_DONE) {
            const std::string detail = sqlite3_errmsg(db_);
            rollback();
            return {sqliteStatus(rc), 0, detail};
        }
    }

    if (request.expectedRevision == 0) {
        if (exists) {
            rollback();
            return {StoreStatus::Conflict, currentRevision, "记录已存在"};
        }
    } else if (!exists || currentRevision != request.expectedRevision) {
        rollback();
        return {StoreStatus::Conflict, exists ? currentRevision : 0, "revision 不匹配"};
    }

    if (exists && request.epoch < currentEpoch) {
        rollback();
        return {StoreStatus::NotLeader, currentRevision, "epoch 低于存储任期"};
    }

    const std::uint64_t nextRevision = exists ? currentRevision + 1 : 1;
    {
        Statement write;
        const char* sql =
            exists
                ? "UPDATE room_state SET revision = ?, epoch = ?, payload = ? "
                  "WHERE room_id = ? AND revision = ?"
                : "INSERT INTO room_state (room_id, revision, epoch, payload) "
                  "VALUES (?, ?, ?, ?)";
        if (!write.prepare(db_, sql)) {
            const std::string detail = sqlite3_errmsg(db_);
            rollback();
            return {StoreStatus::Unavailable, 0, detail};
        }

        static const std::uint8_t kEmpty = 0;
        const void* payload = request.payload.empty() ? &kEmpty : request.payload.data();
        int index = 1;
        if (!exists) {
            sqlite3_bind_int64(write.handle, index++,
                               static_cast<sqlite3_int64>(request.roomId));
        }
        sqlite3_bind_int64(write.handle, index++,
                           static_cast<sqlite3_int64>(nextRevision));
        sqlite3_bind_int64(write.handle, index++, static_cast<sqlite3_int64>(request.epoch));
        sqlite3_bind_blob(write.handle, index++, payload,
                          static_cast<int>(request.payload.size()), SQLITE_TRANSIENT);
        if (exists) {
            sqlite3_bind_int64(write.handle, index++,
                               static_cast<sqlite3_int64>(request.roomId));
            sqlite3_bind_int64(write.handle, index++,
                               static_cast<sqlite3_int64>(currentRevision));
        }

        const int rc = sqlite3_step(write.handle);
        if (rc != SQLITE_DONE) {
            const std::string detail = sqlite3_errmsg(db_);
            rollback();
            return {sqliteStatus(rc), 0, detail};
        }
        if (exists && sqlite3_changes(db_) != 1) {
            rollback();
            return {StoreStatus::Conflict, currentRevision, "CAS 更新未命中"};
        }
    }

    StoreResult committed = commit();
    if (committed.status != StoreStatus::Ok) {
        return committed;
    }
    return {StoreStatus::Ok, nextRevision, {}};
}

StoreResult SqliteRoomStateStore::exec(const char* sql)
{
    if (db_ == nullptr) {
        return {StoreStatus::Unavailable, 0, "store 未打开"};
    }
    char* error = nullptr;
    const int rc = sqlite3_exec(db_, sql, nullptr, nullptr, &error);
    std::string detail = error != nullptr ? error : "";
    if (error != nullptr) {
        sqlite3_free(error);
    }
    return {sqliteStatus(rc), 0, std::move(detail)};
}

StoreResult SqliteRoomStateStore::rollback()
{
    return exec("ROLLBACK");
}

StoreResult SqliteRoomStateStore::commit()
{
    StoreResult result = exec("COMMIT");
    if (result.status != StoreStatus::Ok) {
        exec("ROLLBACK");
    }
    return result;
}

} // namespace syncplayer::storage
