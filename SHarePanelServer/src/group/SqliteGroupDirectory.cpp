#include "SqliteGroupDirectory.h"

#include <QDir>
#include <QFileInfo>
#include <QSqlError>
#include <QSqlQuery>
#include <QSqlRecord>
#include <QVariant>

namespace sc {

namespace {

void setError(std::string* error, const std::string& message) {
    if (error) {
        *error = message;
    }
}

void setSqlError(std::string* error, const QSqlError& sqlError) {
    setError(error, sqlError.text().toStdString());
}

class SqliteConnectionLease final : public QSqlConnectionLease {
public:
    SqliteConnectionLease(std::mutex& mutex, QSqlDatabase& db)
        : lock_(mutex), db_(db) {}

    QSqlDatabase& database() override { return db_; }

private:
    std::unique_lock<std::mutex> lock_;
    QSqlDatabase& db_;
};

} // namespace

SqliteGroupDirectory::SqliteGroupDirectory(QSqlDatabase db,
                                           QString connectionName)
    : db_(std::move(db)), connectionName_(std::move(connectionName)) {}

SqliteGroupDirectory::~SqliteGroupDirectory() {
    db_.close();
    db_ = QSqlDatabase();
    if (!connectionName_.isEmpty()) {
        QSqlDatabase::removeDatabase(connectionName_);
        connectionName_.clear();
    }
}

std::shared_ptr<QSqlConnectionLease> SqliteGroupDirectory::acquireConnection(
    std::string* error) const {
    if (!db_.isOpen()) {
        setError(error, "SQLite database is not open");
        return nullptr;
    }
    return std::make_shared<SqliteConnectionLease>(mutex_, db_);
}

std::shared_ptr<GroupDirectory> SqliteGroupDirectory::open(
    const GroupStoreOptions& options, std::string* error) {
    if (options.databasePath.empty()) {
        setError(error, "group database path must not be empty");
        return nullptr;
    }

    const QString qpath = QString::fromStdString(options.databasePath);
    const QFileInfo info(qpath);
    if (!info.absoluteDir().exists() && !QDir().mkpath(info.absolutePath())) {
        setError(error, "cannot create group database directory");
        return nullptr;
    }

    const QString connectionName = nextConnectionName("sharepanel-group-sqlite");
    QSqlDatabase db =
        QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), connectionName);
    db.setDatabaseName(qpath);
    if (!db.open()) {
        setSqlError(error, db.lastError());
        db = QSqlDatabase();
        QSqlDatabase::removeDatabase(connectionName);
        return nullptr;
    }

    auto directory = std::shared_ptr<SqliteGroupDirectory>(
        new SqliteGroupDirectory(std::move(db), connectionName));
    if (!directory->finishOpen(options, error)) {
        return nullptr;
    }
    return directory;
}

