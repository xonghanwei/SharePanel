#include "SharePanel/Group/GroupDirectory.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <set>

#include <QByteArray>
#include <QCryptographicHash>
#include <QDir>
#include <QFileInfo>
#include <QSqlError>
#include <QSqlQuery>
#include <QString>
#include <QVariant>
#include <QUuid>

#include "../identity/Sha256.h"

namespace sc {
namespace {

constexpr int kDefaultPasswordIterations = 20000;
constexpr std::uint32_t kFirstGroupId = 1001;
constexpr int kAdministratorRoleAdmin = 0;
constexpr int kAdministratorRoleSuper = 1;

QByteArray toQByteArray(const Bytes& bytes);

std::atomic<std::uint64_t> gConnectionSequence{0};

void setError(std::string* error, const std::string& message) {
    if (error) {
        *error = message;
    }
}

void setSqlError(std::string* error, const QSqlError& sqlError) {
    setError(error, sqlError.text().toStdString());
}

std::uint64_t nowUs() {
    using clock = std::chrono::steady_clock;
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            clock::now().time_since_epoch())
            .count());
}

Bytes sha256Bytes(const Bytes& input) {
    const std::string text(reinterpret_cast<const char*>(input.data()),
                           input.size());
    const auto digest = identity::detail::sha256(text);
    return Bytes(digest.begin(), digest.end());
}

Bytes derivePassword(const std::string& password,
                     const Bytes& salt,
                     int iterations) {
    Bytes input(salt.size() + password.size());
    if (!salt.empty()) {
        std::copy(salt.begin(), salt.end(), input.begin());
    }
    if (!password.empty()) {
        std::copy(password.begin(), password.end(), input.begin() + salt.size());
    }

    Bytes digest = sha256Bytes(input);
    for (int i = 1; i < std::max(1, iterations); ++i) {
        digest = sha256Bytes(digest);
    }
    return digest;
}

bool constantTimeEquals(const Bytes& lhs, const Bytes& rhs) {
    if (lhs.size() != rhs.size()) {
        return false;
    }
    unsigned char diff = 0;
    for (std::size_t i = 0; i < lhs.size(); ++i) {
        diff |= static_cast<unsigned char>(lhs[i] ^ rhs[i]);
    }
    return diff == 0;
}

Bytes randomSalt() {
    const QByteArray uuid = QUuid::createUuid().toByteArray();
    const QByteArray digest =
        QCryptographicHash::hash(uuid, QCryptographicHash::Sha256);
    const QByteArray salt = digest.left(16);
    return Bytes(salt.begin(), salt.end());
}

Bytes fixedDummySalt() {
    return Bytes(16, 0x5Au);
}

bool containsChineseCharacter(const std::string& text) {
    const QString value = QString::fromStdString(text);
    for (const QChar& character : value) {
        const ushort code = character.unicode();
        if ((code >= 0x3400 && code <= 0x9FFF) ||
            (code >= 0xF900 && code <= 0xFAFF)) {
            return true;
        }
    }
    return false;
}

bool isUniqueConstraintError(const QSqlError& sqlError) {
    const QString text = sqlError.text() + sqlError.databaseText();
    return text.contains(QLatin1String("UNIQUE constraint failed"),
                         Qt::CaseInsensitive);
}

bool ensureBootstrapSuperAdmin(QSqlDatabase* db, std::string* error) {
    if (!db) {
        setError(error, "database is not available");
        return false;
    }
    QSqlQuery query(*db);
    query.prepare(
        "SELECT role FROM administrators WHERE account = ?");
    query.addBindValue(QString::fromStdString(kSuperAdminAccount));
    if (!query.exec()) {
        setSqlError(error, query.lastError());
        return false;
    }
    if (query.next()) {
        if (query.value("role").toInt() == kAdministratorRoleSuper) {
            return true;
        }
        setError(error, "reserved super admin account is already in use");
        return false;
    }

    const Bytes salt = randomSalt();
    const Bytes hash = derivePassword(kSuperAdminInitialPassword, salt,
                                      kDefaultPasswordIterations);
    query.prepare(
        "INSERT INTO administrators(account, display_name, role, "
        "password_salt, password_hash, iterations, created_us, enabled, group_id) "
        "VALUES(?, ?, ?, ?, ?, ?, ?, 1, 0)");
    query.addBindValue(QString::fromStdString(kSuperAdminAccount));
    query.addBindValue(QStringLiteral("Super Administrator"));
    query.addBindValue(kAdministratorRoleSuper);
    query.addBindValue(toQByteArray(salt));
    query.addBindValue(toQByteArray(hash));
    query.addBindValue(kDefaultPasswordIterations);
    query.addBindValue(static_cast<qulonglong>(nowUs()));
    if (!query.exec()) {
        setSqlError(error, query.lastError());
        return false;
    }
    return true;
}

