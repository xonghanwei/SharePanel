#include "accessconsolemonitor.h"

#include "SharePanel/Logging/LogForwarder.h"
#include "SharePanel/Logging/UnifiedLog.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonParseError>
#include <QJsonValue>
#include <QProcess>
#include <QVariant>

#include <algorithm>

namespace {

constexpr int kMaxEvents = 2000;
constexpr qint64 kMaxEventFileBytes = 2 * 1024 * 1024;

bool isRunningState(const QString& state) {
    return state == QLatin1String("running") || state == QLatin1String("starting") ||
           state == QLatin1String("restarting");
}

} // namespace

AccessConsoleMonitor::AccessConsoleMonitor(sc::sdk::GroupAdminHandle admin,
                                           Options options,
                                           QObject* parent)
    : QObject(parent),
      admin_(std::move(admin)),
      options_(std::move(options)) {
    loadEvents();
    pollTimer_.setInterval(1500);
    connect(&pollTimer_, &QTimer::timeout, this, [this]() { poll(); });
}

void AccessConsoleMonitor::start() {
    poll();
    pollTimer_.start();
}

QString AccessConsoleMonitor::eventsPath() const {
    return QDir(options_.logDir).filePath(QStringLiteral("access-console-events.jsonl"));
}

void AccessConsoleMonitor::rotateEventsFile() {
    const QFileInfo info(eventsPath());
    if (!info.exists() || info.size() <= kMaxEventFileBytes) {
        return;
    }
    QFile::remove(eventsPath() + QStringLiteral(".1"));
    QFile::rename(eventsPath(), eventsPath() + QStringLiteral(".1"));
}

void AccessConsoleMonitor::loadEvents() {
    QFile file(eventsPath());
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        return;
    }
    const QByteArray content = file.readAll();
    file.close();
    const QList<QByteArray> lines = content.split('\n');
    const qsizetype start = std::max<qsizetype>(0, lines.size() - kMaxEvents);
    for (int i = start; i < lines.size(); ++i) {
        const QByteArray line = lines.at(i).trimmed();
        if (line.isEmpty()) {
            continue;
        }
        QJsonParseError error;
        const QJsonDocument doc = QJsonDocument::fromJson(line, &error);
        if (error.error == QJsonParseError::NoError && doc.isObject()) {
            events_.push_back(doc.object());
        }
    }
}

void AccessConsoleMonitor::persistEvent(const QJsonObject& event) {
    if (options_.logDir.isEmpty()) {
        return;
    }
    QDir().mkpath(options_.logDir);
    rotateEventsFile();
    QFile file(eventsPath());
    if (!file.open(QIODevice::Append | QIODevice::Text)) {
        return;
    }
    file.write(QJsonDocument(event).toJson(QJsonDocument::Compact));
    file.write("\n");
    file.close();
}

void AccessConsoleMonitor::appendEvent(const QString& kind, const QString& actor,
                                       const QString& name, const QString& detail,
                                       const QString& source) {
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    // Poll-based sources (supervisor status and access-server log) can report
    // the same transition within a couple of seconds; keep one event per
    // actor/name/kind burst.
    if (!events_.empty()) {
        const QJsonObject& last = events_.back();
        if (last.value(QStringLiteral("kind")).toString() == kind &&
            last.value(QStringLiteral("name")).toString() == name &&
            last.value(QStringLiteral("source")).toString() == source &&
            now - last.value(QStringLiteral("epochMs")).toVariant().toLongLong() < 3000) {
            return;
        }
    }
    QJsonObject event = sc::logging::makeUnifiedLog(
        QStringLiteral("接入服务器"), kind,
        kind.endsWith(QLatin1String("offline")) ? QStringLiteral("WARN")
                                                : QStringLiteral("AUDIT"),
        detail, name,
        sc::logging::unifiedLogTimestamp(now));
    event.insert(QStringLiteral("ts"),
                 QDateTime::fromMSecsSinceEpoch(now).toString(Qt::ISODateWithMs));
    event.insert(QStringLiteral("epochMs"), now);
    event.insert(QStringLiteral("kind"), kind);
    event.insert(QStringLiteral("actor"), actor);
    event.insert(QStringLiteral("name"), name);
    event.insert(QStringLiteral("detail"), detail);
    event.insert(QStringLiteral("source"), source);
    events_.push_back(event);
    while (events_.size() > kMaxEvents) {
        events_.pop_front();
    }
    persistEvent(event);
    sc::logging::LogForwarder::enqueue(event);
}

