#pragma once

#include <map>
#include <string>

#include <QSqlDatabase>

#include "syncplayer/serverstate/ServerDatabase.h"

namespace syncplayer::serverstate {

// Postgres 连接参数：键形式与示例库 [database] 一致（host/port/name/user/password），
// 另加 schema；敏感项由配置文件或环境变量提供，代码里不写死。
struct PostgresConfig {
    bool enabled = false;
    std::string host = "127.0.0.1";
    int port = 5432;
    std::string database = "superplayer_platform_v2";
    std::string user = "postgres";
    std::string password;
    std::string schema = "public";
    int connectTimeoutSec = 3;
};

// 从环境变量读取：SP_DB_ENABLED/HOST/PORT/NAME/USER/PASSWORD/SCHEMA。
PostgresConfig postgresConfigFromEnvironment();
// 从 ini [database] 键值读取（name 即数据库名，可为空由调用方回退）。
PostgresConfig postgresConfigFromMap(const std::map<std::string, std::string>& values);

// QPSQL 真实后端：同一 IDatabase 接口，表结构与四个域对象一致。
// 建表幂等：CREATE TABLE IF NOT EXISTS + 缺列 ALTER ... ADD COLUMN IF NOT EXISTS。
class PostgresDatabase final : public IDatabase {
public:
    explicit PostgresDatabase(PostgresConfig config,
                              std::string connectionName = std::string());
    ~PostgresDatabase() override;

    PostgresDatabase(const PostgresDatabase&) = delete;
    PostgresDatabase& operator=(const PostgresDatabase&) = delete;

    const char* backendName() const noexcept override { return "postgres"; }
    bool available() const noexcept override { return open_; }
    const std::string& errorText() const noexcept { return errorText_; }

    bool ensureSchema(const std::vector<TableSpec>& tables) override;

    bool put(std::string_view table, std::string_view key, const Row& row) override;
    bool putBatch(std::string_view table, const std::vector<KeyedRow>& rows) override;
    bool get(std::string_view table, std::string_view key, Row& out) const override;
    bool erase(std::string_view table, std::string_view key) override;
    std::size_t eraseAll(std::string_view table) override;

    std::vector<Row> query(std::string_view table, const Query& query) const override;
    std::vector<std::string> queryKeys(std::string_view table,
                                       const Query& query) const override;
    std::size_t count(std::string_view table) const override;
    std::vector<std::string> keys(std::string_view table) const override;

    void beginTransaction() override;
    void commit() override;
    void rollback() override;
    bool inTransaction() const noexcept override { return inTransaction_; }

private:
    bool ensureOpen() const;
    std::string qualified(std::string_view table) const;
    const TableSpec* specFor(std::string_view table) const;
    std::string keyColumn(std::string_view table) const;

    PostgresConfig config_;
    std::string connectionName_;
    std::map<std::string, TableSpec> specs_;
    mutable QSqlDatabase db_;
    mutable bool open_ = false;
    mutable bool inTransaction_ = false;
    mutable std::string errorText_;
};

} // namespace syncplayer::serverstate
