#include "syncplayer/serverstate/ServerDatabase.h"

#include <algorithm>
#include <utility>

namespace syncplayer::serverstate {
namespace {

bool isNumeric(const Value& value)
{
    return std::holds_alternative<std::int64_t>(value) ||
           std::holds_alternative<double>(value) ||
           std::holds_alternative<bool>(value);
}

long double asNumber(const Value& value)
{
    if (const auto* v = std::get_if<std::int64_t>(&value)) {
        return static_cast<long double>(*v);
    }
    if (const auto* v = std::get_if<double>(&value)) {
        return static_cast<long double>(*v);
    }
    if (const auto* v = std::get_if<bool>(&value)) {
        return *v ? 1.0L : 0.0L;
    }
    return 0.0L;
}

const std::string* asText(const Value& value)
{
    return std::get_if<std::string>(&value);
}

bool equalsValue(const Value& lhs, const Value& rhs)
{
    if (lhs.index() != rhs.index()) {
        if (isNumeric(lhs) && isNumeric(rhs)) {
            return asNumber(lhs) == asNumber(rhs);
        }
        return false;
    }
    if (std::holds_alternative<std::monostate>(lhs)) {
        return true;
    }
    if (isNumeric(lhs)) {
        return asNumber(lhs) == asNumber(rhs);
    }
    if (const auto* l = asText(lhs)) {
        return *l == *asText(rhs);
    }
    return false;
}

bool matches(const Row& row, const Condition& condition)
{
    const auto it = row.fields.find(condition.field);
    const Value missing;
    const Value& lhs = it == row.fields.end() ? missing : it->second;
    const Value& rhs = condition.value;
    switch (condition.op) {
    case CompareOp::Eq:
        return equalsValue(lhs, rhs);
    case CompareOp::Ne:
        return !equalsValue(lhs, rhs);
    case CompareOp::Contains: {
        const std::string* l = asText(lhs);
        const std::string* r = asText(rhs);
        return l != nullptr && r != nullptr && l->find(*r) != std::string::npos;
    }
    case CompareOp::Lt:
    case CompareOp::Le:
    case CompareOp::Gt:
    case CompareOp::Ge: {
        if (!isNumeric(lhs) || !isNumeric(rhs)) {
            const std::string* l = asText(lhs);
            const std::string* r = asText(rhs);
            if (l == nullptr || r == nullptr) {
                return false;
            }
            const int cmp = l->compare(*r);
            switch (condition.op) {
            case CompareOp::Lt: return cmp < 0;
            case CompareOp::Le: return cmp <= 0;
            case CompareOp::Gt: return cmp > 0;
            case CompareOp::Ge: return cmp >= 0;
            default: return false;
            }
        }
        const long double l = asNumber(lhs);
        const long double r = asNumber(rhs);
        switch (condition.op) {
        case CompareOp::Lt: return l < r;
        case CompareOp::Le: return l <= r;
        case CompareOp::Gt: return l > r;
        case CompareOp::Ge: return l >= r;
        default: return false;
        }
    }
    }
    return false;
}

bool matchesAll(const Row& row, const Query& query)
{
    for (const Condition& condition : query.conditions) {
        if (!matches(row, condition)) {
            return false;
        }
    }
    return true;
}

} // namespace

const MemoryDatabase::Table* MemoryDatabase::tableFor(std::string_view table) const
{
    const auto& source = inTransaction_ ? staged_ : tables_;
    const auto it = source.find(std::string(table));
    return it == source.end() ? nullptr : &it->second;
}

MemoryDatabase::Table* MemoryDatabase::mutableTableFor(std::string_view table)
{
    auto& source = inTransaction_ ? staged_ : tables_;
    return &source[std::string(table)];
}

bool MemoryDatabase::ensureSchema(const std::vector<TableSpec>&)
{
    // 内存后端不需要建表；表在首次写入时按需出现。
    return true;
}

bool MemoryDatabase::put(std::string_view table, std::string_view key, const Row& row){
    std::lock_guard<std::mutex> lock(mutex_);
    (*mutableTableFor(table))[std::string(key)] = row;
    return true;
}

bool MemoryDatabase::putBatch(std::string_view table, const std::vector<KeyedRow>& rows)
{
    std::lock_guard<std::mutex> lock(mutex_);
    Table* target = mutableTableFor(table);
    for (const KeyedRow& entry : rows) {
        (*target)[entry.key] = entry.row;
    }
    return true;
}

bool MemoryDatabase::get(std::string_view table, std::string_view key, Row& out) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    const Table* target = tableFor(table);
    if (target == nullptr) {
        return false;
    }
    const auto it = target->find(std::string(key));
    if (it == target->end()) {
        return false;
    }
    out = it->second;
    return true;
}

