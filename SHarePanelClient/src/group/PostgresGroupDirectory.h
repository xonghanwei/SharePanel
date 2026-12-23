#pragma once

#include <memory>

#include "QSqlGroupDirectory.h"

namespace sc {

class PostgresConnectionPool;

class PostgresGroupDirectory final : public QSqlGroupDirectory {
public:
    static std::shared_ptr<GroupDirectory> open(const GroupStoreOptions& options,
                                                std::string* error);
    ~PostgresGroupDirectory() override = default;

protected:
    explicit PostgresGroupDirectory(
        std::shared_ptr<PostgresConnectionPool> pool);
    std::shared_ptr<QSqlConnectionLease> acquireConnection(
        std::string* error) const override;
    bool initializeSchema(QSqlDatabase* db, std::string* error) override;
    bool isUniqueViolation(const QSqlError& error) const override;
    bool acquireAllocationLock(QSqlDatabase* db,
                               const char* lockName,
                               std::string* error) override;
    const char* backendName() const override { return "postgres"; }

private:
    std::shared_ptr<PostgresConnectionPool> pool_;
};

} // namespace sc
