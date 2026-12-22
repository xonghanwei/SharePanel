#include "QSqlGroupDirectory.h"

#include <QSqlQuery>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <set>
#include <utility>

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
    peer.primary = query.value("is_primary").toInt() != 0;
    peer.roleId = query.value("role_id").toUInt();
    peer.roleName = query.value("role_name").toString().toStdString();
    *out = peer;
    return true;
}

bool findPeerByGuidInDb(QSqlDatabase& db,
                        const std::string& guid,
                        GroupPeerInfo* out,
                        std::string* error) {
    QSqlQuery query(db);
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

QString QSqlGroupDirectory::nextConnectionName(const char* prefix) {
    return QStringLiteral("%1-%2")
        .arg(QString::fromLatin1(prefix))
        .arg(static_cast<qulonglong>(gConnectionSequence.fetch_add(1)));
}

bool QSqlGroupDirectory::initializeBootstrapSuperAdmin(QSqlDatabase* db,
                                                       std::string* error) {
    return ensureBootstrapSuperAdmin(db, error);
}

bool QSqlGroupDirectory::acquireAllocationLock(QSqlDatabase* db,
                                               const char* lockName,
                                               std::string* error) {
    (void)db;
    (void)lockName;
    (void)error;
    return true;
}

bool QSqlGroupDirectory::finishOpen(const GroupStoreOptions& options,
                                    std::string* error) {
    auto connection = acquireConnection(error);
    if (!connection) {
        return false;
    }
    QSqlDatabase& db = connection->database();
    if (options.autoMigrate) {
        if (!initializeSchema(&db, error)) {
            return false;
        }
    } else {
        QSqlQuery check(db);
        const char* tables[] = {"administrators", "groups", "peers",
                                "client_accounts", "program_types",
                                "group_servers"};
        for (const char* table : tables) {
            if (!check.exec(QStringLiteral("SELECT 1 FROM %1 LIMIT 0")
                                .arg(QString::fromLatin1(table)))) {
                const QString detail = check.lastError().text();
                setError(error, std::string("group database schema is not initialized (") +
                                    backendName() + "): " + detail.toStdString());
                return false;
            }
        }
    }
    if (!initializeBootstrapSuperAdmin(&db, error)) {
        return false;
    }
    QSqlQuery countQuery(db);
    if (countQuery.exec("SELECT COUNT(*) FROM groups") && countQuery.next()) {
        groupCount_.store(static_cast<std::size_t>(countQuery.value(0).toULongLong()));
    }
    if (countQuery.exec("SELECT COUNT(*) FROM peers") && countQuery.next()) {
        peerCount_.store(static_cast<std::size_t>(countQuery.value(0).toULongLong()));
    }
    return true;
}

bool QSqlGroupDirectory::verifySuperAdminLocked(QSqlDatabase& db,
                                            const std::string& account,
                                            const std::string& password,
                                            std::string* error) const {
    if (account.empty() || password.empty()) {
        adminAuthFailures_.fetch_add(1);
        setError(error, "super admin account and password are required");
        return false;
    }

    QSqlQuery query(db);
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

bool QSqlGroupDirectory::verifySuperAdmin(const std::string& account,
                                      const std::string& password,
                                      std::string* error) const {
    auto connection = acquireConnection(error);
    if (!connection) {
        return false;
    }
    return verifySuperAdminLocked(connection->database(), account, password, error);
}

bool QSqlGroupDirectory::allocateGroupIdLocked(QSqlQuery* query,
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

bool QSqlGroupDirectory::createGroup(const std::string& superAdminAccount,
                                 const std::string& superAdminPassword,
                                 const std::string& account,
                                 const std::string& password,
                                 const std::string& displayName,
                                 std::uint32_t requestedGroupId,
                                 GroupInfo* out,
                                 std::string* error,
                                 std::uint32_t programTypeId) {
    auto connection = acquireConnection(error);
    if (!connection) {
        return false;
    }
    QSqlDatabase& db = connection->database();
    if (!verifySuperAdminLocked(db, superAdminAccount, superAdminPassword, error)) {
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

    QSqlQuery query(db);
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

    if (programTypeId != 0) {
        query.prepare("SELECT 1 FROM program_types WHERE id = ?");
        query.addBindValue(programTypeId);
        if (!query.exec()) {
            setSqlError(error, query.lastError());
            return false;
        }
        if (!query.next()) {
            setError(error, "program type not found");
            return false;
        }
    }

    if (!db.transaction()) {
        setSqlError(error, db.lastError());
        return false;
    }
    if (!acquireAllocationLock(&db, "groups", error)) {
        db.rollback();
        return false;
    }
    std::uint32_t groupId = 0;
    if (!allocateGroupIdLocked(&query, requestedGroupId, &groupId, error)) {
        db.rollback();
        return false;
    }

    const Bytes salt = randomSalt();
    const Bytes hash = derivePassword(effectivePassword, salt, kDefaultPasswordIterations);
    const auto now = static_cast<qulonglong>(nowUs());
    const QString name = displayName.empty()
                             ? QString::fromStdString(effectiveAccount)
                             : QString::fromStdString(displayName);
    query.prepare(
        "INSERT INTO groups(group_account, group_id, display_name, "
        "password_salt, password_hash, iterations, created_us, enabled, "
        "program_type_id) "
        "VALUES(?, ?, ?, ?, ?, ?, ?, 1, ?)");
    query.addBindValue(QString::fromStdString(effectiveAccount));
    query.addBindValue(groupId);
    query.addBindValue(name);
    query.addBindValue(toQByteArray(salt));
    query.addBindValue(toQByteArray(hash));
    query.addBindValue(kDefaultPasswordIterations);
    query.addBindValue(now);
    query.addBindValue(programTypeId);
    if (!query.exec()) {
        db.rollback();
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
        db.rollback();
        setSqlError(error, query.lastError());
        return false;
    }
    query.prepare(
        "INSERT INTO roles(group_id, role_id, name, created_us) "
        "VALUES(?, ?, ?, ?)");
    query.addBindValue(groupId);
    query.addBindValue(static_cast<int>(kDefaultGroupRoleId));
    query.addBindValue(QString::fromStdString(kDefaultGroupRoleName));
    query.addBindValue(now);
    if (!query.exec()) {
        db.rollback();
        setSqlError(error, query.lastError());
        return false;
    }
    if (!db.commit()) {
        setSqlError(error, db.lastError());
        return false;
    }

    groupCount_.fetch_add(1);
    if (out) {
        out->account = effectiveAccount;
        out->groupId = groupId;
        out->displayName = name.toStdString();
        out->programTypeId = programTypeId;
    }
    return true;
}

bool QSqlGroupDirectory::createGroup(const std::string& account,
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

bool QSqlGroupDirectory::setGroupProgramType(const std::string& superAdminAccount,
                                         const std::string& superAdminPassword,
                                         std::uint32_t groupId,
                                         std::uint32_t programTypeId,
                                         std::string* error) {
    auto connection = acquireConnection(error);
    if (!connection) {
        return false;
    }
    QSqlDatabase& db = connection->database();
    if (!verifySuperAdminLocked(db, superAdminAccount, superAdminPassword, error)) {
        return false;
    }
    if (programTypeId == 0) {
        setError(error, "program type must not be zero");
        return false;
    }
    if (groupId == 0) {
        setError(error, "group not found");
        return false;
    }

    QSqlQuery query(db);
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

    if (programTypeId != 0) {
        query.prepare("SELECT 1 FROM program_types WHERE id = ?");
        query.addBindValue(programTypeId);
        if (!query.exec()) {
            setSqlError(error, query.lastError());
            return false;
        }
        if (!query.next()) {
            setError(error, "program type not found");
            return false;
        }
    }

    if (!db.transaction()) {
        setSqlError(error, db.lastError());
        return false;
    }
    query.prepare("UPDATE groups SET program_type_id = ? WHERE group_id = ?");
    query.addBindValue(programTypeId);
    query.addBindValue(groupId);
    if (!query.exec()) {
        db.rollback();
        setSqlError(error, query.lastError());
        return false;
    }
    query.prepare(
        "UPDATE client_accounts SET program_type_id = ? WHERE group_id = ?");
    query.addBindValue(programTypeId);
    query.addBindValue(groupId);
    if (!query.exec()) {
        db.rollback();
        setSqlError(error, query.lastError());
        return false;
    }
    if (!db.commit()) {
        setSqlError(error, db.lastError());
        return false;
    }
    return true;
}

bool QSqlGroupDirectory::deleteAdministrator(const std::string& superAdminAccount,
                                         const std::string& superAdminPassword,
                                         const std::string& account,
                                         std::string* error) {
    auto connection = acquireConnection(error);
    if (!connection) {
        return false;
    }
    QSqlDatabase& db = connection->database();
    if (!verifySuperAdminLocked(db, superAdminAccount, superAdminPassword, error)) {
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

    QSqlQuery query(db);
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

    if (!db.transaction()) {
        setSqlError(error, db.lastError());
        return false;
    }
    query.prepare("SELECT COUNT(*) AS peer_count FROM peers WHERE group_id = ?");
    query.addBindValue(groupId);
    std::size_t removedPeers = 0;
    if (!query.exec()) {
        db.rollback();
        setSqlError(error, query.lastError());
        return false;
    }
    if (query.next()) {
        removedPeers = static_cast<std::size_t>(query.value("peer_count").toULongLong());
    }
    query.prepare("DELETE FROM groups WHERE group_account = ?");
    query.addBindValue(QString::fromStdString(account));
    if (!query.exec()) {
        db.rollback();
        setSqlError(error, query.lastError());
        return false;
    }
    query.prepare("DELETE FROM administrators WHERE account = ?");
    query.addBindValue(QString::fromStdString(account));
    if (!query.exec()) {
        db.rollback();
        setSqlError(error, query.lastError());
        return false;
    }
    if (!db.commit()) {
        setSqlError(error, db.lastError());
        return false;
    }
    const auto currentGroups = groupCount_.load();
    const auto currentPeers = peerCount_.load();
    groupCount_.store(currentGroups > 0 ? currentGroups - 1 : 0);
    peerCount_.store(currentPeers > removedPeers ? currentPeers - removedPeers : 0);
    return true;
}

bool QSqlGroupDirectory::listAdministrators(const std::string& superAdminAccount,
                                        const std::string& superAdminPassword,
                                        std::vector<AdministratorInfo>* out,
                                        std::string* error) const {
    if (!out) {
        setError(error, "out must not be null");
        return false;
    }
    auto connection = acquireConnection(error);
    if (!connection) {
        return false;
    }
    QSqlDatabase& db = connection->database();
    if (!verifySuperAdminLocked(db, superAdminAccount, superAdminPassword, error)) {
        return false;
    }
    out->clear();
    QSqlQuery query(db);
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

bool QSqlGroupDirectory::createClientAccount(
    const std::string& superAdminAccount,
    const std::string& superAdminPassword,
    const std::string& account,
    const std::string& guid,
    std::uint32_t groupId,
    const std::string& password,
    const std::string& displayName,
    ClientAccountInfo* out,
    std::string* error,
    std::uint32_t programTypeId,
    bool primary,
    std::uint32_t roleId) {
    auto connection = acquireConnection(error);
    if (!connection) {
        return false;
    }
    QSqlDatabase& db = connection->database();
    if (!verifySuperAdminLocked(db, superAdminAccount, superAdminPassword, error)) {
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

    QSqlQuery query(db);
    query.prepare("SELECT program_type_id FROM groups WHERE group_id = ?");
    query.addBindValue(groupId);
    if (!query.exec()) {
        setSqlError(error, query.lastError());
        return false;
    }
    if (!query.next()) {
        setError(error, "group not found");
        return false;
    }
    const std::uint32_t groupProgramTypeId =
        query.value("program_type_id").toUInt();

    // A group belongs to exactly one program type: accounts cannot mix
    // program types inside a group. When the group has a type, an unspecified
    // account type inherits it; any other combination must match exactly.
    if (programTypeId == 0) {
        programTypeId = groupProgramTypeId;
    }
    if (programTypeId != groupProgramTypeId) {
        setError(error,
                 "client account program type does not match group program type");
        return false;
    }

    if (roleId == 0) {
        roleId = kDefaultGroupRoleId;
    }
    query.prepare("SELECT name FROM roles WHERE group_id = ? AND role_id = ?");
    query.addBindValue(groupId);
    query.addBindValue(roleId);
    if (!query.exec()) {
        setSqlError(error, query.lastError());
        return false;
    }
    if (!query.next()) {
        setError(error, "role not found in group");
        return false;
    }
    const std::string roleName = query.value("name").toString().toStdString();

    if (roleName == kManagementRoleName) {
        query.prepare(
            "SELECT a.account FROM client_accounts a "
            "JOIN roles r ON r.group_id = a.group_id AND r.role_id = a.role_id "
            "WHERE a.group_id = ? AND r.name = ? LIMIT 1");
        query.addBindValue(groupId);
        query.addBindValue(QString::fromUtf8(kManagementRoleName));
        if (!query.exec()) {
            setSqlError(error, query.lastError());
            return false;
        }
        if (query.next()) {
            setError(error, "group already has a management client account: " +
                                query.value("account").toString().toStdString());
            return false;
        }
    }

    if (primary) {
        query.prepare(
            "SELECT account FROM client_accounts "
            "WHERE group_id = ? AND group_role = 1 LIMIT 1");
        query.addBindValue(groupId);
        if (!query.exec()) {
            setSqlError(error, query.lastError());
            return false;
        }
        if (query.next()) {
            setError(error, "group already has a primary client account: " +
                                query.value("account").toString().toStdString());
            return false;
        }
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
        "password_salt, password_hash, iterations, enabled, created_us, "
        "program_type_id, group_role, role_id) "
        "VALUES(?, ?, ?, ?, ?, ?, ?, 1, ?, ?, ?, ?)");
    query.addBindValue(QString::fromStdString(account));
    query.addBindValue(QString::fromStdString(guid));
    query.addBindValue(groupId);
    query.addBindValue(QString::fromStdString(name));
    query.addBindValue(toQByteArray(salt));
    query.addBindValue(toQByteArray(hash));
    query.addBindValue(kDefaultPasswordIterations);
    query.addBindValue(static_cast<qulonglong>(nowUs()));
    query.addBindValue(programTypeId);
    query.addBindValue(primary ? 1 : 0);
    query.addBindValue(roleId);
    if (!query.exec()) {
        const QSqlError sqlError = query.lastError();
        if (isUniqueViolation(sqlError)) {
            QSqlQuery conflictQuery(db);
            conflictQuery.prepare("SELECT 1 FROM client_accounts WHERE guid = ?");
            conflictQuery.addBindValue(QString::fromStdString(guid));
            if (conflictQuery.exec() && conflictQuery.next()) {
                setError(error, "client guid already exists");
                return false;
            }
            if (primary) {
                setError(error, "group already has a primary client account");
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
        out->programTypeId = programTypeId;
        out->primary = primary;
        out->roleId = roleId;
        out->roleName = roleName;
    }
    return true;
}

bool QSqlGroupDirectory::listClientAccounts(const std::string& superAdminAccount,
                                        const std::string& superAdminPassword,
                                        std::uint32_t groupId,
                                        std::vector<ClientAccountInfo>* out,
                                        std::string* error) const {
    if (!out) {
        setError(error, "out must not be null");
        return false;
    }
    auto connection = acquireConnection(error);
    if (!connection) {
        return false;
    }
    QSqlDatabase& db = connection->database();
    if (!verifySuperAdminLocked(db, superAdminAccount, superAdminPassword, error)) {
        return false;
    }
    out->clear();
    QSqlQuery query(db);
    query.prepare(
        "SELECT ca.account, ca.guid, ca.group_id, ca.display_name, ca.enabled, "
        "ca.program_type_id, ca.group_role, ca.role_id, r.name AS role_name "
        "FROM client_accounts ca "
        "JOIN roles r ON r.group_id = ca.group_id AND r.role_id = ca.role_id "
        "WHERE ca.group_id = ? ORDER BY ca.account");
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
        info.programTypeId = query.value("program_type_id").toUInt();
        info.primary = query.value("group_role").toInt() == 1;
        info.roleId = query.value("role_id").toUInt();
        info.roleName = query.value("role_name").toString().toStdString();
        out->push_back(std::move(info));
    }
    return true;
}

bool QSqlGroupDirectory::createProgramType(const std::string& superAdminAccount,
                                       const std::string& superAdminPassword,
                                       const std::string& name,
                                       const std::string& attributes,
                                       std::uint32_t requestedId,
                                       ProgramTypeInfo* out,
                                       std::string* error) {
    auto connection = acquireConnection(error);
    if (!connection) {
        return false;
    }
    QSqlDatabase& db = connection->database();
    if (!verifySuperAdminLocked(db, superAdminAccount, superAdminPassword, error)) {
        return false;
    }
    const QString cleanName = QString::fromStdString(name).trimmed();
    if (cleanName.isEmpty()) {
        setError(error, "program type name must not be empty");
        return false;
    }

    QSqlQuery query(db);
    if (!db.transaction()) {
        setSqlError(error, db.lastError());
        return false;
    }
    if (!acquireAllocationLock(&db, "program_types", error)) {
        db.rollback();
        return false;
    }

    std::uint32_t programTypeId = requestedId;
    if (programTypeId == 0) {
        // Program type IDs are four-digit numbers starting at 2001.
        if (!query.exec(
                "SELECT COALESCE(MAX(id), 2000) AS max_id FROM program_types "
                "WHERE id >= 2001 AND id <= 9999")) {
            db.rollback();
            setSqlError(error, query.lastError());
            return false;
        }
        std::uint32_t nextId = 2001;
        if (query.next()) {
            nextId = query.value("max_id").toUInt() + 1;
        }
        if (nextId < 2001 || nextId > 9999) {
            db.rollback();
            setError(error, "program type id range exhausted");
            return false;
        }
        programTypeId = nextId;
    } else {
        if (programTypeId < 1000 || programTypeId > 9999) {
            db.rollback();
            setError(error, "program type id must be a 4-digit number");
            return false;
        }
        query.prepare("SELECT 1 FROM program_types WHERE id = ?");
        query.addBindValue(programTypeId);
        if (!query.exec()) {
            db.rollback();
            setSqlError(error, query.lastError());
            return false;
        }
        if (query.next()) {
            db.rollback();
            setError(error, "program type id already exists");
            return false;
        }
    }

    const std::uint64_t createdUs = nowUs();
    query.prepare(
        "INSERT INTO program_types(id, name, attributes, created_us) "
        "VALUES(?, ?, ?, ?)");
    query.addBindValue(programTypeId);
    query.addBindValue(cleanName);
    query.addBindValue(QString::fromStdString(attributes));
    query.addBindValue(static_cast<qulonglong>(createdUs));
    if (!query.exec()) {
        const QSqlError sqlError = query.lastError();
        db.rollback();
        if (isUniqueViolation(sqlError)) {
            setError(error, "program type id already exists");
            return false;
        }
        setSqlError(error, sqlError);
        return false;
    }
    if (!db.commit()) {
        setSqlError(error, db.lastError());
        return false;
    }

    if (out) {
        out->id = programTypeId;
        out->name = cleanName.toStdString();
        out->attributes = attributes;
        out->createdUs = createdUs;
    }
    return true;
}

bool QSqlGroupDirectory::listProgramTypes(const std::string& superAdminAccount,
                                      const std::string& superAdminPassword,
                                      std::vector<ProgramTypeInfo>* out,
                                      std::string* error) const {
    if (!out) {
        setError(error, "out must not be null");
        return false;
    }
    auto connection = acquireConnection(error);
    if (!connection) {
        return false;
    }
    QSqlDatabase& db = connection->database();
    if (!verifySuperAdminLocked(db, superAdminAccount, superAdminPassword, error)) {
        return false;
    }
    out->clear();
    QSqlQuery query(db);
    if (!query.exec(
            "SELECT id, name, attributes, created_us "
            "FROM program_types ORDER BY id")) {
        setSqlError(error, query.lastError());
        return false;
    }
    while (query.next()) {
        ProgramTypeInfo info;
        info.id = query.value("id").toUInt();
        info.name = query.value("name").toString().toStdString();
        info.attributes = query.value("attributes").toString().toStdString();
        info.createdUs = query.value("created_us").toULongLong();
        out->push_back(std::move(info));
    }
    return true;
}

bool QSqlGroupDirectory::deleteProgramType(const std::string& superAdminAccount,
                                       const std::string& superAdminPassword,
                                       std::uint32_t id,
                                       std::string* error) {
    auto connection = acquireConnection(error);
    if (!connection) {
        return false;
    }
    QSqlDatabase& db = connection->database();
    if (!verifySuperAdminLocked(db, superAdminAccount, superAdminPassword, error)) {
        return false;
    }
    if (id == 0) {
        setError(error, "program type id must not be zero");
        return false;
    }

    QSqlQuery query(db);
    query.prepare("SELECT 1 FROM program_types WHERE id = ?");
    query.addBindValue(id);
    if (!query.exec()) {
        setSqlError(error, query.lastError());
        return false;
    }
    if (!query.next()) {
        setError(error, "program type not found");
        return false;
    }

    query.prepare(
        "SELECT COUNT(*) FROM groups WHERE program_type_id = ?");
    query.addBindValue(id);
    if (!query.exec()) {
        setSqlError(error, query.lastError());
        return false;
    }
    if (query.next() && query.value(0).toInt() > 0) {
        setError(error, "program type is in use by groups");
        return false;
    }

    query.prepare(
        "SELECT COUNT(*) FROM client_accounts WHERE program_type_id = ?");
    query.addBindValue(id);
    if (!query.exec()) {
        setSqlError(error, query.lastError());
        return false;
    }
    if (query.next() && query.value(0).toInt() > 0) {
        setError(error, "program type is in use by client accounts");
        return false;
    }

    query.prepare("DELETE FROM program_types WHERE id = ?");
    query.addBindValue(id);
    if (!query.exec()) {
        setSqlError(error, query.lastError());
        return false;
    }
    if (query.numRowsAffected() == 0) {
        setError(error, "program type not found");
        return false;
    }
    return true;
}

bool QSqlGroupDirectory::createRole(
    const std::string& superAdminAccount,
    const std::string& superAdminPassword,
    std::uint32_t groupId,
    std::uint32_t roleId,
    const std::string& name,
    GroupRoleInfo* out,
    std::string* error) {
    auto connection = acquireConnection(error);
    if (!connection) {
        return false;
    }
    QSqlDatabase& db = connection->database();
    if (!verifySuperAdminLocked(db, superAdminAccount, superAdminPassword, error)) {
        return false;
    }
    if (groupId == 0 || roleId == 0 || name.empty()) {
        setError(error, "group id, role id and role name are required");
        return false;
    }

    QSqlQuery query(db);
    query.prepare("SELECT 1 FROM groups WHERE group_id = ?");
    query.addBindValue(groupId);
    if (!query.exec() || !query.next()) {
        setError(error, "group not found");
        return false;
    }
    query.prepare(
        "SELECT 1 FROM roles WHERE group_id = ? AND (role_id = ? OR name = ?)");
    query.addBindValue(groupId);
    query.addBindValue(roleId);
    query.addBindValue(QString::fromStdString(name));
    if (!query.exec()) {
        setSqlError(error, query.lastError());
        return false;
    }
    if (query.next()) {
        setError(error, "role id or role name already exists in group");
        return false;
    }

    const auto now = static_cast<qulonglong>(nowUs());
    query.prepare(
        "INSERT INTO roles(group_id, role_id, name, created_us) "
        "VALUES(?, ?, ?, ?)");
    query.addBindValue(groupId);
    query.addBindValue(roleId);
    query.addBindValue(QString::fromStdString(name));
    query.addBindValue(now);
    if (!query.exec()) {
        setSqlError(error, query.lastError());
        return false;
    }
    if (out) {
        out->groupId = groupId;
        out->roleId = roleId;
        out->name = name;
        out->createdUs = static_cast<std::uint64_t>(now);
    }
    return true;
}

bool QSqlGroupDirectory::listRoles(const std::string& superAdminAccount,
                                   const std::string& superAdminPassword,
                                   std::uint32_t groupId,
                                   std::vector<GroupRoleInfo>* out,
                                   std::string* error) const {
    if (!out) {
        setError(error, "out must not be null");
        return false;
    }
    auto connection = acquireConnection(error);
    if (!connection) {
        return false;
    }
    QSqlDatabase& db = connection->database();
    if (!verifySuperAdminLocked(db, superAdminAccount, superAdminPassword, error)) {
        return false;
    }
    out->clear();
    QSqlQuery query(db);
    query.prepare(
        "SELECT group_id, role_id, name, created_us FROM roles "
        "WHERE group_id = ? ORDER BY role_id");
    query.addBindValue(groupId);
    if (!query.exec()) {
        setSqlError(error, query.lastError());
        return false;
    }
    while (query.next()) {
        GroupRoleInfo info;
        info.groupId = query.value("group_id").toUInt();
        info.roleId = query.value("role_id").toUInt();
        info.name = query.value("name").toString().toStdString();
        info.createdUs =
            static_cast<std::uint64_t>(query.value("created_us").toULongLong());
        out->push_back(std::move(info));
    }
    return true;
}

bool QSqlGroupDirectory::deleteRole(const std::string& superAdminAccount,
                                    const std::string& superAdminPassword,
                                    std::uint32_t groupId,
                                    std::uint32_t roleId,
                                    std::string* error) {
    auto connection = acquireConnection(error);
    if (!connection) {
        return false;
    }
    QSqlDatabase& db = connection->database();
    if (!verifySuperAdminLocked(db, superAdminAccount, superAdminPassword, error)) {
        return false;
    }
    if (roleId == kDefaultGroupRoleId) {
        setError(error, "default role cannot be deleted");
        return false;
    }

    QSqlQuery query(db);
    query.prepare("SELECT 1 FROM roles WHERE group_id = ? AND role_id = ?");
    query.addBindValue(groupId);
    query.addBindValue(roleId);
    if (!query.exec() || !query.next()) {
        setError(error, "role not found");
        return false;
    }
    query.prepare(
        "SELECT COUNT(*) FROM client_accounts WHERE group_id = ? AND role_id = ?");
    query.addBindValue(groupId);
    query.addBindValue(roleId);
    if (!query.exec()) {
        setSqlError(error, query.lastError());
        return false;
    }
    if (query.next() && query.value(0).toInt() > 0) {
        setError(error, "role is in use by client accounts");
        return false;
    }

    query.prepare("DELETE FROM roles WHERE group_id = ? AND role_id = ?");
    query.addBindValue(groupId);
    query.addBindValue(roleId);
    if (!query.exec()) {
        setSqlError(error, query.lastError());
        return false;
    }
    return true;
}

bool QSqlGroupDirectory::setGroupServerBinding(
    const std::string& superAdminAccount,
    const std::string& superAdminPassword,
    std::uint32_t groupId,
    const std::string& account,
    const std::string& guid,
    GroupServerBindingInfo* out,
    std::string* error) {
    auto connection = acquireConnection(error);
    if (!connection) {
        return false;
    }
    QSqlDatabase& db = connection->database();
    if (!verifySuperAdminLocked(db, superAdminAccount, superAdminPassword, error)) {
        return false;
    }
    if (groupId == 0 || account.empty() || guid.empty()) {
        setError(error, "group id, account and guid are required");
        return false;
    }

    QSqlQuery query(db);
    query.prepare(
        "SELECT r.name AS role_name FROM client_accounts ca "
        "JOIN roles r ON r.group_id = ca.group_id AND r.role_id = ca.role_id "
        "WHERE ca.group_id = ? AND ca.account = ? AND ca.guid = ?");
    query.addBindValue(groupId);
    query.addBindValue(QString::fromStdString(account));
    query.addBindValue(QString::fromStdString(guid));
    if (!query.exec()) {
        setSqlError(error, query.lastError());
        return false;
    }
    if (!query.next()) {
        setError(error, "client account not found in group");
        return false;
    }
    if (query.value("role_name").toString().toStdString() != kManagementRoleName) {
        setError(error, "group server binding requires the management role");
        return false;
    }

    const auto now = static_cast<qulonglong>(nowUs());
    query.prepare(
        "INSERT INTO group_servers(group_id, account, guid, enabled, created_us) "
        "VALUES(?, ?, ?, 1, ?) "
        "ON CONFLICT(group_id) DO UPDATE SET "
        "account=excluded.account, guid=excluded.guid, enabled=1, "
        "created_us=excluded.created_us");
    query.addBindValue(groupId);
    query.addBindValue(QString::fromStdString(account));
    query.addBindValue(QString::fromStdString(guid));
    query.addBindValue(now);
    if (!query.exec()) {
        setSqlError(error, query.lastError());
        return false;
    }
    if (out) {
        out->groupId = groupId;
        out->account = account;
        out->guid = guid;
        out->enabled = true;
        out->createdUs = static_cast<std::uint64_t>(now);
    }
    return true;
}

bool QSqlGroupDirectory::listGroupServerBindings(
    std::uint32_t groupId,
    std::vector<GroupServerBindingInfo>* out,
    std::string* error) const {
    auto connection = acquireConnection(error);
    if (!connection) {
        return false;
    }
    QSqlDatabase& db = connection->database();
    QSqlQuery query(db);
    query.prepare(
        "SELECT group_id, account, guid, enabled, created_us "
        "FROM group_servers WHERE group_id = ? ORDER BY account");
    query.addBindValue(groupId);
    if (!query.exec()) {
        setSqlError(error, query.lastError());
        return false;
    }
    if (out) {
        out->clear();
        while (query.next()) {
            GroupServerBindingInfo info;
            info.groupId = query.value("group_id").toUInt();
            info.account = query.value("account").toString().toStdString();
            info.guid = query.value("guid").toString().toStdString();
            info.enabled = query.value("enabled").toInt() != 0;
            info.createdUs =
                static_cast<std::uint64_t>(query.value("created_us").toULongLong());
            out->push_back(std::move(info));
        }
    }
    return true;
}

bool QSqlGroupDirectory::clearGroupServerBinding(
    const std::string& superAdminAccount,
    const std::string& superAdminPassword,
    std::uint32_t groupId,
    std::string* error) {
    auto connection = acquireConnection(error);
    if (!connection) {
        return false;
    }
    QSqlDatabase& db = connection->database();
    if (!verifySuperAdminLocked(db, superAdminAccount, superAdminPassword, error)) {
        return false;
    }
    QSqlQuery query(db);
    query.prepare("DELETE FROM group_servers WHERE group_id = ?");
    query.addBindValue(groupId);
    if (!query.exec()) {
        setSqlError(error, query.lastError());
        return false;
    }
    return true;
}

bool QSqlGroupDirectory::isGroupServerBinding(
    std::uint32_t groupId,
    const std::string& account,
    const std::string& guid,
    std::string* error) const {
    auto connection = acquireConnection(error);
    if (!connection) {
        return false;
    }
    QSqlDatabase& db = connection->database();
    QSqlQuery query(db);
    query.prepare(
        "SELECT 1 FROM group_servers "
        "WHERE group_id = ? AND account = ? AND guid = ? AND enabled = 1");
    query.addBindValue(groupId);
    query.addBindValue(QString::fromStdString(account));
    query.addBindValue(QString::fromStdString(guid));
    if (!query.exec()) {
        setSqlError(error, query.lastError());
        return false;
    }
    return query.next();
}

bool QSqlGroupDirectory::deleteClientAccount(
    const std::string& superAdminAccount,
    const std::string& superAdminPassword,
    std::uint32_t groupId,
    const std::string& account,
    std::string* error) {
    auto connection = acquireConnection(error);
    if (!connection) {
        return false;
    }
    QSqlDatabase& db = connection->database();
    if (!verifySuperAdminLocked(db, superAdminAccount, superAdminPassword, error)) {
        return false;
    }
    if (account.empty()) {
        setError(error, "client account must not be empty");
        return false;
    }

    QSqlQuery query(db);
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

bool QSqlGroupDirectory::changeSuperAdminPassword(const std::string& account,
                                              const std::string& currentPassword,
                                              const std::string& newPassword,
                                              std::string* error) {
    auto connection = acquireConnection(error);
    if (!connection) {
        return false;
    }
    QSqlDatabase& db = connection->database();
    if (!verifySuperAdminLocked(db, account, currentPassword, error)) {
        return false;
    }
    if (newPassword.empty()) {
        setError(error, "new password must not be empty");
        return false;
    }
    const Bytes salt = randomSalt();
    const Bytes hash = derivePassword(newPassword, salt, kDefaultPasswordIterations);
    QSqlQuery query(db);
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

bool QSqlGroupDirectory::authenticate(const std::string& account,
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

    auto connection = acquireConnection(error);
    if (!connection) {
        return false;
    }
    QSqlDatabase& db = connection->database();
    QSqlQuery query(db);

    // A guid is globally unique and identifies both the client account and
    // the group it belongs to. Group account login is no longer supported.
    query.prepare(
        "SELECT ca.group_id, ca.account, ca.password_salt, ca.password_hash, "
        "ca.iterations, ca.display_name, ca.enabled, ca.program_type_id, "
        "ca.group_role, ca.role_id, r.name AS role_name, "
        "g.program_type_id AS group_program_type_id "
        "FROM client_accounts ca "
        "JOIN groups g ON g.group_id = ca.group_id "
        "JOIN roles r ON r.group_id = ca.group_id AND r.role_id = ca.role_id "
        "WHERE ca.guid = ?");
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

    const std::uint32_t groupProgramTypeId =
        query.value("group_program_type_id").toUInt();
    const std::uint32_t accountProgramTypeId =
        query.value("program_type_id").toUInt();
    if (accountProgramTypeId != groupProgramTypeId) {
        authFailures_.fetch_add(1);
        setError(error,
                 "client program type does not match group program type");
        return false;
    }

    const std::uint32_t resolvedGroupId = query.value("group_id").toUInt();
    const std::uint32_t resolvedRoleId = query.value("role_id").toUInt();
    const std::string resolvedRoleName =
        query.value("role_name").toString().toStdString();
    const bool isPrimary = query.value("group_role").toInt() == 1;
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
        "online, last_seen_us, is_primary, role_id, role_name) "
        "VALUES(?, ?, ?, ?, ?, ?, ?, ?, 1, ?, ?, ?, ?) "
        "ON CONFLICT(guid) DO UPDATE SET "
        "name=excluded.name, alias=excluded.alias, "
        "group_id=excluded.group_id, "
        "transport=excluded.transport, "
        "transport_address=excluded.transport_address, "
        "udp_client_id=excluded.udp_client_id, "
        "tcp_connection_id=excluded.tcp_connection_id, "
        "online=1, last_seen_us=excluded.last_seen_us, "
        "is_primary=excluded.is_primary, role_id=excluded.role_id, "
        "role_name=excluded.role_name");
    query.addBindValue(QString::fromStdString(guid));
    query.addBindValue(QString::fromStdString(peerName));
    query.addBindValue(QString::fromStdString(alias));
    query.addBindValue(resolvedGroupId);
    query.addBindValue(transport);
    query.addBindValue(QString::fromStdString(transportAddress(route)));
    query.addBindValue(route.udpClientId);
    query.addBindValue(static_cast<qulonglong>(route.tcpConnectionId));
    query.addBindValue(now);
    query.addBindValue(isPrimary ? 1 : 0);
    query.addBindValue(resolvedRoleId);
    query.addBindValue(QString::fromStdString(resolvedRoleName));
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
        out->primary = isPrimary;
        out->roleId = resolvedRoleId;
        out->roleName = resolvedRoleName;
    }
    return true;
}

bool QSqlGroupDirectory::verifyClientCredentials(const std::string& account,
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

    auto connection = acquireConnection(error);
    if (!connection) {
        return false;
    }
    QSqlDatabase& db = connection->database();
    QSqlQuery query(db);
    query.prepare(
        "SELECT ca.group_id, ca.account, ca.password_salt, ca.password_hash, "
        "ca.iterations, ca.display_name, ca.enabled, ca.program_type_id, "
        "g.program_type_id AS group_program_type_id "
        "FROM client_accounts ca "
        "JOIN groups g ON g.group_id = ca.group_id "
        "WHERE ca.guid = ?");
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

    const std::uint32_t groupProgramTypeId =
        query.value("group_program_type_id").toUInt();
    const std::uint32_t accountProgramTypeId =
        query.value("program_type_id").toUInt();
    if (accountProgramTypeId != groupProgramTypeId) {
        authFailures_.fetch_add(1);
        setError(error,
                 "client program type does not match group program type");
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

bool QSqlGroupDirectory::findPeerByGuid(const std::string& guid,
                                    GroupPeerInfo* out,
                                    std::string* error) const {
    if (guid.empty()) {
        setError(error, "guid must not be empty");
        return false;
    }
    auto connection = acquireConnection(error);
    if (!connection) {
        return false;
    }
    return findPeerByGuidInDb(connection->database(), guid, out, error);
}

bool QSqlGroupDirectory::listPeers(std::uint32_t groupId,
                               const std::string& excludeGuid,
                               std::vector<GroupPeerInfo>* out,
                               std::string* error) const {
    if (!out) {
        setError(error, "out must not be null");
        return false;
    }
    out->clear();

    auto connection = acquireConnection(error);
    if (!connection) {
        return false;
    }
    QSqlDatabase& db = connection->database();
    QSqlQuery query(db);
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

bool QSqlGroupDirectory::resolveTarget(std::uint32_t requesterGroupId,
                                   const std::string& targetGuid,
                                   GroupPeerInfo* out,
                                   std::string* error) const {
    if (targetGuid.empty()) {
        setError(error, "guid must not be empty");
        return false;
    }
    auto connection = acquireConnection(error);
    if (!connection) {
        return false;
    }
    GroupPeerInfo peer;
    if (!findPeerByGuidInDb(connection->database(), targetGuid, &peer, error)) {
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

bool QSqlGroupDirectory::unregister(const std::string& guid, std::string* error) {
    if (guid.empty()) {
        setError(error, "guid must not be empty");
        return false;
    }
    auto connection = acquireConnection(error);
    if (!connection) {
        return false;
    }
    QSqlDatabase& db = connection->database();
    QSqlQuery query(db);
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

std::vector<GroupInfo> QSqlGroupDirectory::groups() const {
    std::vector<GroupInfo> result;
    std::string error;
    auto connection = acquireConnection(&error);
    if (!connection) {
        return result;
    }
    QSqlDatabase& db = connection->database();
    QSqlQuery query(db);
    if (!query.exec(
            "SELECT group_account, group_id, display_name, program_type_id "
            "FROM groups ORDER BY group_id")) {
        return result;
    }
    while (query.next()) {
        GroupInfo info;
        info.account = query.value("group_account").toString().toStdString();
        info.groupId = query.value("group_id").toUInt();
        info.displayName = query.value("display_name").toString().toStdString();
        info.programTypeId = query.value("program_type_id").toUInt();
        result.push_back(std::move(info));
    }
    return result;
}

} // namespace sc