std::string transportAddress(const GroupRoute& route) {
    switch (route.transport) {
    case GroupTransport::Udp:
        return route.host + ":" + std::to_string(route.port);
    case GroupTransport::Tcp:
        return "tcp:" + std::to_string(route.tcpConnectionId);
    case GroupTransport::Mqtt:
        return "mqtt:" + route.topic;
    case GroupTransport::WebSocket:
        return "ws:" + route.topic;
    case GroupTransport::Unknown:
        break;
    }
    return {};
}

QByteArray toQByteArray(const Bytes& bytes) {
    return QByteArray(reinterpret_cast<const char*>(bytes.data()),
                      static_cast<qsizetype>(bytes.size()));
}

Bytes fromQByteArray(const QByteArray& bytes) {
    return Bytes(bytes.begin(), bytes.end());
}

bool groupPeerFromQuery(const QSqlQuery& query, GroupPeerInfo* out) {
    if (!out) {
        return false;
    }
    GroupPeerInfo peer;
    peer.guid = query.value("guid").toString().toStdString();
    peer.name = query.value("name").toString().toStdString();
    peer.alias = query.value("alias").toString().toStdString();
    if (peer.alias.empty()) {
        peer.alias = peer.name;
    }
    peer.groupId = query.value("group_id").toUInt();
    const auto transport = query.value("transport").toString();
    if (transport == QLatin1String("udp")) {
        peer.transport = GroupTransport::Udp;
    } else if (transport == QLatin1String("tcp")) {
        peer.transport = GroupTransport::Tcp;
    } else if (transport == QLatin1String("mqtt")) {
        peer.transport = GroupTransport::Mqtt;
    } else if (transport == QLatin1String("websocket")) {
        peer.transport = GroupTransport::WebSocket;
    }
    peer.transportAddress = query.value("transport_address").toString().toStdString();
    peer.udpClientId = query.value("udp_client_id").toUInt();
    peer.tcpConnectionId =
        static_cast<std::uint64_t>(query.value("tcp_connection_id").toULongLong());
    peer.online = query.value("online").toInt() != 0;
    peer.lastSeenUs = static_cast<std::uint64_t>(query.value("last_seen_us").toULongLong());
    *out = peer;
    return true;
}

// Resolve a group-unique display name for a client. Re-authentication with the
// same guid keeps its previous alias because the client's own row is excluded
// from the conflict set. Both "name" and "alias" of every other peer in the
// group are reserved so that a requested name never collides with an assigned
// alias (and vice versa).
std::string allocatePeerAlias(QSqlQuery* query,
                              std::uint32_t groupId,
                              const std::string& guid,
                              const std::string& name,
                              std::string* error) {
    if (!query) {
        setError(error, "internal alias allocation error");
        return name;
    }

    std::set<std::string> taken;
    query->prepare("SELECT guid, name, alias FROM peers WHERE group_id = ?");
    query->addBindValue(groupId);
    if (!query->exec()) {
        setSqlError(error, query->lastError());
        return name;
    }
    while (query->next()) {
        if (query->value("guid").toString().toStdString() == guid) {
            continue;
        }
        const auto otherName = query->value("name").toString().toStdString();
        const auto otherAlias = query->value("alias").toString().toStdString();
        if (!otherName.empty()) {
            taken.insert(otherName);
        }
        if (!otherAlias.empty()) {
            taken.insert(otherAlias);
        }
    }

    if (taken.find(name) == taken.end()) {
        return name;
    }
    for (std::size_t suffix = 2;; ++suffix) {
        const std::string candidate =
            name + " (" + std::to_string(suffix) + ")";
        if (taken.find(candidate) == taken.end()) {
            return candidate;
        }
    }
}

} // namespace

GroupDirectory::GroupDirectory(const QString& connectionName)
    : db_(QSqlDatabase::database(connectionName)),
      connectionName_(connectionName) {}

GroupDirectory::~GroupDirectory() {
    db_ = QSqlDatabase();
    QSqlDatabase::removeDatabase(connectionName_);
}

