#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <QSqlDatabase>
#include <QSqlError>
#include <QString>

#include "SharePanel/Group/GroupDirectory.h"

namespace sc {

class QSqlConnectionLease {
public:
    virtual ~QSqlConnectionLease() = default;
    virtual QSqlDatabase& database() = 0;
};

// Shared Qt SQL implementation for SQL-dialect backends. SQLite and
// PostgreSQL differ only in schema types, unique-error classification,
// allocation locking and connection management hooks.
class QSqlGroupDirectory : public GroupDirectory {
public:
    ~QSqlGroupDirectory() override = default;

    bool verifySuperAdmin(const std::string& account,
                          const std::string& password,
                          std::string* error = nullptr) const override;

    bool createGroup(const std::string& superAdminAccount,
                     const std::string& superAdminPassword,
                     const std::string& account,
                     const std::string& password,
                     const std::string& displayName,
                     std::uint32_t requestedGroupId,
                     GroupInfo* out,
                     std::string* error,
                     std::uint32_t programTypeId = 0) override;
    bool createGroup(const std::string& account,
                     const std::string& password,
                     const std::string& displayName,
                     std::uint32_t requestedGroupId,
                     GroupInfo* out,
                     std::string* error) override;
    bool setGroupProgramType(const std::string& superAdminAccount,
                             const std::string& superAdminPassword,
                             std::uint32_t groupId,
                             std::uint32_t programTypeId,
                             std::string* error) override;
    bool deleteAdministrator(const std::string& superAdminAccount,
                             const std::string& superAdminPassword,
                             const std::string& account,
                             std::string* error = nullptr) override;
    bool listAdministrators(const std::string& superAdminAccount,
                            const std::string& superAdminPassword,
                            std::vector<AdministratorInfo>* out,
                            std::string* error = nullptr) const override;
    bool createClientAccount(const std::string& superAdminAccount,
                             const std::string& superAdminPassword,
                             const std::string& account,
                             const std::string& guid,
                             std::uint32_t groupId,
                             const std::string& password,
                             const std::string& displayName,
                             ClientAccountInfo* out,
                             std::string* error,
                             std::uint32_t programTypeId = 0,
                             bool primary = false,
                             std::uint32_t roleId = kDefaultGroupRoleId) override;
    bool listClientAccounts(const std::string& superAdminAccount,
                            const std::string& superAdminPassword,
                            std::uint32_t groupId,
                            std::vector<ClientAccountInfo>* out,
                            std::string* error) const override;
    bool deleteClientAccount(const std::string& superAdminAccount,
                             const std::string& superAdminPassword,
                             std::uint32_t groupId,
                             const std::string& account,
                             std::string* error) override;
    bool createProgramType(const std::string& superAdminAccount,
                           const std::string& superAdminPassword,
                           const std::string& name,
                           const std::string& attributes,
                           std::uint32_t requestedId,
                           ProgramTypeInfo* out,
                           std::string* error) override;
    bool listProgramTypes(const std::string& superAdminAccount,
                          const std::string& superAdminPassword,
                          std::vector<ProgramTypeInfo>* out,
                          std::string* error) const override;
    bool deleteProgramType(const std::string& superAdminAccount,
                           const std::string& superAdminPassword,
                           std::uint32_t id,
                           std::string* error) override;
    bool createRole(const std::string& superAdminAccount,
                    const std::string& superAdminPassword,
                    std::uint32_t groupId,
                    std::uint32_t roleId,
                    const std::string& name,
                    GroupRoleInfo* out,
                    std::string* error) override;
    bool listRoles(const std::string& superAdminAccount,
                   const std::string& superAdminPassword,
                   std::uint32_t groupId,
                   std::vector<GroupRoleInfo>* out,
                   std::string* error) const override;
    bool deleteRole(const std::string& superAdminAccount,
                    const std::string& superAdminPassword,
                    std::uint32_t groupId,
                    std::uint32_t roleId,
                    std::string* error) override;
    bool setGroupServerBinding(const std::string& superAdminAccount,
                               const std::string& superAdminPassword,
                               std::uint32_t groupId,
                               const std::string& account,
                               const std::string& guid,
                               GroupServerBindingInfo* out,
                               std::string* error) override;
    bool listGroupServerBindings(
        std::uint32_t groupId,
        std::vector<GroupServerBindingInfo>* out,
        std::string* error) const override;
    bool clearGroupServerBinding(const std::string& superAdminAccount,
                                 const std::string& superAdminPassword,
                                 std::uint32_t groupId,
                                 std::string* error) override;
    bool isGroupServerBinding(std::uint32_t groupId,
                              const std::string& account,
                              const std::string& guid,
                              std::string* error = nullptr) const override;
    bool changeSuperAdminPassword(const std::string& account,
                                  const std::string& currentPassword,
                                  const std::string& newPassword,
                                  std::string* error = nullptr) override;

