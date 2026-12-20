#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

#include <QByteArray>
#include <QCommandLineOption>
#include <QCommandLineParser>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QMetaType>
#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>
#include <QString>
#include <QVariant>

#include "SharePanel/Group/GroupDirectory.h"
#include "PostgresSchema.h"

namespace {

using sc::GroupDirectory;
using sc::GroupStoreOptions;

struct ProgramTypeRow {
    qint64 id = 0;
    QString name;
    QString attributes;
    qint64 createdUs = 0;
};

struct GroupRow {
    QString account;
    qint64 groupId = 0;
    QString displayName;
    QByteArray passwordSalt;
    QByteArray passwordHash;
    int iterations = 0;
    qint64 createdUs = 0;
    int enabled = 1;
    qint64 programTypeId = 0;
};

struct AdministratorRow {
    QString account;
    QString displayName;
    int role = 0;
    QByteArray passwordSalt;
    QByteArray passwordHash;
    int iterations = 0;
    qint64 createdUs = 0;
    int enabled = 1;
    qint64 groupId = 0;
};

struct ClientAccountRow {
    QString account;
    QString guid;
    qint64 groupId = 0;
    QString displayName;
    QByteArray passwordSalt;
    QByteArray passwordHash;
    int iterations = 0;
    int enabled = 1;
    qint64 createdUs = 0;
    qint64 programTypeId = 0;
    int groupRole = 0;
};

struct SourceData {
    std::vector<ProgramTypeRow> programTypes;
    std::vector<GroupRow> groups;
    std::vector<AdministratorRow> administrators;
    std::vector<ClientAccountRow> clientAccounts;
};

struct DbHandle {
    QString connectionName;
    QSqlDatabase db;
};

DbHandle openHandle(const QString& driver, const QString& connectionName) {
    DbHandle handle;
    handle.connectionName = connectionName;
    handle.db = QSqlDatabase::addDatabase(driver, connectionName);
    return handle;
}

void closeHandle(DbHandle* handle) {
    if (!handle) {
        return;
    }
    if (handle->db.isValid()) {
        handle->db.close();
        handle->db = QSqlDatabase();
    }
    if (!handle->connectionName.isEmpty()) {
        QSqlDatabase::removeDatabase(handle->connectionName);
        handle->connectionName.clear();
    }
}

void releaseHandle(DbHandle* handle) {
    if (!handle) {
        return;
    }
    if (handle->db.isValid()) {
        handle->db.close();
    }
    handle->db = QSqlDatabase();
}

QByteArray readBytes(const QVariant& value) {
    if (value.metaType().id() == QMetaType::QByteArray) {
        return value.toByteArray();
    }
    if (value.isNull()) {
        return {};
    }
    return value.toString().toUtf8();
}

bool tableExists(QSqlDatabase& db, const QString& table, bool* exists, QString* error) {
    QSqlQuery query(db);
    query.prepare("SELECT 1 FROM sqlite_master WHERE type = 'table' AND name = ?");
    query.addBindValue(table);
    if (!query.exec()) {
        *error = query.lastError().text();
        return false;
    }
    *exists = query.next();
    return true;
}

bool sqliteHasColumn(QSqlDatabase& db, const QString& table, const QString& column,
                     bool* has, QString* error) {
    *has = false;
    QSqlQuery query(db);
    if (!query.exec(QStringLiteral("PRAGMA table_info(%1)").arg(table))) {
        *error = query.lastError().text();
        return false;
    }
    while (query.next()) {
        if (query.value(1).toString().compare(column, Qt::CaseInsensitive) == 0) {
            *has = true;
            break;
        }
    }
    return true;
}

QString columnExpr(QSqlDatabase& db, const QString& table, const QString& column,
                   const QString& fallback, QString* error) {
    bool has = false;
    if (!sqliteHasColumn(db, table, column, &has, error)) {
        return QString();
    }
    return has ? column : fallback;
}

bool loadProgramTypes(QSqlDatabase& db, bool allowMissingColumns,
                      std::vector<ProgramTypeRow>* out, QString* error) {
    QSqlQuery query(db);
    QString attributesExpr = QStringLiteral("attributes");
    QString createdExpr = QStringLiteral("created_us");
    if (allowMissingColumns) {
        attributesExpr = columnExpr(db, QStringLiteral("program_types"),
                                    QStringLiteral("attributes"), QStringLiteral("''"), error);
        if (!error->isEmpty()) {
            return false;
        }
        createdExpr = columnExpr(db, QStringLiteral("program_types"),
                                 QStringLiteral("created_us"), QStringLiteral("0"), error);
        if (!error->isEmpty()) {
            return false;
        }
    }
    const QString sql = QStringLiteral(
        "SELECT id, name, %1, %2 FROM program_types ORDER BY id")
        .arg(attributesExpr, createdExpr);
    if (!query.exec(sql)) {
        *error = query.lastError().text();
        return false;
    }
    out->clear();
    while (query.next()) {
        ProgramTypeRow row;
        row.id = query.value(0).toLongLong();
        row.name = query.value(1).toString();
        row.attributes = query.value(2).toString();
        row.createdUs = query.value(3).toLongLong();
        out->push_back(std::move(row));
    }
    return true;
}

bool loadGroups(QSqlDatabase& db, bool allowMissingColumns,
                std::vector<GroupRow>* out, QString* error) {
    QSqlQuery query(db);
    QString enabledExpr = QStringLiteral("enabled");
    QString programTypeExpr = QStringLiteral("program_type_id");
    if (allowMissingColumns) {
        enabledExpr = columnExpr(db, QStringLiteral("groups"), QStringLiteral("enabled"),
                                 QStringLiteral("1"), error);
        if (!error->isEmpty()) {
            return false;
        }
        programTypeExpr = columnExpr(db, QStringLiteral("groups"),
                                     QStringLiteral("program_type_id"),
                                     QStringLiteral("0"), error);
        if (!error->isEmpty()) {
            return false;
        }
    }
    const QString sql = QStringLiteral(
        "SELECT group_account, group_id, display_name, password_salt, "
        "password_hash, iterations, created_us, %1, %2 "
        "FROM groups ORDER BY group_id")
        .arg(enabledExpr, programTypeExpr);
    if (!query.exec(sql)) {
        *error = query.lastError().text();
        return false;
    }
    out->clear();
    while (query.next()) {
        GroupRow row;
        row.account = query.value(0).toString();
        row.groupId = query.value(1).toLongLong();
        row.displayName = query.value(2).toString();
        row.passwordSalt = readBytes(query.value(3));
        row.passwordHash = readBytes(query.value(4));
        row.iterations = query.value(5).toInt();
        row.createdUs = query.value(6).toLongLong();
        row.enabled = query.value(7).toInt();
        row.programTypeId = query.value(8).toLongLong();
        out->push_back(std::move(row));
    }
    return true;
}

bool loadAdministrators(QSqlDatabase& db, bool allowMissingColumns,
                        std::vector<AdministratorRow>* out, QString* error) {
    QSqlQuery query(db);
    QString displayExpr = QStringLiteral("display_name");
    QString enabledExpr = QStringLiteral("enabled");
    QString groupExpr = QStringLiteral("group_id");
    if (allowMissingColumns) {
        displayExpr = columnExpr(db, QStringLiteral("administrators"),
                                 QStringLiteral("display_name"),
                                 QStringLiteral("account"), error);
        if (!error->isEmpty()) {
            return false;
        }
        enabledExpr = columnExpr(db, QStringLiteral("administrators"),
                                 QStringLiteral("enabled"), QStringLiteral("1"), error);
        if (!error->isEmpty()) {
            return false;
        }
        groupExpr = columnExpr(db, QStringLiteral("administrators"),
                               QStringLiteral("group_id"), QStringLiteral("0"), error);
        if (!error->isEmpty()) {
            return false;
        }
    }
    const QString sql = QStringLiteral(
        "SELECT account, %1, role, password_salt, password_hash, iterations, "
        "created_us, %2, %3 FROM administrators ORDER BY account")
        .arg(displayExpr, enabledExpr, groupExpr);
    if (!query.exec(sql)) {
        *error = query.lastError().text();
        return false;
    }
    out->clear();
    while (query.next()) {
        AdministratorRow row;
        row.account = query.value(0).toString();
        row.displayName = query.value(1).toString();
        row.role = query.value(2).toInt();
        row.passwordSalt = readBytes(query.value(3));
        row.passwordHash = readBytes(query.value(4));
        row.iterations = query.value(5).toInt();
        row.createdUs = query.value(6).toLongLong();
        row.enabled = query.value(7).toInt();
        row.groupId = query.value(8).toLongLong();
        out->push_back(std::move(row));
    }
    return true;
}

bool loadClientAccounts(QSqlDatabase& db, bool allowMissingColumns,
                        std::vector<ClientAccountRow>* out, QString* error) {
    QSqlQuery query(db);
    QString displayExpr = QStringLiteral("display_name");
    QString enabledExpr = QStringLiteral("enabled");
    QString programTypeExpr = QStringLiteral("program_type_id");
    QString groupRoleExpr = QStringLiteral("group_role");
    if (allowMissingColumns) {
        displayExpr = columnExpr(db, QStringLiteral("client_accounts"),
                                 QStringLiteral("display_name"), QStringLiteral("''"), error);
        if (!error->isEmpty()) {
            return false;
        }
        enabledExpr = columnExpr(db, QStringLiteral("client_accounts"),
                                 QStringLiteral("enabled"), QStringLiteral("1"), error);
        if (!error->isEmpty()) {
            return false;
        }
        programTypeExpr = columnExpr(db, QStringLiteral("client_accounts"),
                                     QStringLiteral("program_type_id"),
                                     QStringLiteral("0"), error);
        if (!error->isEmpty()) {
            return false;
        }
        groupRoleExpr = columnExpr(db, QStringLiteral("client_accounts"),
                                   QStringLiteral("group_role"), QStringLiteral("0"), error);
        if (!error->isEmpty()) {
            return false;
        }
    }
    const QString sql = QStringLiteral(
        "SELECT account, guid, group_id, %1, password_salt, password_hash, "
        "iterations, %2, created_us, %3, %4 "
        "FROM client_accounts ORDER BY group_id, account")
        .arg(displayExpr, enabledExpr, programTypeExpr, groupRoleExpr);
    if (!query.exec(sql)) {
        *error = query.lastError().text();
        return false;
    }
    out->clear();
    while (query.next()) {
        ClientAccountRow row;
        row.account = query.value(0).toString();
        row.guid = query.value(1).toString();
        row.groupId = query.value(2).toLongLong();
        row.displayName = query.value(3).toString();
        row.passwordSalt = readBytes(query.value(4));
        row.passwordHash = readBytes(query.value(5));
        row.iterations = query.value(6).toInt();
        row.enabled = query.value(7).toInt();
        row.createdUs = query.value(8).toLongLong();
        row.programTypeId = query.value(9).toLongLong();
        row.groupRole = query.value(10).toInt();
        out->push_back(std::move(row));
    }
    return true;
}

bool loadAll(QSqlDatabase& db, bool allowMissingColumns, SourceData* out, QString* error) {
    const struct {
        const char* name;
    } tables[] = {{"program_types"}, {"groups"}, {"administrators"}, {"client_accounts"}};
    for (const auto& table : tables) {
        bool exists = false;
        if (allowMissingColumns) {
            if (!tableExists(db, QString::fromLatin1(table.name), &exists, error)) {
                return false;
            }
            if (!exists) {
                *error = QStringLiteral("missing source table: %1").arg(QString::fromLatin1(table.name));
                return false;
            }
        }
    }
    if (!loadProgramTypes(db, allowMissingColumns, &out->programTypes, error) ||
        !loadGroups(db, allowMissingColumns, &out->groups, error) ||
        !loadAdministrators(db, allowMissingColumns, &out->administrators, error) ||
        !loadClientAccounts(db, allowMissingColumns, &out->clientAccounts, error)) {
        return false;
    }
    return true;
}

void appendField(QCryptographicHash* hash, char tag, const QByteArray& bytes) {
    const char header[9] = {tag,
                            static_cast<char>((bytes.size() >> 56) & 0xFF),
                            static_cast<char>((bytes.size() >> 48) & 0xFF),
                            static_cast<char>((bytes.size() >> 40) & 0xFF),
                            static_cast<char>((bytes.size() >> 32) & 0xFF),
                            static_cast<char>((bytes.size() >> 24) & 0xFF),
                            static_cast<char>((bytes.size() >> 16) & 0xFF),
                            static_cast<char>((bytes.size() >> 8) & 0xFF),
                            static_cast<char>(bytes.size() & 0xFF)};
    hash->addData(QByteArrayView(header, 9));
    hash->addData(QByteArrayView(bytes));
}

void appendString(QCryptographicHash* hash, const QString& value) {
    appendField(hash, 's', value.toUtf8());
}

void appendBytes(QCryptographicHash* hash, const QByteArray& value) {
    appendField(hash, 'b', value);
}

void appendInt(QCryptographicHash* hash, qint64 value) {
    appendField(hash, 'i', QByteArray::number(value));
}

QByteArray dataDigest(const SourceData& data) {
    QCryptographicHash hash(QCryptographicHash::Sha256);
    for (const auto& row : data.programTypes) {
        appendInt(&hash, row.id);
        appendString(&hash, row.name);
        appendString(&hash, row.attributes);
        appendInt(&hash, row.createdUs);
    }
    for (const auto& row : data.groups) {
        appendString(&hash, row.account);
        appendInt(&hash, row.groupId);
        appendString(&hash, row.displayName);
        appendBytes(&hash, row.passwordSalt);
        appendBytes(&hash, row.passwordHash);
        appendInt(&hash, row.iterations);
        appendInt(&hash, row.createdUs);
        appendInt(&hash, row.enabled);
        appendInt(&hash, row.programTypeId);
    }
    for (const auto& row : data.administrators) {
        appendString(&hash, row.account);
        appendString(&hash, row.displayName);
        appendInt(&hash, row.role);
        appendBytes(&hash, row.passwordSalt);
        appendBytes(&hash, row.passwordHash);
        appendInt(&hash, row.iterations);
        appendInt(&hash, row.createdUs);
        appendInt(&hash, row.enabled);
        appendInt(&hash, row.groupId);
    }
    for (const auto& row : data.clientAccounts) {
        appendString(&hash, row.account);
        appendString(&hash, row.guid);
        appendInt(&hash, row.groupId);
        appendString(&hash, row.displayName);
        appendBytes(&hash, row.passwordSalt);
        appendBytes(&hash, row.passwordHash);
        appendInt(&hash, row.iterations);
        appendInt(&hash, row.enabled);
        appendInt(&hash, row.createdUs);
        appendInt(&hash, row.programTypeId);
        appendInt(&hash, row.groupRole);
    }
    return hash.result();
}

bool prepareAndExec(QSqlQuery* query, const QString& sql,
                    const QVariantList& values, const QString& label,
                    QString* error) {
    if (!query->prepare(sql)) {
        *error = query->lastError().text();
        return false;
    }
    for (const QVariant& value : values) {
        query->addBindValue(value);
    }
    if (!query->exec()) {
        *error = QStringLiteral("%1: %2").arg(label, query->lastError().text());
        return false;
    }
    return true;
}

bool insertAll(QSqlDatabase& db, const SourceData& data, QString* error) {
    QSqlQuery query(db);
    for (const auto& row : data.programTypes) {
        if (!prepareAndExec(
                &query,
                QStringLiteral("INSERT INTO program_types(id, name, attributes, created_us) "
                               "VALUES(?, ?, ?, ?)"),
                {row.id, row.name, row.attributes, row.createdUs},
                QStringLiteral("insert program_types"), error)) {
            return false;
        }
    }
    for (const auto& row : data.groups) {
        if (!prepareAndExec(
                &query,
                QStringLiteral(
                    "INSERT INTO groups(group_account, group_id, display_name, "
                    "password_salt, password_hash, iterations, created_us, enabled, "
                    "program_type_id) VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?)"),
                {row.account, row.groupId, row.displayName, row.passwordSalt,
                 row.passwordHash, row.iterations, row.createdUs, row.enabled,
                 row.programTypeId},
                QStringLiteral("insert groups"), error)) {
            return false;
        }
    }
    for (const auto& row : data.administrators) {
        if (!prepareAndExec(
                &query,
                QStringLiteral(
                    "INSERT INTO administrators(account, display_name, role, "
                    "password_salt, password_hash, iterations, created_us, enabled, "
                    "group_id) VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?)"),
                {row.account, row.displayName, row.role, row.passwordSalt,
                 row.passwordHash, row.iterations, row.createdUs, row.enabled,
                 row.groupId},
                QStringLiteral("insert administrators"), error)) {
            return false;
        }
    }
    for (const auto& row : data.clientAccounts) {
        if (!prepareAndExec(
                &query,
                QStringLiteral(
                    "INSERT INTO client_accounts(account, guid, group_id, display_name, "
                    "password_salt, password_hash, iterations, enabled, created_us, "
                    "program_type_id, group_role) VALUES(?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)"),
                {row.account, row.guid, row.groupId, row.displayName,
                 row.passwordSalt, row.passwordHash, row.iterations, row.enabled,
                 row.createdUs, row.programTypeId, row.groupRole},
                QStringLiteral("insert client_accounts"), error)) {
            return false;
        }
    }
    return true;
}

bool countTable(QSqlDatabase& db, const QString& table, qint64* count, QString* error) {
    QSqlQuery query(db);
    if (!query.exec(QStringLiteral("SELECT COUNT(*) FROM %1").arg(table)) ||
        !query.next()) {
        *error = query.lastError().text();
        return false;
    }
    *count = query.value(0).toLongLong();
    return true;
}

struct Counts {
    qint64 programTypes = 0;
    qint64 groups = 0;
    qint64 administrators = 0;
    qint64 clientAccounts = 0;
};

bool countAll(QSqlDatabase& db, bool allowMissing, Counts* counts, QString* error) {
    const struct {
        const char* table;
        qint64 Counts::*field;
    } entries[] = {
        {"program_types", &Counts::programTypes},
        {"groups", &Counts::groups},
        {"administrators", &Counts::administrators},
        {"client_accounts", &Counts::clientAccounts},
    };
    for (const auto& entry : entries) {
        const QString table = QString::fromLatin1(entry.table);
        if (allowMissing) {
            QSqlQuery check(db);
            check.prepare("SELECT to_regclass(?) IS NOT NULL");
            check.addBindValue(table);
            if (!check.exec()) {
                *error = check.lastError().text();
                return false;
            }
            const bool exists = check.next() && check.value(0).toBool();
            if (!exists) {
                counts->*entry.field = 0;
                continue;
            }
        }
        if (!countTable(db, table, &(counts->*entry.field), error)) {
            return false;
        }
    }
    return true;
}

bool targetHasData(const Counts& counts) {
    return counts.programTypes != 0 || counts.groups != 0 ||
           counts.administrators != 0 || counts.clientAccounts != 0;
}

bool configurePostgres(QSqlDatabase* db, const sc::PostgresStoreOptions& pg,
                       QString* error) {
    if (!QSqlDatabase::isDriverAvailable(QStringLiteral("QPSQL"))) {
        *error = QStringLiteral("QPSQL driver is not available (qsqlpsql plugin missing)");
        return false;
    }
    db->setHostName(QString::fromStdString(pg.host));
    db->setPort(static_cast<int>(pg.port));
    db->setDatabaseName(QString::fromStdString(pg.databaseName));
    db->setUserName(QString::fromStdString(pg.user));
    db->setPassword(QString::fromStdString(pg.password));
    QStringList options;
    const std::uint32_t timeoutSec =
        pg.connectTimeoutMs == 0 ? 0 : (pg.connectTimeoutMs + 999) / 1000;
    if (timeoutSec > 0) {
        options << QStringLiteral("connect_timeout=%1").arg(timeoutSec);
    }
    if (!pg.sslMode.empty()) {
        options << QStringLiteral("sslmode=%1").arg(QString::fromStdString(pg.sslMode));
    }
    if (!options.isEmpty()) {
        db->setConnectOptions(options.join(QLatin1Char(';')));
    }
    if (!db->open()) {
        *error = db->lastError().text();
        return false;
    }
    return true;
}

bool ensureDatabase(const sc::PostgresStoreOptions& pg, QString* error) {
    DbHandle maintenance = openHandle(QStringLiteral("QPSQL"),
                                      QStringLiteral("sharepanel-migrate-maint"));
    sc::PostgresStoreOptions adminPg = pg;
    adminPg.databaseName = "postgres";
    QString connectError;
    if (!configurePostgres(&maintenance.db, adminPg, &connectError)) {
        closeHandle(&maintenance);
        *error = QStringLiteral("cannot connect to maintenance database 'postgres': %1")
                     .arg(connectError);
        return false;
    }
    QSqlQuery query(maintenance.db);
    query.prepare("SELECT 1 FROM pg_database WHERE datname = ?");
    query.addBindValue(QString::fromStdString(pg.databaseName));
    if (!query.exec()) {
        *error = query.lastError().text();
        closeHandle(&maintenance);
        return false;
    }
    if (query.next()) {
        closeHandle(&maintenance);
        return true;
    }
    QString database = QString::fromStdString(pg.databaseName);
    database.replace(QLatin1Char('"'), QStringLiteral("\"\""));
    if (!query.exec(QStringLiteral("CREATE DATABASE \"%1\"").arg(database))) {
        *error = query.lastError().text();
        closeHandle(&maintenance);
        return false;
    }
    closeHandle(&maintenance);
    return true;
}

bool backupSqlite(QSqlDatabase& sourceDb, const QString& sourcePath,
                  const QString& backupPath, QString* error) {
    const QFileInfo backupInfo(backupPath);
    if (backupInfo.absoluteFilePath() == sourcePath) {
        *error = QStringLiteral("backup path must differ from source path");
        return false;
    }
    if (backupInfo.exists()) {
        *error = QStringLiteral("backup file already exists: %1").arg(backupPath);
        return false;
    }
    if (!QDir().mkpath(backupInfo.absolutePath())) {
        *error = QStringLiteral("cannot create backup directory: %1")
                     .arg(backupInfo.absolutePath());
        return false;
    }
    QString escaped = backupInfo.absoluteFilePath();
    escaped.replace(QLatin1Char('\''), QStringLiteral("''"));
    QSqlQuery query(sourceDb);
    if (!query.exec(QStringLiteral("VACUUM INTO '%1'").arg(escaped))) {
        *error = query.lastError().text();
        return false;
    }
    const QFileInfo created(backupInfo.absoluteFilePath());
    if (!created.exists() || created.size() == 0) {
        *error = QStringLiteral("SQLite backup was not created or is empty");
        return false;
    }
    return true;
}

QString envFirst(std::initializer_list<const char*> names, const QString& fallback) {
    for (const char* name : names) {
        const QByteArray value = qgetenv(name);
        if (!value.isEmpty()) {
            return QString::fromUtf8(value);
        }
    }
    return fallback;
}

void printCounts(const char* label, const Counts& counts) {
    std::cout << label
              << " program_types=" << counts.programTypes
              << " groups=" << counts.groups
              << " administrators=" << counts.administrators
              << " client_accounts=" << counts.clientAccounts << std::endl;
}

} // namespace

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);
    QCoreApplication::setApplicationName(QStringLiteral("sharepanel-migrate-sqlite-to-postgres"));
    QCoreApplication::setApplicationVersion(QStringLiteral("1.0"));

    QCommandLineParser parser;
    parser.setApplicationDescription(
        QStringLiteral("Migrate SharePanel SQLite group data to PostgreSQL"));
    parser.addHelpOption();
    parser.addVersionOption();

    const QCommandLineOption sourceOption(
        QStringLiteral("source"),
        QStringLiteral("Source SQLite database path"),
        QStringLiteral("path"),
        envFirst({"SHAREPANEL_MIGRATE_SOURCE"}, QStringLiteral("sharepanel_web_groups.sqlite3")));
    const QCommandLineOption backupOption(
        QStringLiteral("backup"),
        QStringLiteral("Backup SQLite file path (default: <source>.backup-<timestamp>)"),
        QStringLiteral("path"));
    const QCommandLineOption dryRunOption(
        QStringLiteral("dry-run"),
        QStringLiteral("Validate source and target without modifying target"));
    const QCommandLineOption overwriteOption(
        QStringLiteral("overwrite"),
        QStringLiteral("Delete existing persistent rows in target before migration"));
    const QCommandLineOption createDbOption(
        QStringLiteral("create-database"),
        QStringLiteral("Create the target PostgreSQL database if it does not exist"));
    const QCommandLineOption pgHostOption(
        QStringLiteral("pg-host"), QStringLiteral("PostgreSQL host"), QStringLiteral("host"),
        envFirst({"SHAREPANEL_PG_HOST"}, QStringLiteral("127.0.0.1")));
    const QCommandLineOption pgPortOption(
        QStringLiteral("pg-port"), QStringLiteral("PostgreSQL port"), QStringLiteral("port"),
        envFirst({"SHAREPANEL_PG_PORT"}, QStringLiteral("5432")));
    const QCommandLineOption pgDbOption(
        QStringLiteral("pg-db"), QStringLiteral("PostgreSQL database name"),
        QStringLiteral("name"),
        envFirst({"SHAREPANEL_PG_DATABASE"}, QStringLiteral("sharepanel")));
    const QCommandLineOption pgUserOption(
        QStringLiteral("pg-user"), QStringLiteral("PostgreSQL user"), QStringLiteral("user"),
        envFirst({"SHAREPANEL_PG_USER"}, QStringLiteral("postgres")));
    const QCommandLineOption pgSslModeOption(
        QStringLiteral("pg-sslmode"), QStringLiteral("PostgreSQL sslmode"),
        QStringLiteral("mode"),
        envFirst({"SHAREPANEL_PG_SSLMODE"}, QStringLiteral("prefer")));
    const QCommandLineOption pgTimeoutOption(
        QStringLiteral("pg-connect-timeout-ms"),
        QStringLiteral("PostgreSQL connection timeout in milliseconds"),
        QStringLiteral("ms"),
        envFirst({"SHAREPANEL_PG_CONNECT_TIMEOUT_MS"}, QStringLiteral("5000")));
    const QCommandLineOption verifySuperAccountOption(
        QStringLiteral("verify-super-account"),
        QStringLiteral("Optional super admin account for post-migration auth check"));
    const QCommandLineOption verifySuperPasswordOption(
        QStringLiteral("verify-super-password"),
        QStringLiteral("Super admin password for post-migration auth check; prefer "
                       "SHAREPANEL_MIGRATE_VERIFY_SUPER_PASSWORD"),
        QStringLiteral("password"));
    const QCommandLineOption verifyClientAccountOption(
        QStringLiteral("verify-client-account"),
        QStringLiteral("Optional client account for post-migration auth check"));
    const QCommandLineOption verifyClientGuidOption(
        QStringLiteral("verify-client-guid"),
        QStringLiteral("Client GUID for post-migration auth check"));
    const QCommandLineOption verifyClientPasswordOption(
        QStringLiteral("verify-client-password"),
        QStringLiteral("Client password for post-migration auth check; prefer "
                       "SHAREPANEL_MIGRATE_VERIFY_CLIENT_PASSWORD"),
        QStringLiteral("password"));

    parser.addOptions({sourceOption, backupOption, dryRunOption, overwriteOption,
                       createDbOption, pgHostOption, pgPortOption, pgDbOption,
                       pgUserOption, pgSslModeOption, pgTimeoutOption,
                       verifySuperAccountOption, verifySuperPasswordOption,
                       verifyClientAccountOption, verifyClientGuidOption,
                       verifyClientPasswordOption});
    parser.process(app);

    const QString sourcePath = QFileInfo(parser.value(sourceOption)).absoluteFilePath();
    if (!QFileInfo::exists(sourcePath)) {
        std::cerr << "source SQLite database not found: " << sourcePath.toStdString()
                  << std::endl;
        return 2;
    }

    sc::PostgresStoreOptions pg;
    pg.host = parser.value(pgHostOption).toStdString();
    bool portOk = false;
    const uint port = parser.value(pgPortOption).toUInt(&portOk);
    if (!portOk || port == 0 || port > 65535) {
        std::cerr << "invalid PostgreSQL port: "
                  << parser.value(pgPortOption).toStdString() << std::endl;
        return 1;
    }
    pg.port = static_cast<std::uint16_t>(port);
    pg.databaseName = parser.value(pgDbOption).toStdString();
    pg.user = parser.value(pgUserOption).toStdString();
    pg.sslMode = parser.value(pgSslModeOption).toStdString();
    pg.password = envFirst({"SHAREPANEL_DB_PASSWORD", "SHAREPANEL_PG_PASSWORD", "PGPASSWORD"},
                           QString::fromStdString(pg.password))
                      .toStdString();
    bool timeoutOk = false;
    const uint timeoutMs = parser.value(pgTimeoutOption).toUInt(&timeoutOk);
    if (timeoutOk && timeoutMs > 0) {
        pg.connectTimeoutMs = timeoutMs;
    }
    if (pg.host.empty() || pg.databaseName.empty() || pg.user.empty()) {
        std::cerr << "PostgreSQL host, database and user must not be empty" << std::endl;
        return 1;
    }

    const bool dryRun = parser.isSet(dryRunOption);
    const bool overwrite = parser.isSet(overwriteOption);

    // Read the source SQLite database first without changing it.
    DbHandle source = openHandle(QStringLiteral("QSQLITE"),
                                 QStringLiteral("sharepanel-migrate-source"));
    source.db.setDatabaseName(sourcePath);
    source.db.setConnectOptions(QStringLiteral("QSQLITE_BUSY_TIMEOUT=5000"));
    if (!source.db.open()) {
        std::cerr << "cannot open source SQLite database: "
                  << source.db.lastError().text().toStdString() << std::endl;
        closeHandle(&source);
        return 2;
    }

    SourceData sourceData;
    QString sourceError;
    if (!loadAll(source.db, true, &sourceData, &sourceError)) {
        std::cerr << "failed to read source database: " << sourceError.toStdString()
                  << std::endl;
        closeHandle(&source);
        return 2;
    }
    const Counts sourceCounts{static_cast<qint64>(sourceData.programTypes.size()),
                              static_cast<qint64>(sourceData.groups.size()),
                              static_cast<qint64>(sourceData.administrators.size()),
                              static_cast<qint64>(sourceData.clientAccounts.size())};
    printCounts("source", sourceCounts);

    if (parser.isSet(createDbOption) && !dryRun) {
        QString createError;
        if (!ensureDatabase(pg, &createError)) {
            std::cerr << "create target database failed: " << createError.toStdString()
                      << std::endl;
            closeHandle(&source);
            return 3;
        }
    }

    DbHandle target = openHandle(QStringLiteral("QPSQL"),
                                 QStringLiteral("sharepanel-migrate-target"));
    QString targetError;
    if (!configurePostgres(&target.db, pg, &targetError)) {
        std::cerr << "cannot connect to target PostgreSQL: "
                  << targetError.toStdString() << std::endl;
        closeHandle(&target);
        closeHandle(&source);
        return 3;
    }

    if (dryRun) {
        Counts existing;
        QString countError;
        if (!countAll(target.db, true, &existing, &countError)) {
            std::cerr << "failed to inspect target PostgreSQL: "
                      << countError.toStdString() << std::endl;
            closeHandle(&target);
            closeHandle(&source);
            return 3;
        }
        printCounts("target existing", existing);
        if (targetHasData(existing) && !overwrite) {
            std::cerr << "target database already contains SharePanel data; "
                         "refusing to overwrite without --overwrite"
                      << std::endl;
            closeHandle(&target);
            closeHandle(&source);
            return 4;
        }
        std::cout << "dry-run succeeded: no changes were written" << std::endl;
        closeHandle(&target);
        closeHandle(&source);
        return 0;
    }

    // Create an intact SQLite snapshot before writing anything to PostgreSQL.
    QString backupPath = parser.isSet(backupOption)
                             ? QFileInfo(parser.value(backupOption)).absoluteFilePath()
                             : sourcePath + QStringLiteral(".backup-") +
                                   QDateTime::currentDateTime().toString(
                                       QStringLiteral("yyyyMMdd-HHmmss"));
    QString backupError;
    if (!backupSqlite(source.db, sourcePath, backupPath, &backupError)) {
        std::cerr << "SQLite backup failed: " << backupError.toStdString() << std::endl;
        closeHandle(&target);
        closeHandle(&source);
        return 4;
    }
    std::cout << "backup: " << backupPath.toStdString() << std::endl;

    if (!target.db.transaction()) {
        std::cerr << "failed to start target transaction: "
                  << target.db.lastError().text().toStdString() << std::endl;
        closeHandle(&target);
        closeHandle(&source);
        return 5;
    }

    auto rollback = [&target]() { target.db.rollback(); };

    std::string schemaError;
    if (!sc::createPostgresSchema(&target.db, &schemaError)) {
        std::cerr << "failed to initialize PostgreSQL schema: " << schemaError << std::endl;
        rollback();
        closeHandle(&target);
        closeHandle(&source);
        return 5;
    }

    Counts existing;
    QString countError;
    if (!countAll(target.db, false, &existing, &countError)) {
        std::cerr << "failed to inspect target tables: " << countError.toStdString()
                  << std::endl;
        rollback();
        closeHandle(&target);
        closeHandle(&source);
        return 5;
    }
    printCounts("target existing", existing);
    if (targetHasData(existing) && !overwrite) {
        std::cerr << "target database already contains SharePanel data; "
                     "refusing to overwrite without --overwrite"
                  << std::endl;
        rollback();
        closeHandle(&target);
        closeHandle(&source);
        return 4;
    }
    if (targetHasData(existing) && overwrite) {
        QSqlQuery clearQuery(target.db);
        const char* deletes[] = {
            "DELETE FROM peers", "DELETE FROM client_accounts",
            "DELETE FROM administrators", "DELETE FROM groups",
            "DELETE FROM program_types"};
        for (const char* sql : deletes) {
            if (!clearQuery.exec(QString::fromLatin1(sql))) {
                std::cerr << "failed to clear target table: "
                          << clearQuery.lastError().text().toStdString() << std::endl;
                rollback();
                closeHandle(&target);
                closeHandle(&source);
                return 5;
            }
        }
    }

    QString insertError;
    if (!insertAll(target.db, sourceData, &insertError)) {
        std::cerr << "migration insert failed: " << insertError.toStdString() << std::endl;
        rollback();
        closeHandle(&target);
        closeHandle(&source);
        return 5;
    }

    SourceData targetData;
    QString verifyError;
    if (!loadAll(target.db, false, &targetData, &verifyError)) {
        std::cerr << "failed to read back target data: " << verifyError.toStdString()
                  << std::endl;
        rollback();
        closeHandle(&target);
        closeHandle(&source);
        return 6;
    }
    const Counts targetCounts{static_cast<qint64>(targetData.programTypes.size()),
                              static_cast<qint64>(targetData.groups.size()),
                              static_cast<qint64>(targetData.administrators.size()),
                              static_cast<qint64>(targetData.clientAccounts.size())};
    printCounts("target after insert", targetCounts);
    if (targetCounts.programTypes != sourceCounts.programTypes ||
        targetCounts.groups != sourceCounts.groups ||
        targetCounts.administrators != sourceCounts.administrators ||
        targetCounts.clientAccounts != sourceCounts.clientAccounts) {
        std::cerr << "row count verification failed" << std::endl;
        rollback();
        closeHandle(&target);
        closeHandle(&source);
        return 6;
    }
    if (dataDigest(sourceData) != dataDigest(targetData)) {
        std::cerr << "content verification failed: migrated rows differ from source"
                  << std::endl;
        rollback();
        closeHandle(&target);
        closeHandle(&source);
        return 6;
    }
    if (!target.db.commit()) {
        std::cerr << "failed to commit migration transaction: "
                  << target.db.lastError().text().toStdString() << std::endl;
        closeHandle(&target);
        closeHandle(&source);
        return 5;
    }
    std::cout << "migration committed; row counts and content digest match" << std::endl;

    // Optional post-commit authentication checks through the production backend.
    const QString verifySuperAccount =
        parser.isSet(verifySuperAccountOption)
            ? parser.value(verifySuperAccountOption)
            : envFirst({"SHAREPANEL_MIGRATE_VERIFY_SUPER_ACCOUNT"}, QString());
    const QString verifySuperPassword =
        parser.isSet(verifySuperPasswordOption)
            ? parser.value(verifySuperPasswordOption)
            : envFirst({"SHAREPANEL_MIGRATE_VERIFY_SUPER_PASSWORD"}, QString());
    const QString verifyClientAccount =
        parser.isSet(verifyClientAccountOption)
            ? parser.value(verifyClientAccountOption)
            : envFirst({"SHAREPANEL_MIGRATE_VERIFY_CLIENT_ACCOUNT"}, QString());
    const QString verifyClientGuid =
        parser.isSet(verifyClientGuidOption)
            ? parser.value(verifyClientGuidOption)
            : envFirst({"SHAREPANEL_MIGRATE_VERIFY_CLIENT_GUID"}, QString());
    const QString verifyClientPassword =
        parser.isSet(verifyClientPasswordOption)
            ? parser.value(verifyClientPasswordOption)
            : envFirst({"SHAREPANEL_MIGRATE_VERIFY_CLIENT_PASSWORD"}, QString());

    if (!verifySuperAccount.isEmpty() || !verifySuperPassword.isEmpty() ||
        !verifyClientAccount.isEmpty() || !verifyClientGuid.isEmpty() ||
        !verifyClientPassword.isEmpty()) {
        GroupStoreOptions store;
        store.driver = "postgres";
        store.postgres = pg;
        store.autoMigrate = false;
        std::string openError;
        auto directory = GroupDirectory::open(store, &openError);
        if (!directory) {
            std::cerr << "post-migration auth verification could not open target: "
                      << openError << std::endl;
            closeHandle(&target);
            closeHandle(&source);
            return 7;
        }
        if (!verifySuperPassword.isEmpty()) {
            const std::string account =
                verifySuperAccount.isEmpty() ? std::string("admin")
                                             : verifySuperAccount.toStdString();
            std::string authError;
            if (!directory->verifySuperAdmin(account, verifySuperPassword.toStdString(),
                                             &authError)) {
                std::cerr << "post-migration super admin auth check failed: " << authError
                          << std::endl;
                closeHandle(&target);
                closeHandle(&source);
                return 7;
            }
            std::cout << "super admin auth check passed for account " << account << std::endl;
        }
        if (!verifyClientAccount.isEmpty() && !verifyClientGuid.isEmpty() &&
            !verifyClientPassword.isEmpty()) {
            std::uint32_t groupId = 0;
            std::string displayName;
            std::string authError;
            if (!directory->verifyClientCredentials(
                    verifyClientAccount.toStdString(),
                    verifyClientPassword.toStdString(),
                    verifyClientGuid.toStdString(), &groupId, &displayName,
                    &authError)) {
                std::cerr << "post-migration client auth check failed: " << authError
                          << std::endl;
                closeHandle(&target);
                closeHandle(&source);
                return 7;
            }
            std::cout << "client auth check passed: account="
                      << verifyClientAccount.toStdString() << " group=" << groupId
                      << " display_name=" << displayName << std::endl;
        }
    } else {
        std::cout << "post-migration auth check skipped (no verification credentials "
                     "provided)"
                  << std::endl;
    }

    closeHandle(&target);
    closeHandle(&source);
    return 0;
}