std::shared_ptr<GroupDirectory> GroupDirectory::open(const std::string& path,
                                                     std::string* error) {
    if (path.empty()) {
        setError(error, "group database path must not be empty");
        return nullptr;
    }

    const QString qpath = QString::fromStdString(path);
    const QFileInfo info(qpath);
    if (!info.absoluteDir().exists() &&
        !QDir().mkpath(info.absolutePath())) {
        setError(error, "cannot create group database directory");
        return nullptr;
    }

    const QString connectionName =
        QStringLiteral("sharepanel-group-%1")
            .arg(static_cast<qulonglong>(gConnectionSequence.fetch_add(1)));
    QSqlDatabase db = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"),
                                                connectionName);
    db.setDatabaseName(qpath);
    if (!db.open()) {
        setSqlError(error, db.lastError());
        QSqlDatabase::removeDatabase(connectionName);
        return nullptr;
    }

    QSqlQuery query(db);
    const char* kStatements[] = {
        "PRAGMA journal_mode=WAL",
        "PRAGMA foreign_keys=ON",
        "PRAGMA busy_timeout=5000",
        "CREATE TABLE IF NOT EXISTS groups ("
        "group_account TEXT PRIMARY KEY,"
        "group_id INTEGER NOT NULL UNIQUE,"
        "display_name TEXT NOT NULL,"
        "password_salt BLOB NOT NULL,"
        "password_hash BLOB NOT NULL,"
        "iterations INTEGER NOT NULL,"
        "created_us INTEGER NOT NULL,"
        "enabled INTEGER NOT NULL DEFAULT 1)",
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
        "PRIMARY KEY (group_id, account),"
        "UNIQUE (guid),"
        "FOREIGN KEY(group_id) REFERENCES groups(group_id) ON DELETE CASCADE)",
        "CREATE INDEX IF NOT EXISTS idx_peers_group ON peers(group_id, online)",
        "CREATE INDEX IF NOT EXISTS idx_client_accounts_group ON client_accounts(group_id)",
        "CREATE INDEX IF NOT EXISTS idx_groups_id ON groups(group_id)"
    };

    for (const char* statement : kStatements) {
        if (!query.exec(statement)) {
            setSqlError(error, query.lastError());
            db.close();
            QSqlDatabase::removeDatabase(connectionName);
            return nullptr;
        }
    }

    const char* kMigrations[] = {
        "ALTER TABLE peers ADD COLUMN udp_client_id INTEGER NOT NULL DEFAULT 0",
        "ALTER TABLE peers ADD COLUMN tcp_connection_id INTEGER NOT NULL DEFAULT 0",
        "ALTER TABLE peers ADD COLUMN alias TEXT NOT NULL DEFAULT ''",
        "UPDATE peers SET alias = name WHERE alias = ''"
    };
    for (const char* statement : kMigrations) {
        query.exec(statement);
    }

    if (!ensureBootstrapSuperAdmin(&db, error)) {
        db.close();
        QSqlDatabase::removeDatabase(connectionName);
        return nullptr;
    }

    auto directory = std::shared_ptr<GroupDirectory>(
        new GroupDirectory(connectionName));
    {
        std::lock_guard<std::mutex> lock(directory->mutex_);
        QSqlQuery countQuery(directory->db_);
        if (countQuery.exec("SELECT COUNT(*) FROM groups") && countQuery.next()) {
            directory->groupCount_.store(
                static_cast<std::size_t>(countQuery.value(0).toULongLong()));
        }
        if (countQuery.exec("SELECT COUNT(*) FROM peers") && countQuery.next()) {
            directory->peerCount_.store(
                static_cast<std::size_t>(countQuery.value(0).toULongLong()));
        }
    }
    return directory;
}

bool GroupDirectory::verifySuperAdminLocked(const std::string& account,
                                            const std::string& password,
                                            std::string* error) const {
    if (account.empty() || password.empty()) {
        adminAuthFailures_.fetch_add(1);
        setError(error, "super admin account and password are required");
        return false;
    }

    QSqlQuery query(db_);
    query.prepare(
        "SELECT role, enabled, password_salt, password_hash, iterations "
        "FROM administrators WHERE account = ?");
    query.addBindValue(QString::fromStdString(account));
    if (!query.exec()) {
        setSqlError(error, query.lastError());
        return false;
    }
    if (!query.next()) {
        const Bytes dummy = derivePassword(password, fixedDummySalt(),
                                           kDefaultPasswordIterations);
        (void)constantTimeEquals(dummy, dummy);
        adminAuthFailures_.fetch_add(1);
        setError(error, "invalid super admin credentials");
        return false;
    }

    const int role = query.value("role").toInt();
    const bool enabled = query.value("enabled").toInt() != 0;
    const Bytes salt = fromQByteArray(query.value("password_salt").toByteArray());
    const Bytes expected = fromQByteArray(query.value("password_hash").toByteArray());
    const int iterations = query.value("iterations").toInt();
    const Bytes actual = derivePassword(password, salt, iterations);
    if (role != kAdministratorRoleSuper || !enabled ||
        !constantTimeEquals(expected, actual)) {
        adminAuthFailures_.fetch_add(1);
        setError(error, "invalid super admin credentials");
        return false;
    }
    adminAuthSuccesses_.fetch_add(1);
    return true;
}

bool GroupDirectory::verifySuperAdmin(const std::string& account,
                                      const std::string& password,
                                      std::string* error) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return verifySuperAdminLocked(account, password, error);
}

