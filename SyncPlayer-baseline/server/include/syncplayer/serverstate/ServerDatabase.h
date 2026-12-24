#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace syncplayer::serverstate {

// 服务器内存数据统一抽象：读写、条件查询、批量、事务边界。
// 四个域对象只依赖 IDatabase，不直接接触任何具体后端。

enum class ValueType : std::uint8_t { Null = 0, Int = 1, Real = 2, Text = 3, Bool = 4 };

using Value = std::variant<std::monostate, std::int64_t, double, std::string, bool>;

// 一行数据：字段名 → 值。跨后端时只做字段搬运，不共享内部结构。
struct Row {
    std::map<std::string, Value> fields;
};

struct KeyedRow {
    std::string key;
    Row row;
};

enum class CompareOp : std::uint8_t {
    Eq = 0,
    Ne = 1,
    Lt = 2,
    Le = 3,
    Gt = 4,
    Ge = 5,
    Contains = 6,
};

struct Condition {
    std::string field;
    CompareOp op = CompareOp::Eq;
    Value value;
};

struct Query {
    // 多个条件按 AND 组合。
    std::vector<Condition> conditions;
    // 0 表示不限制。
    std::size_t limit = 0;
    std::size_t offset = 0;
};

// 表结构声明：由各域给出，用于幂等建表与缺列补齐。
enum class ColumnType : std::uint8_t { Int = 0, Real = 1, Text = 2, Bool = 3 };

struct ColumnSpec {
    std::string name;
    ColumnType type = ColumnType::Text;
    bool primaryKey = false;
    bool unique = false;
    bool notNull = false;
    // 可选的默认值表达式（SQL 片段，如 "0"、"''"、"FALSE"）。
    std::string defaultSql;
};

struct TableSpec {
    std::string name;
    std::vector<ColumnSpec> columns;
    // 复合主键按顺序声明；单列主键也可只填这里。
    std::vector<std::string> primaryKey;
};

class IDatabase {
public:
    virtual ~IDatabase() = default;

    virtual const char* backendName() const noexcept = 0;
    // 后端是否可用（占位后端返回 false，调用方据此回退内存）。
    virtual bool available() const noexcept = 0;

    // 幂等建表：已存在则不动，缺列补 ALTER。可重复调用。
    virtual bool ensureSchema(const std::vector<TableSpec>& tables) = 0;

    virtual bool put(std::string_view table, std::string_view key, const Row& row) = 0;
    virtual bool putBatch(std::string_view table,
                          const std::vector<KeyedRow>& rows) = 0;
    virtual bool get(std::string_view table, std::string_view key, Row& out) const = 0;
    virtual bool erase(std::string_view table, std::string_view key) = 0;
    virtual std::size_t eraseAll(std::string_view table) = 0;

    virtual std::vector<Row> query(std::string_view table,
                                   const Query& query) const = 0;
    virtual std::vector<std::string> queryKeys(std::string_view table,
                                               const Query& query) const = 0;
    virtual std::size_t count(std::string_view table) const = 0;
    virtual std::vector<std::string> keys(std::string_view table) const = 0;

    // 事务边界：begin 后读写都在事务视图内，commit 落盘，rollback 丢弃。
    virtual void beginTransaction() = 0;
    virtual void commit() = 0;
    virtual void rollback() = 0;
    virtual bool inTransaction() const noexcept = 0;
};

// 内存后端（默认实现）：进程内 KV 表，事务用工作副本实现。
class MemoryDatabase final : public IDatabase {
public:
    const char* backendName() const noexcept override { return "memory"; }
    bool available() const noexcept override { return true; }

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
    bool inTransaction() const noexcept override;

private:
    using Table = std::map<std::string, Row>;

    const Table* tableFor(std::string_view table) const;
    Table* mutableTableFor(std::string_view table);

    mutable std::mutex mutex_;
    std::map<std::string, Table> tables_;
    // 事务工作副本：只在 begin..commit/rollback 期间有效。
    std::map<std::string, Table> staged_;
    bool inTransaction_ = false;
};

// SQLite 后端占位：接口与内存一致；实际落盘后续复用仓库现有 SQLite 存储实现。
// 当前不引入 SQLite 依赖，available() 返回 false。
class SqliteDatabase final : public IDatabase {
public:
    const char* backendName() const noexcept override { return "sqlite"; }
    bool available() const noexcept override { return false; }

    bool ensureSchema(const std::vector<TableSpec>&) override { return false; }
    bool put(std::string_view, std::string_view, const Row&) override { return false; }
    bool putBatch(std::string_view, const std::vector<KeyedRow>&) override { return false; }
    bool get(std::string_view, std::string_view, Row&) const override { return false; }
    bool erase(std::string_view, std::string_view) override { return false; }
    std::size_t eraseAll(std::string_view) override { return 0; }
    std::vector<Row> query(std::string_view, const Query&) const override { return {}; }
    std::vector<std::string> queryKeys(std::string_view, const Query&) const override
    {
        return {};
    }
    std::size_t count(std::string_view) const override { return 0; }
    std::vector<std::string> keys(std::string_view) const override { return {}; }
    void beginTransaction() override {}
    void commit() override {}
    void rollback() override {}
    bool inTransaction() const noexcept override { return false; }
};

// Postgres 后端占位：真实实现见 PostgresDatabase.h（QPSQL，需显式配置）。
// 这里只保证未配置后端时同一接口可回退，available() 返回 false。
class PostgresPlaceholderDatabase final : public IDatabase {
public:
    const char* backendName() const noexcept override { return "postgres"; }
    bool available() const noexcept override { return false; }

    bool ensureSchema(const std::vector<TableSpec>&) override { return false; }
    bool put(std::string_view, std::string_view, const Row&) override { return false; }
    bool putBatch(std::string_view, const std::vector<KeyedRow>&) override { return false; }
    bool get(std::string_view, std::string_view, Row&) const override { return false; }
    bool erase(std::string_view, std::string_view) override { return false; }
    std::size_t eraseAll(std::string_view) override { return 0; }
    std::vector<Row> query(std::string_view, const Query&) const override { return {}; }
    std::vector<std::string> queryKeys(std::string_view, const Query&) const override
    {
        return {};
    }
    std::size_t count(std::string_view) const override { return 0; }
    std::vector<std::string> keys(std::string_view) const override { return {}; }
    void beginTransaction() override {}
    void commit() override {}
    void rollback() override {}
    bool inTransaction() const noexcept override { return false; }
};

enum class DatabaseBackend : std::uint8_t { Memory = 0, Sqlite = 1, Postgres = 2 };

// 后端选择：未指定/不可用时回退内存后端（默认实现）。
std::unique_ptr<IDatabase> createDatabase(DatabaseBackend backend);
std::unique_ptr<IDatabase> createDatabase(const std::string& backendName);

} // namespace syncplayer::serverstate
