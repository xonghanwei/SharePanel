#include "ClientRegistry.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QSaveFile>
#include <QUuid>

namespace syncplayer::manager {

namespace {

constexpr qint64 kOfflineAfterMs = 30'000;
constexpr int kMaxCommandsPerHeartbeat = 8;
constexpr int kMaxCommandAttempts = 5;
constexpr int kMaxResults = 20;

qint64 nowMs()
{
    return QDateTime::currentMSecsSinceEpoch();
}

QString appKey(const QString& appId)
{
    return appId;
}

QJsonObject appToJson(const QString& key, const ClientRegistry::App& app)
{
    QJsonObject object;
    object.insert(QStringLiteral("key"), key);
    object.insert(QStringLiteral("id"), app.appId);
    object.insert(QStringLiteral("guid"), app.guid);
    object.insert(QStringLiteral("name"), app.name);
    object.insert(QStringLiteral("exePath"), app.exePath);
    object.insert(QStringLiteral("version"), app.version);
    object.insert(QStringLiteral("sha256"), app.sha256);
    object.insert(QStringLiteral("running"), app.running);
    object.insert(QStringLiteral("pid"), static_cast<double>(app.pid));
    object.insert(QStringLiteral("mac"), app.mac);
    return object;
}

ClientRegistry::App appFromJson(const QJsonObject& object)
{
    ClientRegistry::App app;
    app.appId = object.value(QStringLiteral("id")).toString();
    app.guid = object.value(QStringLiteral("guid")).toString();
    app.name = object.value(QStringLiteral("name")).toString();
    app.exePath = object.value(QStringLiteral("exePath")).toString();
    app.version = object.value(QStringLiteral("version")).toString();
    app.sha256 = object.value(QStringLiteral("sha256")).toString();
    app.running = object.value(QStringLiteral("running")).toBool();
    app.pid = static_cast<qint64>(object.value(QStringLiteral("pid")).toDouble());
    app.mac = object.value(QStringLiteral("mac")).toString();
    return app;
}

} // namespace

ClientRegistry::ClientRegistry(QString storagePath)
    : storagePath_(std::move(storagePath))
{
    load();
}

QJsonObject ClientRegistry::commandJson(const Command& command) const
{
    QJsonObject object;
    object.insert(QStringLiteral("id"), command.id);
    object.insert(QStringLiteral("type"), command.type);
    object.insert(QStringLiteral("payload"), command.payload);
    object.insert(QStringLiteral("attempts"), command.attempts);
    return object;
}

QJsonObject ClientRegistry::handleHeartbeat(const QJsonObject& body, QString* error)
{
    const QString deviceId = body.value(QStringLiteral("deviceId")).toString().trimmed();
    if (deviceId.isEmpty()) {
        if (error != nullptr) {
            *error = QStringLiteral("missing deviceId");
        }
        return {};
    }
    Client& client = clients_[deviceId];
    const bool firstSeen = client.lastSeenMs == 0;
    client.deviceId = deviceId;
    client.hostname = body.value(QStringLiteral("hostname")).toString();
    client.agentVersion = body.value(QStringLiteral("agentVersion")).toString();
    client.platform = body.value(QStringLiteral("platform")).toString();
    client.lastSeenMs = nowMs();

    QMap<QString, App> apps;
    for (const QJsonValue& value : body.value(QStringLiteral("apps")).toArray()) {
        App app = appFromJson(value.toObject());
        if (app.appId.isEmpty()) {
            continue;
        }
        apps.insert(appKey(app.appId), app);
    }
    client.apps = std::move(apps);

    QJsonArray commands;
    for (auto it = client.commands.begin(); it != client.commands.end(); ++it) {
        Command& command = it.value();
        if (command.done || command.attempts >= kMaxCommandAttempts) {
            continue;
        }
        if (command.sentAtMs != 0 && nowMs() - command.sentAtMs < 10'000) {
            continue;
        }
        command.attempts += 1;
        command.sentAtMs = nowMs();
        commands.append(commandJson(command));
        if (commands.size() >= kMaxCommandsPerHeartbeat) {
            break;
        }
    }
    if (firstSeen) {
        save();
    }

    QJsonObject response;
    response.insert(QStringLiteral("ok"), true);
    response.insert(QStringLiteral("commands"), commands);
    return response;
}

bool ClientRegistry::handleResult(const QJsonObject& body, QString* error)
{
    const QString deviceId = body.value(QStringLiteral("deviceId")).toString().trimmed();
    const QString commandId = body.value(QStringLiteral("commandId")).toString().trimmed();
    if (deviceId.isEmpty() || commandId.isEmpty()) {
        if (error != nullptr) {
            *error = QStringLiteral("missing deviceId or commandId");
        }
        return false;
    }
    auto clientIt = clients_.find(deviceId);
    if (clientIt == clients_.end()) {
        if (error != nullptr) {
            *error = QStringLiteral("unknown device");
        }
        return false;
    }
    auto commandIt = clientIt->commands.find(commandId);
    if (commandIt == clientIt->commands.end()) {
        if (error != nullptr) {
            *error = QStringLiteral("unknown command");
        }
        return false;
    }
    Command& command = commandIt.value();
    command.done = true;
    command.ok = body.value(QStringLiteral("ok")).toBool();
    command.detail = body.value(QStringLiteral("detail")).toString();

    QJsonObject result;
    result.insert(QStringLiteral("commandId"), commandId);
    result.insert(QStringLiteral("type"), command.type);
    result.insert(QStringLiteral("ok"), command.ok);
    result.insert(QStringLiteral("detail"), command.detail);
    result.insert(QStringLiteral("finishedAt"), static_cast<double>(nowMs()));
    clientIt->results.insert(commandId, result);
    while (clientIt->results.size() > kMaxResults) {
        clientIt->results.erase(clientIt->results.begin());
    }
    save();
    return true;
}

QString ClientRegistry::enqueue(const QString& deviceId, const QString& type,
                                const QJsonObject& payload, QString* error)
{
    if (!clients_.contains(deviceId)) {
        if (error != nullptr) {
            *error = QStringLiteral("unknown device");
        }
        return {};
    }
    Command command;
    command.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
    command.type = type;
    command.payload = payload;
    command.createdAtMs = nowMs();
    clients_[deviceId].commands.insert(command.id, command);
    auto& commands = clients_[deviceId].commands;
    while (commands.size() > 200) {
        commands.erase(commands.begin());
    }
    save();
    return command.id;
}

QJsonObject ClientRegistry::snapshot() const
{
    QJsonArray clientArray;
    const qint64 now = nowMs();
    for (auto it = clients_.constBegin(); it != clients_.constEnd(); ++it) {
        const Client& client = it.value();
        QJsonObject object;
        object.insert(QStringLiteral("deviceId"), client.deviceId);
        object.insert(QStringLiteral("hostname"), client.hostname);
        object.insert(QStringLiteral("agentVersion"), client.agentVersion);
        object.insert(QStringLiteral("platform"), client.platform);
        object.insert(QStringLiteral("lastSeenMs"), static_cast<double>(client.lastSeenMs));
        object.insert(QStringLiteral("online"), now - client.lastSeenMs <= kOfflineAfterMs);
        QJsonArray appArray;
        for (auto appIt = client.apps.constBegin(); appIt != client.apps.constEnd(); ++appIt) {
            appArray.append(appToJson(appIt.key(), appIt.value()));
        }
        object.insert(QStringLiteral("apps"), appArray);

        QJsonArray commandArray;
        for (auto commandIt = client.commands.constBegin();
             commandIt != client.commands.constEnd(); ++commandIt) {
            const Command& command = commandIt.value();
            QJsonObject commandObject = commandJson(command);
            commandObject.insert(QStringLiteral("done"), command.done);
            commandObject.insert(QStringLiteral("ok"), command.ok);
            commandObject.insert(QStringLiteral("detail"), command.detail);
            commandArray.append(commandObject);
        }
        object.insert(QStringLiteral("commands"), commandArray);

        QJsonArray resultArray;
        for (auto resultIt = client.results.constBegin(); resultIt != client.results.constEnd();
             ++resultIt) {
            resultArray.append(resultIt.value());
        }
        object.insert(QStringLiteral("results"), resultArray);
        clientArray.append(object);
    }
    QJsonObject root;
    root.insert(QStringLiteral("clients"), clientArray);
    root.insert(QStringLiteral("updatedAt"), static_cast<double>(now));
    return root;
}

void ClientRegistry::save() const
{
    if (storagePath_.isEmpty()) {
        return;
    }
    const QFileInfo info(storagePath_);
    QDir().mkpath(info.absolutePath());
    QJsonObject root;
    QJsonArray clientArray;
    for (auto it = clients_.constBegin(); it != clients_.constEnd(); ++it) {
        const Client& client = it.value();
        QJsonObject object;
        object.insert(QStringLiteral("deviceId"), client.deviceId);
        object.insert(QStringLiteral("hostname"), client.hostname);
        object.insert(QStringLiteral("agentVersion"), client.agentVersion);
        object.insert(QStringLiteral("platform"), client.platform);
        object.insert(QStringLiteral("lastSeenMs"), static_cast<double>(client.lastSeenMs));
        QJsonArray appArray;
        for (auto appIt = client.apps.constBegin(); appIt != client.apps.constEnd(); ++appIt) {
            appArray.append(appToJson(appIt.key(), appIt.value()));
        }
        object.insert(QStringLiteral("apps"), appArray);
        QJsonArray commandArray;
        for (auto commandIt = client.commands.constBegin();
             commandIt != client.commands.constEnd(); ++commandIt) {
            const Command& command = commandIt.value();
            QJsonObject commandObject = commandJson(command);
            commandObject.insert(QStringLiteral("done"), command.done);
            commandObject.insert(QStringLiteral("ok"), command.ok);
            commandObject.insert(QStringLiteral("detail"), command.detail);
            commandObject.insert(QStringLiteral("sentAtMs"),
                                 static_cast<double>(command.sentAtMs));
            commandObject.insert(QStringLiteral("createdAtMs"),
                                 static_cast<double>(command.createdAtMs));
            commandArray.append(commandObject);
        }
        object.insert(QStringLiteral("commands"), commandArray);
        clientArray.append(object);
    }
    root.insert(QStringLiteral("clients"), clientArray);
    QSaveFile file(storagePath_);
    if (!file.open(QIODevice::WriteOnly)) {
        return;
    }
    file.write(QJsonDocument(root).toJson(QJsonDocument::Indented));
    file.commit();
}

void ClientRegistry::load()
{
    if (storagePath_.isEmpty() || !QFileInfo::exists(storagePath_)) {
        return;
    }
    QFile file(storagePath_);
    if (!file.open(QIODevice::ReadOnly)) {
        return;
    }
    const QJsonObject root = QJsonDocument::fromJson(file.readAll()).object();
    for (const QJsonValue& clientValue : root.value(QStringLiteral("clients")).toArray()) {
        const QJsonObject object = clientValue.toObject();
        Client client;
        client.deviceId = object.value(QStringLiteral("deviceId")).toString();
        if (client.deviceId.isEmpty()) {
            continue;
        }
        client.hostname = object.value(QStringLiteral("hostname")).toString();
        client.agentVersion = object.value(QStringLiteral("agentVersion")).toString();
        client.platform = object.value(QStringLiteral("platform")).toString();
        client.lastSeenMs =
            static_cast<qint64>(object.value(QStringLiteral("lastSeenMs")).toDouble());
        for (const QJsonValue& appValue : object.value(QStringLiteral("apps")).toArray()) {
            App app = appFromJson(appValue.toObject());
            if (!app.appId.isEmpty()) {
                client.apps.insert(appKey(app.appId), app);
            }
        }
        for (const QJsonValue& commandValue :
             object.value(QStringLiteral("commands")).toArray()) {
            const QJsonObject commandObject = commandValue.toObject();
            Command command;
            command.id = commandObject.value(QStringLiteral("id")).toString();
            if (command.id.isEmpty()) {
                continue;
            }
            command.type = commandObject.value(QStringLiteral("type")).toString();
            command.payload = commandObject.value(QStringLiteral("payload")).toObject();
            command.attempts = commandObject.value(QStringLiteral("attempts")).toInt();
            command.sentAtMs =
                static_cast<qint64>(commandObject.value(QStringLiteral("sentAtMs")).toDouble());
            command.createdAtMs =
                static_cast<qint64>(commandObject.value(QStringLiteral("createdAtMs")).toDouble());
            command.done = commandObject.value(QStringLiteral("done")).toBool();
            command.ok = commandObject.value(QStringLiteral("ok")).toBool();
            command.detail = commandObject.value(QStringLiteral("detail")).toString();
            client.commands.insert(command.id, command);
        }
        clients_.insert(client.deviceId, client);
    }
}

} // namespace syncplayer::manager