bool GroupDirectory::allocateGroupIdLocked(QSqlQuery* query,
                                           std::uint32_t requestedGroupId,
                                           std::uint32_t* out,
                                           std::string* error) const {
    if (!query || !out) {
        setError(error, "internal allocation error");
        return false;
    }
    if (requestedGroupId == 1) {
        setError(error, "group id 1 is reserved for all groups");
        return false;
    }

    std::uint32_t groupId = requestedGroupId;
    if (groupId == 0) {
        if (!query->exec("SELECT MAX(group_id) AS max_id FROM groups")) {
            setSqlError(error, query->lastError());
            return false;
        }
        std::uint32_t nextId = kFirstGroupId;
        if (query->next()) {
            const auto maxId = query->value("max_id").toUInt();
            if (maxId >= kFirstGroupId) {
                nextId = maxId + 1;
            }
        }
        groupId = nextId;
    }

    query->prepare("SELECT 1 FROM groups WHERE group_id = ?");
    query->addBindValue(groupId);
    if (!query->exec()) {
        setSqlError(error, query->lastError());
        return false;
    }
    if (query->next()) {
        setError(error, "group id already exists");
        return false;
    }
    *out = groupId;
    return true;
}

bool GroupDirectory::createGroup(const std::string& superAdminAccount,
                                 const std::string& superAdminPassword,
                                 const std::string& account,
                                 const std::string& password,
                                 const std::string& displayName,
                                 std::uint32_t requestedGroupId,
                                 GroupInfo* out,
                                 std::string* error) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!verifySuperAdminLocked(superAdminAccount, superAdminPassword, error)) {
        return false;
    }
    std::string effectiveAccount = account;
    std::string effectivePassword = password;
    if (effectiveAccount.empty() || effectivePassword.empty()) {
        effectiveAccount = "grp-" + QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString();
        effectivePassword = QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString();
    }
    if (effectiveAccount == kSuperAdminAccount) {
        setError(error, "super admin account is reserved");
        return false;
    }

    QSqlQuery query(db_);
    query.prepare("SELECT 1 FROM groups WHERE group_account = ?");
    query.addBindValue(QString::fromStdString(effectiveAccount));
    if (!query.exec()) {
        setSqlError(error, query.lastError());
        return false;
    }
    if (query.next()) {
        setError(error, "group account already exists");
        return false;
    }
    query.prepare("SELECT 1 FROM administrators WHERE account = ?");
    query.addBindValue(QString::fromStdString(effectiveAccount));
    if (!query.exec()) {
        setSqlError(error, query.lastError());
        return false;
    }
    if (query.next()) {
        setError(error, "administrator account already exists");
        return false;
    }

    std::uint32_t groupId = 0;
    if (!allocateGroupIdLocked(&query, requestedGroupId, &groupId, error)) {
        return false;
    }

    const Bytes salt = randomSalt();
    const Bytes hash = derivePassword(effectivePassword, salt, kDefaultPasswordIterations);
    const auto now = static_cast<qulonglong>(nowUs());
    const QString name = displayName.empty()
                             ? QString::fromStdString(effectiveAccount)
                             : QString::fromStdString(displayName);

    if (!db_.transaction()) {
        setSqlError(error, db_.lastError());
        return false;
    }
    query.prepare(
        "INSERT INTO groups(group_account, group_id, display_name, "
        "password_salt, password_hash, iterations, created_us, enabled) "
        "VALUES(?, ?, ?, ?, ?, ?, ?, 1)");
    query.addBindValue(QString::fromStdString(effectiveAccount));
    query.addBindValue(groupId);
    query.addBindValue(name);
    query.addBindValue(toQByteArray(salt));
    query.addBindValue(toQByteArray(hash));
    query.addBindValue(kDefaultPasswordIterations);
    query.addBindValue(now);
    if (!query.exec()) {
        db_.rollback();
        setSqlError(error, query.lastError());
        return false;
    }
    query.prepare(
        "INSERT INTO administrators(account, display_name, role, "
        "password_salt, password_hash, iterations, created_us, enabled, group_id) "
        "VALUES(?, ?, ?, ?, ?, ?, ?, 1, ?)");
    query.addBindValue(QString::fromStdString(effectiveAccount));
    query.addBindValue(name);
    query.addBindValue(kAdministratorRoleAdmin);
    query.addBindValue(toQByteArray(salt));
    query.addBindValue(toQByteArray(hash));
    query.addBindValue(kDefaultPasswordIterations);
    query.addBindValue(now);
    query.addBindValue(groupId);
    if (!query.exec()) {
        db_.rollback();
        setSqlError(error, query.lastError());
        return false;
    }
    if (!db_.commit()) {
        setSqlError(error, db_.lastError());
        return false;
    }

    groupCount_.fetch_add(1);
    if (out) {
        out->account = effectiveAccount;
        out->groupId = groupId;
        out->displayName = name.toStdString();
    }
    return true;
}

bool GroupDirectory::createGroup(const std::string& account,
                                 const std::string& password,
                                 const std::string& displayName,
                                 std::uint32_t requestedGroupId,
                                 GroupInfo* out,
                                 std::string* error) {
    (void)account;
    (void)password;
    (void)displayName;
    (void)requestedGroupId;
    (void)out;
    setError(error, "super admin credentials are required to create administrator accounts");
    return false;
}

