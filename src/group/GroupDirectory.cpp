#include "SharePanel/Group/GroupDirectory.h"

#include <algorithm>
#include <cctype>
#include <mutex>

#include "PostgresGroupDirectory.h"
#include "SqliteGroupDirectory.h"

namespace sc {

namespace {

std::string trimLower(const std::string& value) {
    std::size_t begin = 0;
    while (begin < value.size() &&
           std::isspace(static_cast<unsigned char>(value[begin]))) {
        ++begin;
    }
    std::size_t end = value.size();
    while (end > begin &&
           std::isspace(static_cast<unsigned char>(value[end - 1]))) {
        --end;
    }
    std::string out = value.substr(begin, end - begin);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

void setError(std::string* error, const std::string& message) {
    if (error) {
        *error = message;
    }
}

} // namespace

std::string GroupDatabaseRegistry::normalizeName(const std::string& name) {
    const std::string normalized = trimLower(name);
    if (normalized.empty()) {
        return "sqlite";
    }
    if (normalized == "sqlite" || normalized == "sqlite3" ||
        normalized == "qsqlite") {
        return "sqlite";
    }
    if (normalized == "postgres" || normalized == "postgresql" ||
        normalized == "pgsql" || normalized == "psql" ||
        normalized == "qpsql") {
        return "postgres";
    }
    return normalized;
}

GroupDatabaseRegistry& GroupDatabaseRegistry::instance() {
    static GroupDatabaseRegistry registry;
    return registry;
}

void GroupDatabaseRegistry::ensureBuiltinDriversRegistered() {
    static std::once_flag once;
    std::call_once(once, []() {
        auto& registry = GroupDatabaseRegistry::instance();
        registry.registerDriver(
            "sqlite", [](const GroupStoreOptions& options, std::string* error) {
                return SqliteGroupDirectory::open(options, error);
            });
        registry.registerDriver(
            "postgres", [](const GroupStoreOptions& options, std::string* error) {
                return PostgresGroupDirectory::open(options, error);
            });
    });
}

void GroupDatabaseRegistry::registerDriver(const std::string& name,
                                           GroupDirectoryFactory factory) {
    const std::string key = normalizeName(name);
    if (key.empty() || !factory) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    factories_[key] = std::move(factory);
}

bool GroupDatabaseRegistry::hasDriver(const std::string& name) const {
    ensureBuiltinDriversRegistered();
    const std::string key = normalizeName(name);
    std::lock_guard<std::mutex> lock(mutex_);
    return factories_.find(key) != factories_.end();
}

std::vector<std::string> GroupDatabaseRegistry::drivers() const {
    ensureBuiltinDriversRegistered();
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::string> out;
    out.reserve(factories_.size());
    for (const auto& entry : factories_) {
        out.push_back(entry.first);
    }
    return out;
}

std::shared_ptr<GroupDirectory> GroupDatabaseRegistry::open(
    const GroupStoreOptions& options, std::string* error) const {
    ensureBuiltinDriversRegistered();
    const std::string key = normalizeName(options.driver);
    GroupDirectoryFactory factory;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = factories_.find(key);
        if (it != factories_.end()) {
            factory = it->second;
        }
    }
    if (!factory) {
        setError(error, "unsupported group database driver: " + options.driver);
        return nullptr;
    }
    return factory(options, error);
}

std::shared_ptr<GroupDirectory> GroupDirectory::open(const std::string& path,
                                                     std::string* error) {
    if (path.empty()) {
        setError(error, "group database path must not be empty");
        return nullptr;
    }
    GroupStoreOptions options;
    options.driver = "sqlite";
    options.databasePath = path;
    return open(options, error);
}

std::shared_ptr<GroupDirectory> GroupDirectory::open(const GroupStoreOptions& options,
                                                     std::string* error) {
    return GroupDatabaseRegistry::instance().open(options, error);
}

} // namespace sc