bool SqliteGroupDirectory::initializeSchema(QSqlDatabase* db, std::string* error) {
    if (!db) {
        setError(error, "database is not available");
        return false;
    }
    QSqlQuery query(*db);
    const char* kStatements[] = {
        "PRAGMA journal_mode=WAL",
        "PRAGMA foreign_keys=ON",
        "PRAGMA busy_timeout=5000",
        "CREATE TABLE IF NOT EXISTS schema_migrations ("
        "version INTEGER PRIMARY KEY,"
        "applied_us INTEGER NOT NULL)",
        "CREATE TABLE IF NOT EXISTS groups ("
        "group_account TEXT PRIMARY KEY,"
        "group_id INTEGER NOT NULL UNIQUE,"
        "display_name TEXT NOT NULL,"
        "password_salt BLOB NOT NULL,"
        "password_hash BLOB NOT NULL,"
        "iterations INTEGER NOT NULL,"
        "created_us INTEGER NOT NULL,"
        "enabled INTEGER NOT NULL DEFAULT 1,"
        "program_type_id INTEGER NOT NULL DEFAULT 0)",
        "CREATE TABLE IF NOT EXISTS roles ("
        "group_id INTEGER NOT NULL,"
        "role_id INTEGER NOT NULL,"
        "name TEXT NOT NULL,"
        "created_us INTEGER NOT NULL,"
        "PRIMARY KEY (group_id, role_id),"
        "UNIQUE (group_id, name),"
        "FOREIGN KEY(group_id) REFERENCES groups(group_id) ON DELETE CASCADE)",
        "CREATE TABLE IF NOT EXISTS administrators ("
        "account TEXT PRIMARY KEY,"
        "display_name TEXT NOT NULL,"
        "role INTEGER NOT NULL,"
        "password_salt BLOB NOT NULL,"
        "password_hash BLOB NOT NULL,"
        "iterations INTEGER NOT NULL,"
        "created_us INTEGER NOT NULL,"
        "enabled INTEGER NOT NULL DEFAULT 1,"
        "group_id INTEGER NOT NULL DEFAULT 0)",
        "CREATE TABLE IF NOT EXISTS peers ("
        "guid TEXT PRIMARY KEY,"
        "name TEXT NOT NULL,"
        "alias TEXT NOT NULL DEFAULT '',"
        "group_id INTEGER NOT NULL,"
        "transport TEXT NOT NULL,"
        "transport_address TEXT NOT NULL,"
        "udp_client_id INTEGER NOT NULL DEFAULT 0,"
        "tcp_connection_id INTEGER NOT NULL DEFAULT 0,"
        "online INTEGER NOT NULL DEFAULT 1,"
        "last_seen_us INTEGER NOT NULL,"
        "is_primary INTEGER NOT NULL DEFAULT 0,"
        "role_id INTEGER NOT NULL DEFAULT 1,"
        "role_name TEXT NOT NULL DEFAULT '',"
        "FOREIGN KEY(group_id) REFERENCES groups(group_id) ON DELETE CASCADE)",
        "CREATE TABLE IF NOT EXISTS client_accounts ("
        "account TEXT NOT NULL,"
        "guid TEXT NOT NULL,"
        "group_id INTEGER NOT NULL,"
        "display_name TEXT NOT NULL DEFAULT '',"
        "password_salt BLOB NOT NULL,"
        "password_hash BLOB NOT NULL,"
        "iterations INTEGER NOT NULL,"
        "enabled INTEGER NOT NULL DEFAULT 1,"
        "created_us INTEGER NOT NULL,"
        "program_type_id INTEGER NOT NULL DEFAULT 0,"
        "group_role INTEGER NOT NULL DEFAULT 0,"
        "role_id INTEGER NOT NULL DEFAULT 1,"
        "PRIMARY KEY (group_id, account),"
        "UNIQUE (guid),"
        "FOREIGN KEY(group_id) REFERENCES groups(group_id) ON DELETE CASCADE,"
        "FOREIGN KEY(group_id, role_id) REFERENCES roles(group_id, role_id))",
        "CREATE TABLE IF NOT EXISTS group_servers ("
        "group_id INTEGER NOT NULL,"
        "account TEXT NOT NULL,"
        "guid TEXT NOT NULL,"
        "enabled INTEGER NOT NULL DEFAULT 1,"
        "created_us INTEGER NOT NULL,"
        "PRIMARY KEY (group_id, account),"
        "UNIQUE (group_id),"
        "UNIQUE (guid),"
        "FOREIGN KEY(group_id, account) "
        "REFERENCES client_accounts(group_id, account),"
        "FOREIGN KEY(guid) REFERENCES client_accounts(guid))",
        "CREATE TABLE IF NOT EXISTS program_types ("
        "id INTEGER PRIMARY KEY,"
        "name TEXT NOT NULL,"
        "attributes TEXT NOT NULL DEFAULT '',"
        "created_us INTEGER NOT NULL DEFAULT 0)",
        "CREATE INDEX IF NOT EXISTS idx_peers_group ON peers(group_id, online)",
        "CREATE INDEX IF NOT EXISTS idx_client_accounts_group ON client_accounts(group_id)",
        "CREATE INDEX IF NOT EXISTS idx_groups_id ON groups(group_id)"
    };

    for (const char* statement : kStatements) {
        if (!query.exec(statement)) {
            setSqlError(error, query.lastError());
            return false;
        }
    }

    const char* kMigrations[] = {
        "ALTER TABLE peers ADD COLUMN udp_client_id INTEGER NOT NULL DEFAULT 0",
        "ALTER TABLE peers ADD COLUMN tcp_connection_id INTEGER NOT NULL DEFAULT 0",
        "ALTER TABLE peers ADD COLUMN alias TEXT NOT NULL DEFAULT ''",
        "UPDATE peers SET alias = name WHERE alias = ''",
        "ALTER TABLE client_accounts ADD COLUMN program_type_id INTEGER NOT NULL DEFAULT 0",
        "ALTER TABLE client_accounts ADD COLUMN group_role INTEGER NOT NULL DEFAULT 0",
        "ALTER TABLE client_accounts ADD COLUMN role_id INTEGER NOT NULL DEFAULT 1",
        "ALTER TABLE peers ADD COLUMN is_primary INTEGER NOT NULL DEFAULT 0",
        "ALTER TABLE peers ADD COLUMN role_id INTEGER NOT NULL DEFAULT 0",
        "ALTER TABLE peers ADD COLUMN role_name TEXT NOT NULL DEFAULT ''",
        "ALTER TABLE groups ADD COLUMN program_type_id INTEGER NOT NULL DEFAULT 0",
        "INSERT OR IGNORE INTO roles(group_id, role_id, name, created_us) "
        "SELECT group_id, 1, 'default', 0 FROM groups",
        "UPDATE peers SET role_id = 1 WHERE role_id = 0",
        "UPDATE client_accounts SET role_id = 1 WHERE role_id = 0",
        "CREATE UNIQUE INDEX IF NOT EXISTS idx_client_accounts_group_primary "
        "ON client_accounts(group_id) WHERE group_role = 1",
        "INSERT OR IGNORE INTO schema_migrations(version, applied_us) VALUES(1, 0)"
    };
    for (const char* statement : kMigrations) {
        query.exec(statement);
    }
    return true;
}

bool SqliteGroupDirectory::isUniqueViolation(const QSqlError& error) const {
    const QString text = error.text() + error.databaseText();
    return text.contains(QLatin1String("UNIQUE constraint failed"),
                         Qt::CaseInsensitive) ||
           text.contains(QLatin1String("constraint failed"),
                         Qt::CaseInsensitive);
}

} // namespace sc