bool GroupDirectory::deleteAdministrator(const std::string& superAdminAccount,
                                         const std::string& superAdminPassword,
                                         const std::string& account,
                                         std::string* error) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!verifySuperAdminLocked(superAdminAccount, superAdminPassword, error)) {
        return false;
    }
    if (account.empty()) {
        setError(error, "administrator account must not be empty");
        return false;
    }
    if (account == kSuperAdminAccount) {
        setError(error, "super admin account cannot be deleted");
        return false;
    }

    QSqlQuery query(db_);
    query.prepare(
        "SELECT role, group_id FROM administrators WHERE account = ? AND enabled = 1");
    query.addBindValue(QString::fromStdString(account));
    if (!query.exec()) {
        setSqlError(error, query.lastError());
        return false;
    }
    if (!query.next()) {
        setError(error, "administrator account not found");
        return false;
    }
    if (query.value("role").toInt() == kAdministratorRoleSuper) {
        setError(error, "super admin account cannot be deleted");
        return false;
    }
    const std::uint32_t groupId = query.value("group_id").toUInt();

    if (!db_.transaction()) {
        setSqlError(error, db_.lastError());
        return false;
    }
    query.prepare("SELECT COUNT(*) AS peer_count FROM peers WHERE group_id = ?");
    query.addBindValue(groupId);
    std::size_t removedPeers = 0;
    if (!query.exec()) {
        db_.rollback();
        setSqlError(error, query.lastError());
        return false;
    }
    if (query.next()) {
        removedPeers = static_cast<std::size_t>(query.value("peer_count").toULongLong());
    }
    query.prepare("DELETE FROM groups WHERE group_account = ?");
    query.addBindValue(QString::fromStdString(account));
    if (!query.exec()) {
        db_.rollback();
        setSqlError(error, query.lastError());
        return false;
    }
    query.prepare("DELETE FROM administrators WHERE account = ?");
    query.addBindValue(QString::fromStdString(account));
    if (!query.exec()) {
        db_.rollback();
        setSqlError(error, query.lastError());
        return false;
    }
    if (!db_.commit()) {
        setSqlError(error, db_.lastError());
        return false;
    }
    const auto currentGroups = groupCount_.load();
    const auto currentPeers = peerCount_.load();
    groupCount_.store(currentGroups > 0 ? currentGroups - 1 : 0);
    peerCount_.store(currentPeers > removedPeers ? currentPeers - removedPeers : 0);
    return true;
}

bool GroupDirectory::listAdministrators(const std::string& superAdminAccount,
                                        const std::string& superAdminPassword,
                                        std::vector<AdministratorInfo>* out,
                                        std::string* error) const {
    if (!out) {
        setError(error, "out must not be null");
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (!verifySuperAdminLocked(superAdminAccount, superAdminPassword, error)) {
        return false;
    }
    out->clear();
    QSqlQuery query(db_);
    if (!query.exec(
            "SELECT account, display_name, role, enabled, group_id "
            "FROM administrators ORDER BY role DESC, account")) {
        setSqlError(error, query.lastError());
        return false;
    }
    while (query.next()) {
        AdministratorInfo info;
        info.account = query.value("account").toString().toStdString();
        info.displayName = query.value("display_name").toString().toStdString();
        info.superAdmin = query.value("role").toInt() == kAdministratorRoleSuper;
        info.enabled = query.value("enabled").toInt() != 0;
        info.groupId = query.value("group_id").toUInt();
        out->push_back(std::move(info));
    }
    return true;
}

bool GroupDirectory::createClientAccount(
    const std::string& superAdminAccount,
    const std::string& superAdminPassword,
    const std::string& account,
    const std::string& guid,
    std::uint32_t groupId,
    const std::string& password,
    const std::string& displayName,
    ClientAccountInfo* out,
    std::string* error) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!verifySuperAdminLocked(superAdminAccount, superAdminPassword, error)) {
        return false;
    }
    if (account.empty()) {
        setError(error, "client account must not be empty");
        return false;
    }
    if (containsChineseCharacter(account)) {
        setError(error, "client account must not contain Chinese characters");
        return false;
    }
    if (guid.empty()) {
        setError(error, "client guid must not be empty");
        return false;
    }
    if (password.empty()) {
        setError(error, "client password must not be empty");
        return false;
    }

    QSqlQuery query(db_);
    query.prepare("SELECT 1 FROM groups WHERE group_id = ?");
    query.addBindValue(groupId);
    if (!query.exec()) {
        setSqlError(error, query.lastError());
        return false;
    }
    if (!query.next()) {
        setError(error, "group not found");
        return false;
    }

    query.prepare(
        "SELECT 1 FROM client_accounts WHERE group_id = ? AND account = ?");
    query.addBindValue(groupId);
    query.addBindValue(QString::fromStdString(account));
    if (!query.exec()) {
        setSqlError(error, query.lastError());
        return false;
    }
    if (query.next()) {
        setError(error, "client account already exists in group");
        return false;
    }

    query.prepare("SELECT 1 FROM client_accounts WHERE guid = ?");
    query.addBindValue(QString::fromStdString(guid));
    if (!query.exec()) {
        setSqlError(error, query.lastError());
        return false;
    }
    if (query.next()) {
        setError(error, "client guid already exists");
        return false;
    }

    const std::string name = displayName.empty() ? account : displayName;
    const Bytes salt = randomSalt();
    const Bytes hash = derivePassword(password, salt, kDefaultPasswordIterations);

    query.prepare(
        "INSERT INTO client_accounts(account, guid, group_id, display_name, "
        "password_salt, password_hash, iterations, enabled, created_us) "
        "VALUES(?, ?, ?, ?, ?, ?, ?, 1, ?)");
    query.addBindValue(QString::fromStdString(account));
    query.addBindValue(QString::fromStdString(guid));
    query.addBindValue(groupId);
    query.addBindValue(QString::fromStdString(name));
    query.addBindValue(toQByteArray(salt));
    query.addBindValue(toQByteArray(hash));
    query.addBindValue(kDefaultPasswordIterations);
    query.addBindValue(static_cast<qulonglong>(nowUs()));
    if (!query.exec()) {
        const QSqlError sqlError = query.lastError();
        if (isUniqueConstraintError(sqlError)) {
            QSqlQuery conflictQuery(db_);
            conflictQuery.prepare("SELECT 1 FROM client_accounts WHERE guid = ?");
            conflictQuery.addBindValue(QString::fromStdString(guid));
            if (conflictQuery.exec() && conflictQuery.next()) {
                setError(error, "client guid already exists");
                return false;
            }
            setError(error, "client account already exists in group");
            return false;
        }
        setSqlError(error, sqlError);
        return false;
    }

    if (out) {
        out->account = account;
        out->guid = guid;
        out->groupId = groupId;
        out->displayName = name;
        out->enabled = true;
    }
    return true;
}

