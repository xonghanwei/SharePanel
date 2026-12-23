#pragma once

#include <string>

class QSqlDatabase;

namespace sc {

// Creates or upgrades all persistent SharePanel tables for PostgreSQL.
// The runtime peer table is included but its rows are intentionally not
// migrated from SQLite because they represent transient online sessions.
bool createPostgresSchema(QSqlDatabase* db, std::string* error);

} // namespace sc
