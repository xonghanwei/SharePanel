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
//   - supervisor process state and start/stop controls
//
// Server Web links are maintained by the supervisor Web console (webUrl per
// process), so the access-server console does not duplicate them.
class AccessConsoleMonitor final : public QObject {
public:
    struct Options {
        QString logDir;
        QString supervisorBin;
        QString supervisorConfig;
    };

    AccessConsoleMonitor(sc::sdk::GroupAdminHandle admin,
                         Options options,
                         QObject* parent = nullptr);

    void start();

    QJsonObject clientsJson() const;
    QJsonObject eventsJson(int limit, const QString& kind) const;

private:
    QString eventsPath() const;
    void poll();
    void pollPeers();
    void pollSupervisor();
    void pollAccessLog();
    void loadEvents();
    void appendEvent(const QString& kind, const QString& actor,
                     const QString& name, const QString& detail,
                     const QString& source);
    void persistEvent(const QJsonObject& event);
    void rotateEventsFile();

    sc::sdk::GroupAdminHandle admin_;
    Options options_;
    QTimer pollTimer_;

    QJsonArray onlineClients_;
    QHash<QString, QJsonObject> lastOnlinePeers_;
    QHash<QString, QString> lastServerStates_;
    std::deque<QJsonObject> events_;
    qint64 accessLogOffset_ = 0;
    bool initialized_ = false;
};