bool GroupDirectory::listClientAccounts(const std::string& superAdminAccount,
                                        const std::string& superAdminPassword,
                                        std::uint32_t groupId,
                                        std::vector<ClientAccountInfo>* out,
                                        std::string* error) const {
    if (!out) {
        setError(error, "out must not be null");
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (!verifySuperAdminLocked(superAdminAccount, superAdminPassword, error)) {
        return false;
    }
    out->clear();
    QSqlQuery query(db_);
    query.prepare(
        "SELECT account, guid, group_id, display_name, enabled "
        "FROM client_accounts WHERE group_id = ? ORDER BY account");
    query.addBindValue(groupId);
    if (!query.exec()) {
        setSqlError(error, query.lastError());
        return false;
    }
    while (query.next()) {
        ClientAccountInfo info;
        info.account = query.value("account").toString().toStdString();
        info.guid = query.value("guid").toString().toStdString();
        info.groupId = query.value("group_id").toUInt();
        info.displayName = query.value("display_name").toString().toStdString();
        info.enabled = query.value("enabled").toInt() != 0;
        out->push_back(std::move(info));
    }
    return true;
}

bool GroupDirectory::deleteClientAccount(
    const std::string& superAdminAccount,
    const std::string& superAdminPassword,
    std::uint32_t groupId,
    const std::string& account,
    std::string* error) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!verifySuperAdminLocked(superAdminAccount, superAdminPassword, error)) {
        return false;
    }
    if (account.empty()) {
        setError(error, "client account must not be empty");
        return false;
    }

    QSqlQuery query(db_);
    query.prepare(
        "DELETE FROM client_accounts WHERE group_id = ? AND account = ?");
    query.addBindValue(groupId);
    query.addBindValue(QString::fromStdString(account));
    if (!query.exec()) {
        setSqlError(error, query.lastError());
        return false;
    }
    if (query.numRowsAffected() == 0) {
        setError(error, "client account not found");
        return false;
    }
    return true;
}

bool GroupDirectory::changeSuperAdminPassword(const std::string& account,
                                              const std::string& currentPassword,
                                              const std::string& newPassword,
                                              std::string* error) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!verifySuperAdminLocked(account, currentPassword, error)) {
        return false;
    }
    if (newPassword.empty()) {
        setError(error, "new password must not be empty");
        return false;
    }
    const Bytes salt = randomSalt();
    const Bytes hash = derivePassword(newPassword, salt, kDefaultPasswordIterations);
    QSqlQuery query(db_);
    query.prepare(
        "UPDATE administrators SET password_salt = ?, password_hash = ?, "
        "iterations = ? WHERE account = ? AND role = ? AND enabled = 1");
    query.addBindValue(toQByteArray(salt));
    query.addBindValue(toQByteArray(hash));
    query.addBindValue(kDefaultPasswordIterations);
    query.addBindValue(QString::fromStdString(account));
    query.addBindValue(kAdministratorRoleSuper);
    if (!query.exec()) {
        setSqlError(error, query.lastError());
        return false;
    }
    return true;
}

