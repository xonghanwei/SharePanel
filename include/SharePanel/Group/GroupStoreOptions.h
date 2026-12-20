#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace sc {

class GroupDirectory;

struct PostgresStoreOptions {
    std::string host = "127.0.0.1";
    std::uint16_t port = 5432;
    std::string databaseName = "sharepanel";
    std::string user;
    std::string password;
    std::string sslMode = "prefer";
    std::uint32_t connectTimeoutMs = 5000;
    std::uint32_t poolSize = 8;
};

struct GroupStoreOptions {
    // Driver name registered in GroupDatabaseRegistry: "sqlite", "postgres".
    // Additional database backends can be registered at runtime with
    // GroupDatabaseRegistry::registerDriver().
    std::string driver = "sqlite";
    std::string databasePath = "sharepanel_groups.sqlite3";
    PostgresStoreOptions postgres;
    bool autoMigrate = true;
    // Backend-specific extension options for drivers added later.
    std::map<std::string, std::string> extraOptions;
};

using GroupDirectoryFactory = std::function<std::shared_ptr<GroupDirectory>(
    const GroupStoreOptions& options, std::string* error)>;

class GroupDatabaseRegistry final {
public:
    static GroupDatabaseRegistry& instance();

    void registerDriver(const std::string& name, GroupDirectoryFactory factory);
    bool hasDriver(const std::string& name) const;
    std::vector<std::string> drivers() const;

    std::shared_ptr<GroupDirectory> open(const GroupStoreOptions& options,
                                         std::string* error = nullptr) const;

    static std::string normalizeName(const std::string& name);
    static void ensureBuiltinDriversRegistered();

private:
    GroupDatabaseRegistry() = default;

    mutable std::mutex mutex_;
    std::map<std::string, GroupDirectoryFactory> factories_;
};

} // namespace sc