    bool authenticate(const std::string& account,
                      const std::string& password,
                      const std::string& guid,
                      const std::string& name,
                      const GroupRoute& route,
                      GroupPeerInfo* out,
                      std::string* error) override;

    bool verifyClientCredentials(const std::string& account,
                                 const std::string& password,
                                 const std::string& guid,
                                 std::uint32_t* groupId,
                                 std::string* displayName,
                                 std::string* error) const override;

    bool findPeerByGuid(const std::string& guid,
                        GroupPeerInfo* out,
                        std::string* error) const override;

    bool listPeers(std::uint32_t groupId,
                   const std::string& excludeGuid,
                   std::vector<GroupPeerInfo>* out,
                   std::string* error) const override;

    bool resolveTarget(std::uint32_t requesterGroupId,
                       const std::string& targetGuid,
                       GroupPeerInfo* out,
                       std::string* error) const override;

    bool unregister(const std::string& guid,
                    std::string* error = nullptr) override;

    std::vector<GroupInfo> groups() const override;

    std::size_t groupCount() const override { return groupCount_.load(); }
    std::size_t peerCount() const override { return peerCount_.load(); }
    std::uint64_t authSuccesses() const override { return authSuccesses_.load(); }
    std::uint64_t authFailures() const override { return authFailures_.load(); }
    std::uint64_t adminAuthSuccesses() const override { return adminAuthSuccesses_.load(); }
    std::uint64_t adminAuthFailures() const override { return adminAuthFailures_.load(); }

protected:
    QSqlGroupDirectory() = default;

    virtual std::shared_ptr<QSqlConnectionLease> acquireConnection(
        std::string* error) const = 0;
    virtual bool initializeSchema(QSqlDatabase* db, std::string* error) = 0;
    virtual bool isUniqueViolation(const QSqlError& error) const = 0;
    virtual bool acquireAllocationLock(QSqlDatabase* db,
                                       const char* lockName,
                                       std::string* error);
    virtual const char* backendName() const = 0;

    bool finishOpen(const GroupStoreOptions& options, std::string* error);
    bool initializeBootstrapSuperAdmin(QSqlDatabase* db, std::string* error);

    bool verifySuperAdminLocked(QSqlDatabase& db,
                                const std::string& account,
                                const std::string& password,
                                std::string* error) const;
    bool allocateGroupIdLocked(QSqlQuery* query,
                               std::uint32_t requestedGroupId,
                               std::uint32_t* out,
                               std::string* error) const;

    static QString nextConnectionName(const char* prefix);

    mutable std::atomic<std::size_t> groupCount_{0};
    mutable std::atomic<std::size_t> peerCount_{0};
    mutable std::atomic<std::uint64_t> authSuccesses_{0};
    mutable std::atomic<std::uint64_t> authFailures_{0};
    mutable std::atomic<std::uint64_t> adminAuthSuccesses_{0};
    mutable std::atomic<std::uint64_t> adminAuthFailures_{0};
};

} // namespace sc