bool GroupDirectory::authenticate(const std::string& account,
                                  const std::string& password,
                                  const std::string& guid,
                                  const std::string& name,
                                  const GroupRoute& route,
                                  GroupPeerInfo* out,
                                  std::string* error) {
    if (account.empty() || password.empty() || guid.empty()) {
        authFailures_.fetch_add(1);
        setError(error, "account, password and guid are required");
        return false;
    }
    // The peer's display name comes from its client account record. The
    // request-supplied name is kept for API compatibility only.
    (void)name;

    std::lock_guard<std::mutex> lock(mutex_);
    QSqlQuery query(db_);

    // A guid is globally unique and identifies both the client account and
    // the group it belongs to. Group account login is no longer supported.
    query.prepare(
        "SELECT group_id, account, password_salt, password_hash, iterations, "
        "display_name, enabled FROM client_accounts WHERE guid = ?");
    query.addBindValue(QString::fromStdString(guid));
    if (!query.exec()) {
        authFailures_.fetch_add(1);
        setSqlError(error, query.lastError());
        return false;
    }
    if (!query.next() || query.value("enabled").toInt() == 0) {
        authFailures_.fetch_add(1);
        setError(error, "client account not found or disabled");
        return false;
    }

    const std::string storedAccount =
        query.value("account").toString().toStdString();
    if (storedAccount != account) {
        authFailures_.fetch_add(1);
        setError(error, "client account does not match guid");
        return false;
    }

    const Bytes salt =
        fromQByteArray(query.value("password_salt").toByteArray());
    const Bytes expected =
        fromQByteArray(query.value("password_hash").toByteArray());
    const int iterations = query.value("iterations").toInt();
    const Bytes actual = derivePassword(password, salt, iterations);
    if (!constantTimeEquals(expected, actual)) {
        authFailures_.fetch_add(1);
        setError(error, "invalid client account password");
        return false;
    }

    const std::uint32_t resolvedGroupId = query.value("group_id").toUInt();
    std::string peerName =
        query.value("display_name").toString().toStdString();
    if (peerName.empty()) {
        peerName = account;
    }

    std::string aliasError;
    const std::string alias =
        allocatePeerAlias(&query, resolvedGroupId, guid, peerName, &aliasError);
    if (!aliasError.empty()) {
        authFailures_.fetch_add(1);
        setError(error, aliasError);
        return false;
    }

    const auto now = static_cast<qulonglong>(nowUs());
    const QString transport =
        route.transport == GroupTransport::Udp
            ? QStringLiteral("udp")
            : route.transport == GroupTransport::Tcp
                  ? QStringLiteral("tcp")
                  : route.transport == GroupTransport::Mqtt
                        ? QStringLiteral("mqtt")
                        : route.transport == GroupTransport::WebSocket
                              ? QStringLiteral("websocket")
                              : QStringLiteral("unknown");

    query.prepare(
        "INSERT INTO peers(guid, name, alias, group_id, transport, "
        "transport_address, udp_client_id, tcp_connection_id, "
        "online, last_seen_us) "
        "VALUES(?, ?, ?, ?, ?, ?, ?, ?, 1, ?) "
        "ON CONFLICT(guid) DO UPDATE SET "
        "name=excluded.name, alias=excluded.alias, "
        "group_id=excluded.group_id, "
        "transport=excluded.transport, "
        "transport_address=excluded.transport_address, "
        "udp_client_id=excluded.udp_client_id, "
        "tcp_connection_id=excluded.tcp_connection_id, "
        "online=1, last_seen_us=excluded.last_seen_us");
    query.addBindValue(QString::fromStdString(guid));
    query.addBindValue(QString::fromStdString(peerName));
    query.addBindValue(QString::fromStdString(alias));
    query.addBindValue(resolvedGroupId);
    query.addBindValue(transport);
    query.addBindValue(QString::fromStdString(transportAddress(route)));
    query.addBindValue(route.udpClientId);
    query.addBindValue(static_cast<qulonglong>(route.tcpConnectionId));
    query.addBindValue(now);
    if (!query.exec()) {
        authFailures_.fetch_add(1);
        setSqlError(error, query.lastError());
        return false;
    }

    authSuccesses_.fetch_add(1);
    if (out) {
        out->guid = guid;
        out->name = peerName;
        out->alias = alias;
        out->groupId = resolvedGroupId;
        out->transport = route.transport;
        out->transportAddress = transportAddress(route);
        out->udpClientId = route.udpClientId;
        out->tcpConnectionId = route.tcpConnectionId;
        out->online = true;
        out->lastSeenUs = static_cast<std::uint64_t>(now);
    }
    return true;
}

