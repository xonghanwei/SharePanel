#include "ClientSync.h"

#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QTimer>

#include <cstdio>

namespace syncplayer::fileserver::app {

namespace {

QString manifestPath(const QString& root)
{
    return QDir(root).filePath(QStringLiteral("fileserver-manifest.json"));
}

} // namespace

ClientSync::ClientSync(Config config, QObject* parent)
    : QObject(parent)
    , config_(std::move(config))
    , materialStore_(manifestPath(config_.root))
    , lightingStore_(manifestPath(config_.lightingRoot))
    , channel_(config_.host, config_.filePort)
    , materials_(config_.root.toStdString(), materialStore_, protocol::kFileKindMaterial)
    , lighting_(config_.lightingRoot.toStdString(), lightingStore_, protocol::kFileKindLighting)
{
    materials_.attachChannel(channel_);
    lighting_.attachChannel(channel_);
    materials_.setLibraryListener(this);
    lighting_.setLibraryListener(this);
    channel_.setSink(this);

    tickTimer_ = new QTimer(this);
    connect(tickTimer_, &QTimer::timeout, this, &ClientSync::tickClients);
    tickTimer_->setInterval(200);

    refreshTimer_ = new QTimer(this);
    connect(refreshTimer_, &QTimer::timeout, this, [this] {
        // 周期拉取兜底：UDP 通知可能被防火墙拦截，不能只依赖服务端推送。
        if (connected_) {
            syncNow();
        }
    });
    refreshTimer_->setInterval(config_.refreshIntervalSec > 0
                                   ? config_.refreshIntervalSec * 1000
                                   : 60000);
}

bool ClientSync::start(QString* error)
{
    QDir().mkpath(config_.root);
    QDir().mkpath(config_.lightingRoot);
    // 进房前同步身份：roomId=0 + 独立 sessionId，服务端据此把文件回程投递到本连接。
    protocol::AuthBlock auth;
    auth.roomId = 0;
    auth.role = protocol::Role::Host;
    auth.sessionId = protocol::newGuid();
    auth.token = 0;
    channel_.setSession(auth);
    tickTimer_->start();
    refreshTimer_->start();
    if (!channel_.open()) {
        if (error != nullptr) {
            *error = QStringLiteral("无法连接文件服务 %1:%2")
                         .arg(config_.host)
                         .arg(config_.filePort);
        }
        return false;
    }
    return true;
}

void ClientSync::syncNow()
{
    if (!connected_) {
        return;
    }
    materials_.refresh();
    lighting_.refresh();
}

void ClientSync::tickClients()
{
    materials_.tick();
    lighting_.tick();
}

void ClientSync::onFileChannelState(bool ready)
{
    connected_ = ready;
    if (ready) {
        materials_.onClientReady();
        lighting_.onClientReady();
        std::fprintf(stdout, "[fileserver] client connected %s:%u\n",
                     config_.host.toUtf8().constData(),
                     static_cast<unsigned>(config_.filePort));
    } else {
        materials_.onClientDisconnected();
        lighting_.onClientDisconnected();
        std::fprintf(stdout, "[fileserver] client disconnected, retrying\n");
    }
    std::fflush(stdout);
}

void ClientSync::onFileChannelError(const std::string& message)
{
    std::fprintf(stderr, "[fileserver] client channel error: %s\n", message.c_str());
    std::fflush(stderr);
}

void ClientSync::onFileChannelMessage(const protocol::Message& message)
{
    if (const auto* list = std::get_if<protocol::MaterialList>(&message)) {
        if (list->kind == protocol::kFileKindLighting) {
            lighting_.onMaterialList(*list);
        } else {
            materials_.onMaterialList(*list);
        }
        return;
    }
    if (const auto* changed = std::get_if<protocol::MaterialListChanged>(&message)) {
        materials_.onMaterialListChanged(*changed);
        lighting_.onMaterialListChanged(*changed);
        return;
    }
    if (const auto* data = std::get_if<protocol::MaterialData>(&message)) {
        const bool forMaterial = materials_.wantsHash(data->materialHash);
        const bool forLighting = lighting_.wantsHash(data->materialHash);
        if (forMaterial) {
            materials_.onMaterialData(data->materialHash, data->offset, data->last, data->data);
        }
        if (forLighting) {
            lighting_.onMaterialData(data->materialHash, data->offset, data->last, data->data);
        }
        return;
    }
    if (const auto* error = std::get_if<protocol::ErrorReply>(&message)) {
        materials_.onMaterialDataError(error->message);
        lighting_.onMaterialDataError(error->message);
    }
}

void ClientSync::onLibraryChanged()
{
    const std::size_t materials = materials_.manifest().materials.size();
    const std::size_t lighting = lighting_.manifest().materials.size();
    std::fprintf(stdout, "[fileserver] client library materials=%zu lighting=%zu\n",
                 materials, lighting);
    std::fflush(stdout);
}

void ClientSync::onLibraryStatus(const std::string& message)
{
    if (message == lastStatus_) {
        return;
    }
    lastStatus_ = message;
    std::fprintf(stdout, "[fileserver] client status: %s\n", message.c_str());
    std::fflush(stdout);
}

QJsonObject ClientSync::library() const
{
    auto entries = [](const fileserver::FileClient& client, const QString& root) {
        QJsonArray array;
        for (const auto& entry : client.manifest().materials) {
            const QString hash = QString::fromStdString(entry.sha256);
            QJsonObject item;
            item.insert(QStringLiteral("id"), QString::fromStdString(entry.materialId));
            item.insert(QStringLiteral("sha256"), hash);
            item.insert(QStringLiteral("size"), static_cast<qint64>(entry.sizeBytes));
            item.insert(QStringLiteral("online"),
                        QFileInfo(QDir(root).filePath(hash)).isFile());
            array.append(item);
        }
        return array;
    };

    QJsonObject object;
    object.insert(QStringLiteral("revision"),
                  static_cast<qint64>(materials_.manifest().libraryRevision));
    object.insert(QStringLiteral("materials"), entries(materials_, config_.root));
    object.insert(QStringLiteral("lighting"), entries(lighting_, config_.lightingRoot));
    return object;
}

QJsonObject ClientSync::status() const
{
    QJsonObject object;
    object.insert(QStringLiteral("mode"), QStringLiteral("client"));
    object.insert(QStringLiteral("root"), config_.root);
    object.insert(QStringLiteral("host"), config_.host);
    object.insert(QStringLiteral("port"), static_cast<int>(config_.filePort));
    object.insert(QStringLiteral("connected"), connected_);
    object.insert(QStringLiteral("materials"),
                  static_cast<int>(materials_.manifest().materials.size()));
    object.insert(QStringLiteral("lighting"),
                  static_cast<int>(lighting_.manifest().materials.size()));
    object.insert(QStringLiteral("libraryLoaded"),
                  materials_.libraryLoaded() && lighting_.libraryLoaded());
    object.insert(QStringLiteral("status"), QString::fromStdString(materials_.syncStatus()));
    return object;
}

} // namespace syncplayer::fileserver::app