void AccessConsoleMonitor::poll() {
    pollPeers();
    pollSupervisor();
    pollAccessLog();
    initialized_ = true;
}

void AccessConsoleMonitor::pollPeers() {
    std::vector<sc::GroupInfo> groups;
    if (!admin_.listGroups(&groups).ok()) {
        return;
    }
    QHash<std::uint32_t, QString> groupNames;
    for (const auto& group : groups) {
        groupNames.insert(static_cast<std::uint32_t>(group.groupId),
                          QString::fromStdString(group.displayName.empty()
                                                     ? group.account : group.displayName));
    }

    QJsonArray online;
    QHash<QString, QJsonObject> current;
    for (const auto& group : groups) {
        std::vector<sc::GroupPeerInfo> peers;
        if (!admin_.listClients(group.account, &peers).ok()) {
            continue;
        }
        for (const auto& peer : peers) {
            if (!peer.online) {
                continue;
            }
            const QString guid = QString::fromStdString(peer.guid);
            const bool management =
                peer.roleId == 2 &&
                (guid.contains(QStringLiteral("gs-mgmt")) ||
                 QString::fromStdString(peer.name).contains(QStringLiteral("gs-mgmt")));
            QJsonObject object;
            object.insert(QStringLiteral("guid"), guid);
            object.insert(QStringLiteral("name"), QString::fromStdString(peer.name));
            object.insert(QStringLiteral("alias"), QString::fromStdString(peer.alias));
            object.insert(QStringLiteral("groupId"),
                          static_cast<qint64>(peer.groupId));
            object.insert(QStringLiteral("groupName"),
                          groupNames.value(static_cast<std::uint32_t>(peer.groupId)));
            object.insert(QStringLiteral("roleId"), static_cast<int>(peer.roleId));
            object.insert(QStringLiteral("roleName"), QString::fromStdString(peer.roleName));
            object.insert(QStringLiteral("primary"), peer.primary);
            object.insert(QStringLiteral("kind"),
                          management ? QStringLiteral("server-management") : QStringLiteral("client"));
            object.insert(QStringLiteral("transport"), QString::fromStdString(
                sc::groupTransportName(peer.transport)));
            object.insert(QStringLiteral("transportAddress"),
                          QString::fromStdString(peer.transportAddress));
            object.insert(QStringLiteral("tcpConnectionId"),
                          static_cast<qint64>(peer.tcpConnectionId));
            object.insert(QStringLiteral("lastSeenUs"),
                          static_cast<qint64>(peer.lastSeenUs));
            current.insert(guid, object);
            online.append(object);
        }
    }

    if (initialized_) {
        for (auto it = current.constBegin(); it != current.constEnd(); ++it) {
            if (!lastOnlinePeers_.contains(it.key())) {
                const QJsonObject& p = it.value();
                appendEvent(QStringLiteral("client.online"), p.value(QStringLiteral("kind")).toString(),
                            p.value(QStringLiteral("name")).toString(),
                            QStringLiteral("guid=%1 group=%2 role=%3 address=%4")
                                .arg(p.value(QStringLiteral("guid")).toString(),
                                     QString::number(p.value(QStringLiteral("groupId")).toInt()),
                                     p.value(QStringLiteral("roleName")).toString(),
                                     p.value(QStringLiteral("transportAddress")).toString()),
                            QStringLiteral("access-server"));
            }
        }
        for (auto it = lastOnlinePeers_.constBegin(); it != lastOnlinePeers_.constEnd(); ++it) {
            if (!current.contains(it.key())) {
                const QJsonObject& p = it.value();
                appendEvent(QStringLiteral("client.offline"), p.value(QStringLiteral("kind")).toString(),
                            p.value(QStringLiteral("name")).toString(),
                            QStringLiteral("guid=%1 group=%2 role=%3")
                                .arg(p.value(QStringLiteral("guid")).toString(),
                                     QString::number(p.value(QStringLiteral("groupId")).toInt()),
                                     p.value(QStringLiteral("roleName")).toString()),
                            QStringLiteral("access-server"));
            }
        }
    }
    lastOnlinePeers_ = current;
    onlineClients_ = online;
}