bool GroupDirectory::verifyClientCredentials(const std::string& account,
                                             const std::string& password,
                                             const std::string& guid,
                                             std::uint32_t* groupId,
                                             std::string* displayName,
                                             std::string* error) const {
    if (account.empty() || password.empty() || guid.empty()) {
        authFailures_.fetch_add(1);
        setError(error, "account, password and guid are required");
        return false;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    QSqlQuery query(db_);
    query.prepare(
        "SELECT group_id, account, password_salt, password_hash, iterations, "
        "display_name, enabled FROM client_accounts WHERE guid = ?");
    query.addBindValue(QString::fromStdString(guid));
    if (!query.exec()) {
        authFailures_.fetch_add(1);
        setSqlError(error, query.lastError());
        return false;
    }
    if (!query.next() || query.value("enabled").toInt() == 0) {
        authFailures_.fetch_add(1);
        setError(error, "client account not found or disabled");
        return false;
    }
    if (query.value("account").toString().toStdString() != account) {
        authFailures_.fetch_add(1);
        setError(error, "client account does not match guid");
        return false;
    }

    const Bytes salt =
        fromQByteArray(query.value("password_salt").toByteArray());
    const Bytes expected =
        fromQByteArray(query.value("password_hash").toByteArray());
    const int iterations = query.value("iterations").toInt();
    if (!constantTimeEquals(expected, derivePassword(password, salt, iterations))) {
        authFailures_.fetch_add(1);
        setError(error, "invalid client account password");
        return false;
    }

    if (groupId) {
        *groupId = query.value("group_id").toUInt();
    }
    if (displayName) {
        *displayName = query.value("display_name").toString().toStdString();
        if (displayName->empty()) {
            *displayName = account;
        }
    }
    authSuccesses_.fetch_add(1);
    return true;
}

bool GroupDirectory::findPeerByGuid(const std::string& guid,
                                    GroupPeerInfo* out,
                                    std::string* error) const {
    if (guid.empty()) {
        setError(error, "guid must not be empty");
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    QSqlQuery query(db_);
    query.prepare("SELECT * FROM peers WHERE guid = ?");
    query.addBindValue(QString::fromStdString(guid));
    if (!query.exec()) {
        setSqlError(error, query.lastError());
        return false;
    }
    if (!query.next()) {
        setError(error, "client guid not found");
        return false;
    }
    return groupPeerFromQuery(query, out);
}

bool GroupDirectory::listPeers(std::uint32_t groupId,
                               const std::string& excludeGuid,
                               std::vector<GroupPeerInfo>* out,
                               std::string* error) const {
    if (!out) {
        setError(error, "out must not be null");
        return false;
    }
    out->clear();

    std::lock_guard<std::mutex> lock(mutex_);
    QSqlQuery query(db_);
    query.prepare(
        "SELECT * FROM peers WHERE group_id = ? AND online = 1 AND guid <> ? "
        "ORDER BY last_seen_us DESC, guid");
    query.addBindValue(groupId);
    query.addBindValue(QString::fromStdString(excludeGuid));
    if (!query.exec()) {
        setSqlError(error, query.lastError());
        return false;
    }
    while (query.next()) {
        GroupPeerInfo peer;
        groupPeerFromQuery(query, &peer);
        out->push_back(std::move(peer));
    }
    return true;
}

bool GroupDirectory::resolveTarget(std::uint32_t requesterGroupId,
                                   const std::string& targetGuid,
                                   GroupPeerInfo* out,
                                   std::string* error) const {
    GroupPeerInfo peer;
    if (!findPeerByGuid(targetGuid, &peer, error)) {
        return false;
    }
    if (!peer.online) {
        setError(error, "target client is offline");
        return false;
    }
    if (peer.groupId != requesterGroupId) {
        setError(error, "cross-group delivery denied");
        return false;
    }
    if (out) {
        *out = peer;
    }
    return true;
}

bool GroupDirectory::unregister(const std::string& guid, std::string* error) {
    if (guid.empty()) {
        setError(error, "guid must not be empty");
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    QSqlQuery query(db_);
    query.prepare(
        "UPDATE peers SET online = 0, transport_address = '', "
        "udp_client_id = 0, tcp_connection_id = 0 WHERE guid = ?");
    query.addBindValue(QString::fromStdString(guid));
    if (!query.exec()) {
        setSqlError(error, query.lastError());
        return false;
    }
    return true;
}

std::vector<GroupInfo> GroupDirectory::groups() const {
    std::vector<GroupInfo> result;
    std::lock_guard<std::mutex> lock(mutex_);
    QSqlQuery query(db_);
    if (!query.exec(
            "SELECT group_account, group_id, display_name FROM groups "
            "ORDER BY group_id")) {
        return result;
    }
    while (query.next()) {
        GroupInfo info;
        info.account = query.value("group_account").toString().toStdString();
        info.groupId = query.value("group_id").toUInt();
        info.displayName = query.value("display_name").toString().toStdString();
        result.push_back(std::move(info));
    }
    return result;
}

} // namespace sc