bool MemoryDatabase::erase(std::string_view table, std::string_view key)
{
    std::lock_guard<std::mutex> lock(mutex_);
    Table* target = mutableTableFor(table);
    return target->erase(std::string(key)) > 0;
}

std::size_t MemoryDatabase::eraseAll(std::string_view table)
{
    std::lock_guard<std::mutex> lock(mutex_);
    Table* target = mutableTableFor(table);
    const std::size_t removed = target->size();
    target->clear();
    return removed;
}

std::vector<Row> MemoryDatabase::query(std::string_view table, const Query& query) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<Row> result;
    const Table* target = tableFor(table);
    if (target == nullptr) {
        return result;
    }
    std::size_t skipped = 0;
    for (const auto& entry : *target) {
        if (!matchesAll(entry.second, query)) {
            continue;
        }
        if (skipped < query.offset) {
            ++skipped;
            continue;
        }
        if (query.limit != 0 && result.size() >= query.limit) {
            break;
        }
        result.push_back(entry.second);
    }
    return result;
}

std::vector<std::string> MemoryDatabase::queryKeys(std::string_view table,
                                                   const Query& query) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::string> result;
    const Table* target = tableFor(table);
    if (target == nullptr) {
        return result;
    }
    std::size_t skipped = 0;
    for (const auto& entry : *target) {
        if (!matchesAll(entry.second, query)) {
            continue;
        }
        if (skipped < query.offset) {
            ++skipped;
            continue;
        }
        if (query.limit != 0 && result.size() >= query.limit) {
            break;
        }
        result.push_back(entry.first);
    }
    return result;
}

std::size_t MemoryDatabase::count(std::string_view table) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    const Table* target = tableFor(table);
    return target == nullptr ? 0 : target->size();
}

std::vector<std::string> MemoryDatabase::keys(std::string_view table) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::string> result;
    const Table* target = tableFor(table);
    if (target == nullptr) {
        return result;
    }
    result.reserve(target->size());
    for (const auto& entry : *target) {
        result.push_back(entry.first);
    }
    return result;
}

void MemoryDatabase::beginTransaction()
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (inTransaction_) {
        return;
    }
    staged_ = tables_;
    inTransaction_ = true;
}

void MemoryDatabase::commit()
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!inTransaction_) {
        return;
    }
    tables_ = std::move(staged_);
    staged_.clear();
    inTransaction_ = false;
}

void MemoryDatabase::rollback()
{
    std::lock_guard<std::mutex> lock(mutex_);
    staged_.clear();
    inTransaction_ = false;
}

bool MemoryDatabase::inTransaction() const noexcept
{
    std::lock_guard<std::mutex> lock(mutex_);
    return inTransaction_;
}

std::unique_ptr<IDatabase> createDatabase(DatabaseBackend backend)
{
    switch (backend) {
    case DatabaseBackend::Sqlite:
        return std::make_unique<SqliteDatabase>();
    case DatabaseBackend::Postgres:
        return std::make_unique<PostgresPlaceholderDatabase>();
    case DatabaseBackend::Memory:
        break;
    }
    return std::make_unique<MemoryDatabase>();
}

std::unique_ptr<IDatabase> createDatabase(const std::string& backendName)
{
    if (backendName == "sqlite") {
        return createDatabase(DatabaseBackend::Sqlite);
    }
    if (backendName == "postgres" || backendName == "postgresql") {
        return createDatabase(DatabaseBackend::Postgres);
    }
    return createDatabase(DatabaseBackend::Memory);
}

} // namespace syncplayer::serverstate
