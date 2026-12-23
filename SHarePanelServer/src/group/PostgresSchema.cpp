#include "PostgresSchema.h"

#include <QSqlDatabase>
#include <QSqlError>
#include <QSqlQuery>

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

} // namespace

bool createPostgresSchema(QSqlDatabase* db, std::string* error) {
    if (!db) {
        setError(error, "database is not available");
        return false;
    }
    QSqlQuery query(*db);
    const char* kStatements[] = {
        "CREATE TABLE IF NOT EXISTS schema_migrations ("
        "version INTEGER PRIMARY KEY,"
        "applied_us BIGINT NOT NULL)",
        "CREATE TABLE IF NOT EXISTS groups ("
        "group_account TEXT PRIMARY KEY,"
        "group_id INTEGER NOT NULL UNIQUE,"
        "display_name TEXT NOT NULL,"
        "password_salt BYTEA NOT NULL,"
        "password_hash BYTEA NOT NULL,"
        "iterations INTEGER NOT NULL,"
        "created_us BIGINT NOT NULL,"
        "enabled INTEGER NOT NULL DEFAULT 1,"
        "program_type_id INTEGER NOT NULL DEFAULT 0)",
        "CREATE TABLE IF NOT EXISTS roles ("
        "group_id INTEGER NOT NULL,"
        "role_id INTEGER NOT NULL,"
        "name TEXT NOT NULL,"
        "created_us BIGINT NOT NULL,"
        "PRIMARY KEY (group_id, role_id),"
        "UNIQUE (group_id, name),"
        "FOREIGN KEY(group_id) REFERENCES groups(group_id) ON DELETE CASCADE)",
        "CREATE TABLE IF NOT EXISTS administrators ("
        "account TEXT PRIMARY KEY,"
        "display_name TEXT NOT NULL,"
        "role INTEGER NOT NULL,"
        "password_salt BYTEA NOT NULL,"
        "password_hash BYTEA NOT NULL,"
        "iterations INTEGER NOT NULL,"
        "created_us BIGINT NOT NULL,"
        "enabled INTEGER NOT NULL DEFAULT 1,"
        "group_id INTEGER NOT NULL DEFAULT 0)",
        "CREATE TABLE IF NOT EXISTS peers ("
        "guid TEXT PRIMARY KEY,"
        "name TEXT NOT NULL,"
        "alias TEXT NOT NULL DEFAULT '',"
        "group_id INTEGER NOT NULL,"
        "transport TEXT NOT NULL,"
        "transport_address TEXT NOT NULL,"
        "udp_client_id BIGINT NOT NULL DEFAULT 0,"
        "tcp_connection_id BIGINT NOT NULL DEFAULT 0,"
        "online INTEGER NOT NULL DEFAULT 1,"
        "last_seen_us BIGINT NOT NULL,"
        "is_primary INTEGER NOT NULL DEFAULT 0,"
        "role_id INTEGER NOT NULL DEFAULT 1,"
        "role_name TEXT NOT NULL DEFAULT '',"
        "FOREIGN KEY(group_id) REFERENCES groups(group_id) ON DELETE CASCADE)",
        "CREATE TABLE IF NOT EXISTS client_accounts ("
        "account TEXT NOT NULL,"
        "guid TEXT NOT NULL,"
        "group_id INTEGER NOT NULL,"
        "display_name TEXT NOT NULL DEFAULT '',"
        "password_salt BYTEA NOT NULL,"
        "password_hash BYTEA NOT NULL,"
        "iterations INTEGER NOT NULL,"
        "enabled INTEGER NOT NULL DEFAULT 1,"
        "created_us BIGINT NOT NULL,"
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
        "created_us BIGINT NOT NULL,"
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
        "created_us BIGINT NOT NULL DEFAULT 0)",
        "CREATE INDEX IF NOT EXISTS idx_peers_group ON peers(group_id, online)",
        "CREATE INDEX IF NOT EXISTS idx_client_accounts_group ON client_accounts(group_id)",
        "CREATE INDEX IF NOT EXISTS idx_groups_id ON groups(group_id)",
        // Make older PostgreSQL schemas converge to the current shape.
        "ALTER TABLE peers ADD COLUMN IF NOT EXISTS udp_client_id BIGINT NOT NULL DEFAULT 0",
        "ALTER TABLE peers ADD COLUMN IF NOT EXISTS tcp_connection_id BIGINT NOT NULL DEFAULT 0",
        "ALTER TABLE peers ADD COLUMN IF NOT EXISTS alias TEXT NOT NULL DEFAULT ''",
        "UPDATE peers SET alias = name WHERE alias = ''",
        "ALTER TABLE client_accounts ADD COLUMN IF NOT EXISTS program_type_id INTEGER NOT NULL DEFAULT 0",
        "ALTER TABLE client_accounts ADD COLUMN IF NOT EXISTS group_role INTEGER NOT NULL DEFAULT 0",
        "ALTER TABLE client_accounts ADD COLUMN IF NOT EXISTS role_id INTEGER NOT NULL DEFAULT 1",
        "ALTER TABLE peers ADD COLUMN IF NOT EXISTS is_primary INTEGER NOT NULL DEFAULT 0",
        "ALTER TABLE peers ADD COLUMN IF NOT EXISTS role_id INTEGER NOT NULL DEFAULT 0",
        "ALTER TABLE peers ADD COLUMN IF NOT EXISTS role_name TEXT NOT NULL DEFAULT ''",
        "ALTER TABLE groups ADD COLUMN IF NOT EXISTS program_type_id INTEGER NOT NULL DEFAULT 0",
        "INSERT INTO roles(group_id, role_id, name, created_us) "
        "SELECT group_id, 1, 'default', 0 FROM groups "
        "ON CONFLICT (group_id, role_id) DO NOTHING",
        "UPDATE peers SET role_id = 1 WHERE role_id = 0",
        "UPDATE client_accounts SET role_id = 1 WHERE role_id = 0",
        "CREATE UNIQUE INDEX IF NOT EXISTS idx_client_accounts_group_primary "
        "ON client_accounts(group_id) WHERE group_role = 1",
        "INSERT INTO schema_migrations(version, applied_us) VALUES(1, 0) "
        "ON CONFLICT (version) DO NOTHING"
    };

    for (const char* statement : kStatements) {
        if (!query.exec(statement)) {
            setSqlError(error, query.lastError());
            return false;
        }
    }
    return true;
}

} // namespace sc
