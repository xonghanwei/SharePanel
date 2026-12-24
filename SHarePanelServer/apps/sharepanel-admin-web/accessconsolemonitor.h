#pragma once

#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QObject>
#include <QString>
#include <QTimer>
#include <QVector>

#include <deque>

#include "SharePanel/SDK/SharePanelServerSdk.h"

// Aggregates live access-server state for the unified Web/UI console:
//   - currently connected clients (from the group directory / peers table)
//   - client and server online/offline event history (persisted as JSONL)
//   - Web / UI entry links for every server on the host
class AccessConsoleMonitor final : public QObject {
public:
    struct Options {
        QString logDir;
        QString linksPath;
        QString supervisorBin;
        QString supervisorConfig;
        QString linkHost;
    };

    AccessConsoleMonitor(sc::sdk::GroupAdminHandle admin,
                         Options options,
                         QObject* parent = nullptr);

    void start();

    QJsonObject clientsJson() const;
    QJsonObject eventsJson(int limit, const QString& kind) const;
    QJsonObject linksJson(const QString& requestHost, const QString& superAccount,
                          const QString& superPassword) const;

private:
    struct LinkEntry {
        QString name;
        QString identity;
        QString category;
        int webPort = 0;
        int uiPort = 0;
        QString uiKind = QStringLiteral("web");  // web | desktop
        QString uiCommand;
        QString description;
        QString supervisorName;
    };

    QString eventsPath() const;
    void poll();
    void pollPeers();
    void pollSupervisor();
    void pollAccessLog();
    void probeLinks();
    void loadEvents();
    void appendEvent(const QString& kind, const QString& actor,
                     const QString& name, const QString& detail,
                     const QString& source);
    void persistEvent(const QJsonObject& event);
    void rotateEventsFile();
    QJsonArray buildLinks(const QString& host, const QString& superAccount,
                          const QString& superPassword) const;
    void loadLinksConfig();

    sc::sdk::GroupAdminHandle admin_;
    Options options_;
    QTimer pollTimer_;
    QTimer probeTimer_;

    QJsonArray onlineClients_;
    QHash<QString, QJsonObject> lastOnlinePeers_;
    QHash<QString, QString> lastServerStates_;
    QHash<QString, bool> linkHealth_;
    QVector<LinkEntry> linkEntries_;
    std::deque<QJsonObject> events_;
    qint64 accessLogOffset_ = 0;
    bool initialized_ = false;
};
