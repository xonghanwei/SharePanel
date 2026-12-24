#pragma once

#include <QJsonObject>
#include <QMap>
#include <QString>

namespace syncplayer::manager {

// 客户端注册表：保存设备心跳、被监视进程状态与待下发命令。
class ClientRegistry {
public:
    explicit ClientRegistry(QString storagePath);

    struct App {
        QString appId;
        QString guid;
        QString name;
        QString exePath;
        QString version;
        QString sha256;
        bool running = false;
        qint64 pid = 0;
        QString mac;
    };

    struct Command {
        QString id;
        QString type;
        QJsonObject payload;
        int attempts = 0;
        qint64 createdAtMs = 0;
        qint64 sentAtMs = 0;
        bool done = false;
        bool ok = false;
        QString detail;
    };

    struct Client {
        QString deviceId;
        QString hostname;
        QString agentVersion;
        QString platform;
        QMap<QString, App> apps;  // key = appId
        qint64 lastSeenMs = 0;
        QMap<QString, Command> commands;
        QMap<QString, QJsonObject> results;
    };

    QJsonObject handleHeartbeat(const QJsonObject& body, QString* error);
    bool handleResult(const QJsonObject& body, QString* error);
    QString enqueue(const QString& deviceId, const QString& type, const QJsonObject& payload,
                    QString* error);
    QJsonObject snapshot() const;
    bool known(const QString& deviceId) const { return clients_.contains(deviceId); }

    void save() const;
    void load();

private:
    QJsonObject commandJson(const Command& command) const;

    QString storagePath_;
    QMap<QString, Client> clients_;
};

} // namespace syncplayer::manager
