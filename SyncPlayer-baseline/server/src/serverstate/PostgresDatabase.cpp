#include "syncplayer/serverstate/PostgresDatabase.h"

#include <QSqlError>
#include <QSqlQuery>
#include <QSqlRecord>
#include <QString>
#include <QStringList>
#include <QVariant>

#include <cstdlib>
#include <sstream>

namespace syncplayer::serverstate {
namespace {

const char* kDriver = "QPSQL";

std::string envOr(const char* name, const std::string& fallback)
{
    const char* value = std::getenv(name);
    return value == nullptr || *value == '\0' ? fallback : std::string(value);
}

bool envFlag(const char* name, bool fallback)
{
    const char* value = std::getenv(name);
    if (value == nullptr || *value == '\0') {
        return fallback;
    }
    const std::string text(value);
    return text == "1" || text == "true" || text == "TRUE" || text == "on";
}

std::string quoteIdent(const std::string& name)
{
    std::string quoted;
    quoted.reserve(name.size() + 2);
    quoted.push_back('"');
    for (const char ch : name) {
        if (ch == '"') {
            quoted.push_back('"');
        }
        quoted.push_back(ch);
    }
    quoted.push_back('"');
    return quoted;
}

std::string columnSqlType(ColumnType type)
{
    switch (type) {
    case ColumnType::Int:
        return "BIGINT";
    case ColumnType::Real:
        return "DOUBLE PRECISION";
    case ColumnType::Text:
        return "TEXT";
    case ColumnType::Bool:
        return "BOOLEAN";
    }
    return "TEXT";
}

QVariant toVariant(const Value& value)
{
    if (std::holds_alternative<std::monostate>(value)) {
        return QVariant();
    }
    if (const auto* v = std::get_if<std::int64_t>(&value)) {
        return QVariant(static_cast<qlonglong>(*v));
    }
    if (const auto* v = std::get_if<double>(&value)) {
        return QVariant(*v);
    }
    if (const auto* v = std::get_if<std::string>(&value)) {
        return QVariant(QString::fromStdString(*v));
    }
    if (const auto* v = std::get_if<bool>(&value)) {
        return QVariant(*v);
    }
    return QVariant();
}

Value fromVariant(const QVariant& value)
{
    if (!value.isValid() || value.isNull()) {
        return Value{};
    }
    switch (value.type()) {
    case QVariant::Bool:
        return value.toBool();
    case QVariant::Int:
    case QVariant::LongLong:
    case QVariant::UInt:
    case QVariant::ULongLong:
        return static_cast<std::int64_t>(value.toLongLong());
    case QVariant::Double:
        return value.toDouble();
    default:
        return value.toString().toStdString();
    }
}

std::string compareSql(CompareOp op)
{
    switch (op) {
    case CompareOp::Eq:
        return "=";
    case CompareOp::Ne:
        return "<>";
    case CompareOp::Lt:
        return "<";
    case CompareOp::Le:
        return "<=";
    case CompareOp::Gt:
        return ">";
    case CompareOp::Ge:
        return ">=";
    case CompareOp::Contains:
        return "LIKE";
    }
    return "=";
}

} // namespace

PostgresConfig postgresConfigFromEnvironment()
{
    PostgresConfig config;
    config.enabled = envFlag("SP_DB_ENABLED", false);
    config.host = envOr("SP_DB_HOST", config.host);
    const std::string port = envOr("SP_DB_PORT", std::to_string(config.port));
    config.port = std::atoi(port.c_str());
    config.database = envOr("SP_DB_NAME", config.database);
    config.user = envOr("SP_DB_USER", config.user);
    config.password = envOr("SP_DB_PASSWORD", config.password);
    config.schema = envOr("SP_DB_SCHEMA", config.schema);
    return config;
}

PostgresConfig postgresConfigFromMap(const std::map<std::string, std::string>& values)
{
    PostgresConfig config;
    const auto read = [&values](const char* key, const std::string& fallback) {
        const auto it = values.find(key);
        return it == values.end() || it->second.empty() ? fallback : it->second;
    };
    const std::string enabled = read("enabled", "0");
    config.enabled = enabled == "1" || enabled == "true" || enabled == "TRUE";
    config.host = read("host", config.host);
    config.port = std::atoi(read("port", std::to_string(config.port)).c_str());
    config.database = read("name", config.database);
    config.user = read("user", config.user);
    config.password = read("password", config.password);
    config.schema = read("schema", config.schema);
    return config;
}

PostgresDatabase::PostgresDatabase(PostgresConfig config, std::string connectionName)
    : config_(std::move(config))
    , connectionName_(connectionName)
{
    if (connectionName_.empty()) {
        std::ostringstream stream;
        stream << "sp_pg_" << this;
        connectionName_ = stream.str();
    }
    ensureOpen();
}

PostgresDatabase::~PostgresDatabase()
{
    if (db_.isOpen()) {
        db_.close();
    }
    db_ = QSqlDatabase();
    if (!connectionName_.empty() && QSqlDatabase::contains(QString::fromStdString(connectionName_))) {
        QSqlDatabase::removeDatabase(QString::fromStdString(connectionName_));
    }
}

bool PostgresDatabase::ensureOpen() const
{
    if (open_) {
        return true;
    }
    if (!QSqlDatabase::isDriverAvailable(QString::fromLatin1(kDriver))) {
        errorText_ = "QPSQL driver missing (qsqlpsql.dll)";
        return false;
    }
    const QString name = QString::fromStdString(connectionName_);
    db_ = QSqlDatabase::contains(name) ? QSqlDatabase::database(name, false)
                                       : QSqlDatabase::addDatabase(QString::fromLatin1(kDriver), name);
    db_.setHostName(QString::fromStdString(config_.host));
    db_.setPort(config_.port);
    db_.setDatabaseName(QString::fromStdString(config_.database));
    db_.setUserName(QString::fromStdString(config_.user));
    db_.setPassword(QString::fromStdString(config_.password));
    db_.setConnectOptions(QStringLiteral("connect_timeout=%1").arg(config_.connectTimeoutSec));
    if (!db_.open()) {
        errorText_ = db_.lastError().text().toStdString();
        db_ = QSqlDatabase();
        if (QSqlDatabase::contains(name)) {
            QSqlDatabase::removeDatabase(name);
        }
        return false;
    }
    open_ = true;
    QSqlQuery query(db_);
    if (!config_.schema.empty()) {
        if (!query.exec(QString::fromStdString("SET search_path TO " + quoteIdent(config_.schema)))) {
            errorText_ = query.lastError().text().toStdString();
        }
    }
    return true;
}

std::string PostgresDatabase::qualified(std::string_view table) const
{
    if (config_.schema.empty()) {
        return quoteIdent(std::string(table));
    }
    return quoteIdent(config_.schema) + "." + quoteIdent(std::string(table));
}

const TableSpec* PostgresDatabase::specFor(std::string_view table) const
{
    const auto it = specs_.find(std::string(table));
    return it == specs_.end() ? nullptr : &it->second;
}

std::string PostgresDatabase::keyColumn(std::string_view table) const
{
    const TableSpec* spec = specFor(table);
    if (spec == nullptr || spec->primaryKey.empty()) {
        return "id";
    }
    return spec->primaryKey.front();
}

bool PostgresDatabase::ensureSchema(const std::vector<TableSpec>& tables)
{
    if (!ensureOpen()) {
        return false;
    }
    QSqlQuery query(db_);
    if (!config_.schema.empty()) {
        if (!query.exec(QString::fromStdString(
                "CREATE SCHEMA IF NOT EXISTS " + quoteIdent(config_.schema)))) {
            errorText_ = query.lastError().text().toStdString();
            return false;
        }
    }
    for (const TableSpec& table : tables) {
        specs_[table.name] = table;
        std::string create = "CREATE TABLE IF NOT EXISTS " + qualified(table.name) + " (";
        for (std::size_t i = 0; i < table.columns.size(); ++i) {
            const ColumnSpec& column = table.columns[i];
            if (i != 0) {
                create += ", ";
            }
            create += quoteIdent(column.name) + " " + columnSqlType(column.type);
            if (column.notNull) {
                create += " NOT NULL";
            }
            if (!column.defaultSql.empty()) {
                create += " DEFAULT " + column.defaultSql;
            }
            if (column.unique) {
                create += " UNIQUE";
            }
        }
        if (!table.primaryKey.empty()) {
            create += ", PRIMARY KEY (";
            for (std::size_t i = 0; i < table.primaryKey.size(); ++i) {
                if (i != 0) {
                    create += ", ";
                }
                create += quoteIdent(table.primaryKey[i]);
            }
            create += ")";
        }
        create += ")";
        if (!query.exec(QString::fromStdString(create))) {
            errorText_ = query.lastError().text().toStdString();
            return false;
        }
        // 缺列补齐：只补列与默认值，避免对已有行做 NOT NULL 收紧。
        for (const ColumnSpec& column : table.columns) {
            std::string alter = "ALTER TABLE " + qualified(table.name) +
                                " ADD COLUMN IF NOT EXISTS " + quoteIdent(column.name) +
                                " " + columnSqlType(column.type);
            if (!column.defaultSql.empty()) {
                alter += " DEFAULT " + column.defaultSql;
            }
            if (!query.exec(QString::fromStdString(alter))) {
                errorText_ = query.lastError().text().toStdString();
                return false;
            }
        }
    }
    return true;
}

bool PostgresDatabase::put(std::string_view table, std::string_view key, const Row& row)
{
    if (!ensureOpen()) {
        return false;
    }
    const TableSpec* spec = specFor(table);
    if (spec == nullptr) {
        errorText_ = "table schema not declared: " + std::string(table);
        return false;
    }
    const std::string keyName = keyColumn(table);
    std::vector<std::string> used;
    std::vector<Value> binds;
    used.push_back(keyName);
    const auto keyIt = row.fields.find(keyName);
    if (keyIt != row.fields.end()) {
        binds.push_back(keyIt->second);
    } else {
        const ColumnSpec* keySpec = nullptr;
        for (const ColumnSpec& column : spec->columns) {
            if (column.name == keyName) {
                keySpec = &column;
                break;
            }
        }
        if (keySpec != nullptr && keySpec->type == ColumnType::Int) {
            binds.push_back(static_cast<std::int64_t>(std::atoll(std::string(key).c_str())));
        } else {
            binds.push_back(std::string(key));
        }
    }
    // 只写声明过的列，避免把未知字段带进 SQL。
    for (const auto& entry : row.fields) {
        if (entry.first == keyName) {
            continue;
        }
        for (const ColumnSpec& column : spec->columns) {
            if (column.name == entry.first) {
                used.push_back(entry.first);
                binds.push_back(entry.second);
                break;
            }
        }
    }
    std::string sql = "INSERT INTO " + qualified(table) + " (";
    for (std::size_t i = 0; i < used.size(); ++i) {
        if (i != 0) {
            sql += ", ";
        }
        sql += quoteIdent(used[i]);
    }
    sql += ") VALUES (";
    for (std::size_t i = 0; i < used.size(); ++i) {
        sql += i == 0 ? "?" : ", ?";
    }
    sql += ") ON CONFLICT (" + quoteIdent(keyName) + ") ";
    if (used.size() == 1) {
        sql += "DO NOTHING";
    } else {
        sql += "DO UPDATE SET ";
        for (std::size_t i = 1; i < used.size(); ++i) {
            if (i != 1) {
                sql += ", ";
            }
            sql += quoteIdent(used[i]) + " = EXCLUDED." + quoteIdent(used[i]);
        }
    }
    QSqlQuery query(db_);
    if (!query.prepare(QString::fromStdString(sql))) {
        errorText_ = query.lastError().text().toStdString();
        return false;
    }
    for (const Value& value : binds) {
        query.addBindValue(toVariant(value));
    }
    if (!query.exec()) {
        errorText_ = query.lastError().text().toStdString();
        return false;
    }
    return true;
}

bool PostgresDatabase::putBatch(std::string_view table, const std::vector<KeyedRow>& rows)
{
    if (!ensureOpen()) {
        return false;
    }
    const bool ownTransaction = !inTransaction_;
    if (ownTransaction) {
        beginTransaction();
    }
    for (const KeyedRow& entry : rows) {
        if (!put(table, entry.key, entry.row)) {
            if (ownTransaction) {
                rollback();
            }
            return false;
        }
    }
    if (ownTransaction) {
        commit();
    }
    return true;
}

bool PostgresDatabase::get(std::string_view table, std::string_view key, Row& out) const
{
    if (!ensureOpen()) {
        return false;
    }
    const std::string keyName = keyColumn(table);
    Value keyValue{std::string(key)};
    if (const TableSpec* spec = specFor(table)) {
        for (const ColumnSpec& column : spec->columns) {
            if (column.name == keyName && column.type == ColumnType::Int) {
                keyValue = static_cast<std::int64_t>(std::atoll(std::string(key).c_str()));
                break;
            }
        }
    }
    const std::string sql = "SELECT * FROM " + qualified(table) + " WHERE " +
                            quoteIdent(keyName) + " = ?";
    QSqlQuery query(db_);
    if (!query.prepare(QString::fromStdString(sql))) {
        errorText_ = query.lastError().text().toStdString();
        return false;
    }
    query.addBindValue(toVariant(keyValue));
    if (!query.exec()) {
        errorText_ = query.lastError().text().toStdString();
        return false;
    }
    if (!query.next()) {
        return false;
    }
    const QSqlRecord record = query.record();
    out = Row{};
    for (int i = 0; i < record.count(); ++i) {
        out.fields[record.fieldName(i).toStdString()] = fromVariant(record.value(i));
    }
    return true;
}

bool PostgresDatabase::erase(std::string_view table, std::string_view key)
{
    if (!ensureOpen()) {
        return false;
    }
    const std::string keyName = keyColumn(table);
    Value keyValue{std::string(key)};
    if (const TableSpec* spec = specFor(table)) {
        for (const ColumnSpec& column : spec->columns) {
            if (column.name == keyName && column.type == ColumnType::Int) {
                keyValue = static_cast<std::int64_t>(std::atoll(std::string(key).c_str()));
                break;
            }
        }
    }
    QSqlQuery query(db_);
    const std::string sql = "DELETE FROM " + qualified(table) + " WHERE " +
                            quoteIdent(keyName) + " = ?";
    if (!query.prepare(QString::fromStdString(sql))) {
        errorText_ = query.lastError().text().toStdString();
        return false;
    }
    query.addBindValue(toVariant(keyValue));
    if (!query.exec()) {
        errorText_ = query.lastError().text().toStdString();
        return false;
    }
    return query.numRowsAffected() > 0;
}

std::size_t PostgresDatabase::eraseAll(std::string_view table)
{
    if (!ensureOpen()) {
        return 0;
    }
    QSqlQuery query(db_);
    if (!query.exec(QString::fromStdString("DELETE FROM " + qualified(table)))) {
        errorText_ = query.lastError().text().toStdString();
        return 0;
    }
    return static_cast<std::size_t>(query.numRowsAffected());
}

std::vector<Row> PostgresDatabase::query(std::string_view table, const Query& querySpec) const
{
    std::vector<Row> rows;
    if (!ensureOpen()) {
        return rows;
    }
    std::string sql = "SELECT * FROM " + qualified(table);
    if (!querySpec.conditions.empty()) {
        sql += " WHERE ";
        for (std::size_t i = 0; i < querySpec.conditions.size(); ++i) {
            const Condition& condition = querySpec.conditions[i];
            if (i != 0) {
                sql += " AND ";
            }
            sql += quoteIdent(condition.field) + " " + compareSql(condition.op) + " ?";
        }
    }
    sql += " ORDER BY " + quoteIdent(keyColumn(table));
    if (querySpec.limit != 0) {
        sql += " LIMIT " + std::to_string(querySpec.limit);
    } else if (querySpec.offset != 0) {
        sql += " LIMIT ALL";
    }
    if (querySpec.offset != 0) {
        sql += " OFFSET " + std::to_string(querySpec.offset);
    }
    QSqlQuery dbQuery(db_);
    if (!dbQuery.prepare(QString::fromStdString(sql))) {
        errorText_ = dbQuery.lastError().text().toStdString();
        return rows;
    }
    for (const Condition& condition : querySpec.conditions) {
        Value value = condition.value;
        if (condition.op == CompareOp::Contains) {
            if (const auto* text = std::get_if<std::string>(&value)) {
                value = std::string("%") + *text + "%";
            }
        }
        dbQuery.addBindValue(toVariant(value));
    }
    if (!dbQuery.exec()) {
        errorText_ = dbQuery.lastError().text().toStdString();
        return rows;
    }
    while (dbQuery.next()) {
        const QSqlRecord record = dbQuery.record();
        Row row;
        for (int i = 0; i < record.count(); ++i) {
            row.fields[record.fieldName(i).toStdString()] = fromVariant(record.value(i));
        }
        rows.push_back(std::move(row));
    }
    return rows;
}

std::vector<std::string> PostgresDatabase::queryKeys(std::string_view table,
                                                     const Query& querySpec) const
{
    std::vector<std::string> result;
    if (!ensureOpen()) {
        return result;
    }
    std::string sql = "SELECT " + quoteIdent(keyColumn(table)) + " FROM " + qualified(table);
    if (!querySpec.conditions.empty()) {
        sql += " WHERE ";
        for (std::size_t i = 0; i < querySpec.conditions.size(); ++i) {
            const Condition& condition = querySpec.conditions[i];
            if (i != 0) {
                sql += " AND ";
            }
            sql += quoteIdent(condition.field) + " " + compareSql(condition.op) + " ?";
        }
    }
    sql += " ORDER BY " + quoteIdent(keyColumn(table));
    if (querySpec.limit != 0) {
        sql += " LIMIT " + std::to_string(querySpec.limit);
    }
    if (querySpec.offset != 0) {
        sql += " OFFSET " + std::to_string(querySpec.offset);
    }
    QSqlQuery dbQuery(db_);
    if (!dbQuery.prepare(QString::fromStdString(sql))) {
        errorText_ = dbQuery.lastError().text().toStdString();
        return result;
    }
    for (const Condition& condition : querySpec.conditions) {
        Value value = condition.value;
        if (condition.op == CompareOp::Contains) {
            if (const auto* text = std::get_if<std::string>(&value)) {
                value = std::string("%") + *text + "%";
            }
        }
        dbQuery.addBindValue(toVariant(value));
    }
    if (!dbQuery.exec()) {
        errorText_ = dbQuery.lastError().text().toStdString();
        return result;
    }
    while (dbQuery.next()) {
        result.push_back(dbQuery.value(0).toString().toStdString());
    }
    return result;
}

std::size_t PostgresDatabase::count(std::string_view table) const
{
    if (!ensureOpen()) {
        return 0;
    }
    QSqlQuery query(db_);
    if (!query.exec(QString::fromStdString("SELECT COUNT(*) FROM " + qualified(table))) ||
        !query.next()) {
        errorText_ = query.lastError().text().toStdString();
        return 0;
    }
    return static_cast<std::size_t>(query.value(0).toLongLong());
}

std::vector<std::string> PostgresDatabase::keys(std::string_view table) const
{
    std::vector<std::string> result;
    if (!ensureOpen()) {
        return result;
    }
    QSqlQuery query(db_);
    const std::string sql = "SELECT " + quoteIdent(keyColumn(table)) + " FROM " +
                            qualified(table) + " ORDER BY " + quoteIdent(keyColumn(table));
    if (!query.exec(QString::fromStdString(sql))) {
        errorText_ = query.lastError().text().toStdString();
        return result;
    }
    while (query.next()) {
        result.push_back(query.value(0).toString().toStdString());
    }
    return result;
}

void PostgresDatabase::beginTransaction()
{
    if (!ensureOpen() || inTransaction_) {
        return;
    }
    inTransaction_ = db_.transaction();
}

void PostgresDatabase::commit()
{
    if (!inTransaction_) {
        return;
    }
    if (!db_.commit()) {
        errorText_ = db_.lastError().text().toStdString();
    }
    inTransaction_ = false;
}

void PostgresDatabase::rollback()
{
    if (!inTransaction_) {
        return;
    }
    db_.rollback();
    inTransaction_ = false;
}

} // namespace syncplayer::serverstate