void AccessConsoleMonitor::pollSupervisor() {
    if (options_.supervisorBin.isEmpty() || options_.supervisorConfig.isEmpty()) {
        return;
    }
    QProcess process;
    process.setProgram(options_.supervisorBin);
    process.setArguments({QStringLiteral("status"),
                          QStringLiteral("--config"), options_.supervisorConfig});
    process.start();
    if (!process.waitForFinished(1200)) {
        process.kill();
        process.waitForFinished(300);
        return;
    }
    QJsonParseError error;
    const QJsonDocument doc = QJsonDocument::fromJson(process.readAllStandardOutput(), &error);
    if (error.error != QJsonParseError::NoError || !doc.isObject()) {
        return;
    }
    const QJsonArray array = doc.object().value(QStringLiteral("processes")).toArray();
    QHash<QString, QString> current;
    for (const QJsonValue& value : array) {
        const QJsonObject p = value.toObject();
        const QString name = p.value(QStringLiteral("name")).toString();
        const QString state = p.value(QStringLiteral("state")).toString();
        current.insert(name, state);
        if (initialized_) {
            const QString previous = lastServerStates_.value(name);
            const bool wasRunning = isRunningState(previous);
            const bool nowRunning = isRunningState(state);
            if (!previous.isEmpty() && wasRunning != nowRunning) {
                const QString detail = QStringLiteral("state=%1 health=%2 pid=%3 restarts=%4")
                    .arg(state, p.value(QStringLiteral("health")).toString(),
                         QString::number(p.value(QStringLiteral("pid")).toVariant().toLongLong()),
                         QString::number(p.value(QStringLiteral("restarts")).toInt()));
                appendEvent(nowRunning ? QStringLiteral("server.online")
                                       : QStringLiteral("server.offline"),
                            QStringLiteral("server"), name, detail, QStringLiteral("supervisor"));
            }
        }
    }
    lastServerStates_ = current;
}

void AccessConsoleMonitor::pollAccessLog() {
    const QString path = QDir(options_.logDir).filePath(QStringLiteral("access-server.err.log"));
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        return;
    }
    if (file.size() < accessLogOffset_) {
        accessLogOffset_ = 0;
    }
    if (!file.seek(accessLogOffset_)) {
        file.close();
        return;
    }
    const QByteArray delta = file.readAll();
    accessLogOffset_ = file.pos();
    file.close();
    for (const QByteArray& raw : delta.split('\n')) {
        const QString line = QString::fromUtf8(raw).trimmed();
        if (!line.contains(QStringLiteral("group server of group"))) {
            continue;
        }
        const bool online = line.contains(QStringLiteral("registered itself again"));
        const bool offline = line.contains(QStringLiteral("goes offline")) ||
                             line.contains(QStringLiteral("was reported as unusable"));
        if (!online && !offline) {
            continue;
        }
        appendEvent(online ? QStringLiteral("server.online") : QStringLiteral("server.offline"),
                    QStringLiteral("server"), QStringLiteral("接入服务器"), line,
                    QStringLiteral("access-server"));
    }
}

QJsonObject AccessConsoleMonitor::clientsJson() const {
    QJsonObject object;
    object.insert(QStringLiteral("ok"), true);
    object.insert(QStringLiteral("clients"), onlineClients_);
    object.insert(QStringLiteral("onlineCount"), onlineClients_.size());
    return object;
}

QJsonObject AccessConsoleMonitor::eventsJson(int limit, const QString& kind) const {
    QJsonArray array;
    for (auto it = events_.rbegin(); it != events_.rend(); ++it) {
        if (kind != QLatin1String("all") && !it->value(QStringLiteral("kind")).toString().startsWith(kind)) {
            continue;
        }
        array.append(*it);
        if (limit > 0 && array.size() >= limit) {
            break;
        }
    }
    QJsonObject object;
    object.insert(QStringLiteral("ok"), true);
    object.insert(QStringLiteral("events"), array);
    object.insert(QStringLiteral("total"), static_cast<int>(events_.size()));
    return object;
}
