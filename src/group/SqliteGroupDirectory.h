#pragma once

#include <mutex>

#include "QSqlGroupDirectory.h"

namespace sc {

class SqliteGroupDirectory final : public QSqlGroupDirectory {
public:
    static std::shared_ptr<GroupDirectory> open(const GroupStoreOptions& options,
                                                std::string* error);
    ~SqliteGroupDirectory() override;

protected:
    SqliteGroupDirectory(QSqlDatabase db, QString connectionName);
    std::shared_ptr<QSqlConnectionLease> acquireConnection(
        std::string* error) const override;
    bool initializeSchema(QSqlDatabase* db, std::string* error) override;
    bool isUniqueViolation(const QSqlError& error) const override;
    const char* backendName() const override { return "sqlite"; }

private:
    mutable std::mutex mutex_;
    mutable QSqlDatabase db_;
    QString connectionName_;
};

} // namespace sc
