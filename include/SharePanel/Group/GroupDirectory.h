#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <QSqlDatabase>
#include <QString>

#include "SharePanel/Group/GroupTypes.h"

namespace sc {

class GroupDirectory final {
public:
    static std::shared_ptr<GroupDirectory> open(const std::string& path,
                                                std::string* error = nullptr);
    ~GroupDirectory();

    GroupDirectory(const GroupDirectory&) = delete;
    GroupDirectory& operator=(const GroupDirectory&) = delete;

    bool verifySuperAdmin(const std::string& account,
                          const std::string& password,
                          std::string* error = nullptr) const;

    bool createGroup(const std::string& superAdminAccount,
                     const std::string& superAdminPassword,
                     const std::string& account,
                     const std::string& password,
                     const std::string& displayName,
                     std::uint32_t requestedGroupId,
                     GroupInfo* out,
                     std::string* error);
    bool createGroup(const std::string& account,
                     const std::string& password,
                     const std::string& displayName,
                     std::uint32_t requestedGroupId,
                     GroupInfo* out,
                     std::string* error);
    bool deleteAdministrator(const std::string& superAdminAccount,
                             const std::string& superAdminPassword,
                             const std::string& account,
                             std::string* error = nullptr);
    bool listAdministrators(const std::string& superAdminAccount,
                            const std::string& superAdminPassword,
                            std::vector<AdministratorInfo>* out,
                            std::string* error = nullptr) const;
    bool createClientAccount(const std::string& superAdminAccount,
                             const std::string& superAdminPassword,
                             const std::string& account,
                             const std::string& guid,
                             std::uint32_t groupId,
                             const std::string& password,
                             const std::string& displayName,
                             ClientAccountInfo* out,
                             std::string* error);
    bool listClientAccounts(const std::string& superAdminAccount,
                            const std::string& superAdminPassword,
                            std::uint32_t groupId,
                            std::vector<ClientAccountInfo>* out,
                            std::string* error) const;
    bool deleteClientAccount(const std::string& superAdminAccount,
                             const std::string& superAdminPassword,
                             std::uint32_t groupId,
                             const std::string& account,
                             std::string* error);
    bool changeSuperAdminPassword(const std::string& account,
                                  const std::string& currentPassword,
                                  const std::string& newPassword,
                                  std::string* error = nullptr);

    bool authenticate(const std::string& account,
                      const std::string& password,
                      const std::string& guid,
                      const std::string& name,
                      const GroupRoute& route,
                      GroupPeerInfo* out,
                      std::string* error);

    bool verifyClientCredentials(const std::string& account,
                                 const std::string& password,
                                 const std::string& guid,
                                 std::uint32_t* groupId,
                                 std::string* displayName,
                                 std::string* error) const;

    bool findPeerByGuid(const std::string& guid,
                        GroupPeerInfo* out,
                        std::string* error) const;

    bool listPeers(std::uint32_t groupId,
                   const std::string& excludeGuid,
                   std::vector<GroupPeerInfo>* out,
                   std::string* error) const;

    bool resolveTarget(std::uint32_t requesterGroupId,
                       const std::string& targetGuid,
                       GroupPeerInfo* out,
                       std::string* error) const;

    bool unregister(const std::string& guid, std::string* error = nullptr);

    std::vector<GroupInfo> groups() const;

    std::size_t groupCount() const { return groupCount_.load(); }
    std::size_t peerCount() const { return peerCount_.load(); }
    std::uint64_t authSuccesses() const { return authSuccesses_.load(); }
    std::uint64_t authFailures() const { return authFailures_.load(); }
    std::uint64_t adminAuthSuccesses() const { return adminAuthSuccesses_.load(); }
    std::uint64_t adminAuthFailures() const { return adminAuthFailures_.load(); }

private:
    explicit GroupDirectory(const QString& connectionName);

    bool verifySuperAdminLocked(const std::string& account,
                                const std::string& password,
                                std::string* error) const;
    bool allocateGroupIdLocked(QSqlQuery* query,
                               std::uint32_t requestedGroupId,
                               std::uint32_t* out,
                               std::string* error) const;

    mutable std::mutex mutex_;
    QSqlDatabase db_;
    QString connectionName_;
    mutable std::atomic<std::size_t> groupCount_{0};
    mutable std::atomic<std::size_t> peerCount_{0};
    mutable std::atomic<std::uint64_t> authSuccesses_{0};
    mutable std::atomic<std::uint64_t> authFailures_{0};
    mutable std::atomic<std::uint64_t> adminAuthSuccesses_{0};
    mutable std::atomic<std::uint64_t> adminAuthFailures_{0};
};

} // namespace sc
