#pragma once

#include <QJsonObject>
#include <QString>
#include <QVector>

#include <cstdint>
#include <string>

namespace spgs {

inline constexpr std::uint32_t kDefaultMaxGroups = 32;

struct ExchangeChannelConfig {
    QString exchangeId;
    bool enabled = true;
    QVector<std::string> allowedTypes;
    std::size_t maxPayloadBytes = 262144;
    std::string defaultSelector = "primary";
    std::uint32_t rateLimitPerMin = 60;
};

struct ExchangeConfig {
    QVector<ExchangeChannelConfig> channels;
    bool disabled = false;
    std::size_t maxPayloadBytes = 262144;
    std::string selector = "primary";
    std::uint32_t rateLimitPerMin = 60;
};

struct DatabaseConfig {
    QString driver = QStringLiteral("sqlite");
    QString sqlitePath;
    QString pgHost = QStringLiteral("127.0.0.1");
    quint16 pgPort = 5432;
    QString pgDatabase = QStringLiteral("sharepanel");
    QString pgUser = QStringLiteral("postgres");
    QString pgPassword;
    QString pgSslMode = QStringLiteral("prefer");
    std::uint32_t pgPoolSize = 8;
    std::uint32_t pgConnectTimeoutMs = 5000;
};

struct UplinkConfig {
    QString host;
    quint16 port = 0;
    QString account;
    QString guid;
    QString name;
    QString password;
    QString clientHost = QStringLiteral("127.0.0.1");
    bool enabled = true;
    bool managementPromotion = true;
    std::uint32_t responseTimeoutMs = 5000;
};

struct GroupConfig {
    std::uint32_t groupId = 0;
    QString name;
    quint16 clientPort = 0;
    QString dispatchToken;
    std::size_t maxClients = 35;
    DatabaseConfig database;
    UplinkConfig uplink;
    ExchangeConfig exchange;
    bool uplinkEnabled() const { return uplink.enabled; }
    bool managementPromotion() const { return uplink.managementPromotion; }
};

struct WebConfig {
    bool enabled = true;
    QString host = QStringLiteral("0.0.0.0");
    quint16 port = 19612;
    quint16 wsPort = 19613;
    bool privateOnly = true;
};

struct UiConfig {
    // The UI can be enabled with `--ui` or `"ui": {"enabled": true}`.
    bool enabled = false;
    QString host = QStringLiteral("127.0.0.1");
    quint16 port = 19612;
    int width = 1200;
    int height = 760;
};

struct WatchdogConfig {
    std::uint32_t timeoutMs = 30000;
    std::uint32_t heartbeatMs = 1000;
    QString dumpPath;
};

struct GroupServerConfig {
    QString instanceName = QStringLiteral("SharePanelGroupServer");
    std::uint32_t maxGroups = kDefaultMaxGroups;
    QVector<GroupConfig> groups;
    WebConfig web;
    UiConfig ui;
    WatchdogConfig watchdog;
    ExchangeConfig defaultExchange;
    DatabaseConfig defaultDatabase;
    UplinkConfig defaultUplink;
    quint16 defaultClientPort = 0;
    QString defaultDispatchToken;
    std::size_t defaultMaxClients = 35;
    QString sourcePath;

    bool ok() const { return error.isEmpty(); }
    QString error;
};

class GroupServerConfigParser final {
public:
    static GroupServerConfig loadFile(const QString& path);
    static GroupServerConfig fromCli(const QJsonObject& root,
                                     const QString& sourcePath = {});
    static QString stringValue(const QJsonObject& object,
                               const QStringList& keys,
                               const QString& fallback = {});
    static bool boolValue(const QJsonObject& object,
                          const QStringList& keys,
                          bool fallback);
    static quint16 portValue(const QJsonObject& object,
                             const QStringList& keys,
                             quint16 fallback,
                             bool* ok = nullptr);
    static std::uint32_t uintValue(const QJsonObject& object,
                                   const QStringList& keys,
                                   std::uint32_t fallback,
                                   bool* ok = nullptr);

private:
    static void applyDefaults(GroupServerConfig* result,
                              const QJsonObject& root);
    static void applyGroup(GroupConfig* group,
                           const QJsonObject& object,
                           const GroupServerConfig& defaults);
    static bool validate(GroupServerConfig* result);
};

} // namespace spgs
