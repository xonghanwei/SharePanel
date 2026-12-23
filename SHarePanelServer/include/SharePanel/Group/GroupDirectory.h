#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "SharePanel/Group/GroupStoreOptions.h"
#include "SharePanel/Group/GroupTypes.h"

namespace sc {

// Abstract database interface for group/account persistence. The active
// backend is selected through GroupStoreOptions and opened through
// GroupDirectory::open(), which delegates to GroupDatabaseRegistry.
class GroupDirectory {
public:
    virtual ~GroupDirectory() = default;

    GroupDirectory(const GroupDirectory&) = delete;
    GroupDirectory& operator=(const GroupDirectory&) = delete;

    // Backwards compatible SQLite entry point.
    static std::shared_ptr<GroupDirectory> open(const std::string& path,
                                                std::string* error = nullptr);

    // Driver-based entry point supporting SQLite, PostgreSQL and future
    // backends registered in GroupDatabaseRegistry.
    static std::shared_ptr<GroupDirectory> open(const GroupStoreOptions& options,
                                                std::string* error = nullptr);

    virtual bool verifySuperAdmin(const std::string& account,
                                  const std::string& password,
                                  std::string* error = nullptr) const = 0;

    virtual bool createGroup(const std::string& superAdminAccount,
                             const std::string& superAdminPassword,
                             const std::string& account,
                             const std::string& password,
                             const std::string& displayName,
                             std::uint32_t requestedGroupId,
                             GroupInfo* out,
                             std::string* error,
                             std::uint32_t programTypeId = 0) = 0;
    virtual bool createGroup(const std::string& account,
                             const std::string& password,
                             const std::string& displayName,
                             std::uint32_t requestedGroupId,
                             GroupInfo* out,
                             std::string* error) = 0;
    virtual bool setGroupProgramType(const std::string& superAdminAccount,
                                     const std::string& superAdminPassword,
                                     std::uint32_t groupId,
                                     std::uint32_t programTypeId,
                                     std::string* error) = 0;
    virtual bool deleteAdministrator(const std::string& superAdminAccount,
                                     const std::string& superAdminPassword,
                                     const std::string& account,
                                     std::string* error = nullptr) = 0;
    virtual bool listAdministrators(const std::string& superAdminAccount,
                                    const std::string& superAdminPassword,
                                    std::vector<AdministratorInfo>* out,
                                    std::string* error = nullptr) const = 0;
    virtual bool createClientAccount(const std::string& superAdminAccount,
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
                                     std::uint32_t roleId = kDefaultGroupRoleId) = 0;
    virtual bool listClientAccounts(const std::string& superAdminAccount,
                                    const std::string& superAdminPassword,
                                    std::uint32_t groupId,
                                    std::vector<ClientAccountInfo>* out,
                                    std::string* error) const = 0;
    virtual bool deleteClientAccount(const std::string& superAdminAccount,
                                     const std::string& superAdminPassword,
                                     std::uint32_t groupId,
                                     const std::string& account,
                                     std::string* error) = 0;
    virtual bool createProgramType(const std::string& superAdminAccount,
                                   const std::string& superAdminPassword,
                                   const std::string& name,
                                   const std::string& attributes,
                                   std::uint32_t requestedId,
                                   ProgramTypeInfo* out,
                                   std::string* error) = 0;
    virtual bool listProgramTypes(const std::string& superAdminAccount,
                                  const std::string& superAdminPassword,
                                  std::vector<ProgramTypeInfo>* out,
                                  std::string* error) const = 0;
    virtual bool deleteProgramType(const std::string& superAdminAccount,
                                   const std::string& superAdminPassword,
                                   std::uint32_t id,
                                   std::string* error) = 0;
    virtual bool createRole(const std::string& superAdminAccount,
                            const std::string& superAdminPassword,
                            std::uint32_t groupId,
                            std::uint32_t roleId,
                            const std::string& name,
                            GroupRoleInfo* out,
                            std::string* error) = 0;
    virtual bool listRoles(const std::string& superAdminAccount,
                           const std::string& superAdminPassword,
                           std::uint32_t groupId,
                           std::vector<GroupRoleInfo>* out,
                           std::string* error) const = 0;
    virtual bool deleteRole(const std::string& superAdminAccount,
                            const std::string& superAdminPassword,
                            std::uint32_t groupId,
                            std::uint32_t roleId,
                            std::string* error) = 0;
    virtual bool setGroupServerBinding(const std::string& superAdminAccount,
                                       const std::string& superAdminPassword,
                                       std::uint32_t groupId,
                                       const std::string& account,
                                       const std::string& guid,
                                       GroupServerBindingInfo* out,
                                       std::string* error) = 0;
    virtual bool listGroupServerBindings(
        std::uint32_t groupId,
        std::vector<GroupServerBindingInfo>* out,
        std::string* error) const = 0;
    virtual bool clearGroupServerBinding(const std::string& superAdminAccount,
                                         const std::string& superAdminPassword,
                                         std::uint32_t groupId,
                                         std::string* error) = 0;
    virtual bool isGroupServerBinding(std::uint32_t groupId,
                                      const std::string& account,
                                      const std::string& guid,
                                      std::string* error = nullptr) const = 0;
    virtual bool changeSuperAdminPassword(const std::string& account,
                                          const std::string& currentPassword,
                                          const std::string& newPassword,
                                          std::string* error = nullptr) = 0;

    virtual bool authenticate(const std::string& account,
                              const std::string& password,
                              const std::string& guid,
                              const std::string& name,
                              const GroupRoute& route,
                              GroupPeerInfo* out,
                              std::string* error) = 0;

    virtual bool verifyClientCredentials(const std::string& account,
                                         const std::string& password,
                                         const std::string& guid,
                                         std::uint32_t* groupId,
                                         std::string* displayName,
                                         std::string* error) const = 0;

    virtual bool findPeerByGuid(const std::string& guid,
                                GroupPeerInfo* out,
                                std::string* error) const = 0;

    virtual bool listPeers(std::uint32_t groupId,
                           const std::string& excludeGuid,
                           std::vector<GroupPeerInfo>* out,
                           std::string* error) const = 0;

    virtual bool resolveTarget(std::uint32_t requesterGroupId,
                               const std::string& targetGuid,
                               GroupPeerInfo* out,
                               std::string* error) const = 0;

    virtual bool unregister(const std::string& guid,
                            std::string* error = nullptr) = 0;

    virtual std::vector<GroupInfo> groups() const = 0;

    virtual std::size_t groupCount() const = 0;
    virtual std::size_t peerCount() const = 0;
    virtual std::uint64_t authSuccesses() const = 0;
    virtual std::uint64_t authFailures() const = 0;
    virtual std::uint64_t adminAuthSuccesses() const = 0;
    virtual std::uint64_t adminAuthFailures() const = 0;

protected:
    GroupDirectory() = default;
};

} // namespace sc
