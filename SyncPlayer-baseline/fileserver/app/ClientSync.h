#pragma once

#include <QJsonObject>
#include <QObject>
#include <QString>

#include "syncplayer/fileserver/FileClient.h"
#include "syncplayer/fileserver/QtFileChannel.h"
#include "syncplayer/fileserver/QtJsonManifestStore.h"

class QTimer;

namespace syncplayer::fileserver::app {

// 客户端模式：连服务端文件通道，把素材/灯光全量同步到本地目录。
// 播放器只读本地目录，不再直接连 fileserver。
class ClientSync final : public QObject,
                         public fileserver::IFileChannelSink,
                         public fileserver::IFileClientListener {
    Q_OBJECT

public:
    struct Config {
        QString root;            // 本地素材同步根（与播放器 cacheDir 一致）
        QString lightingRoot;    // 本地灯光同步根（默认 <root>/lighting）
        QString host;            // 服务端 IP
        quint16 filePort = 9900; // 服务端文件通道端口
        int refreshIntervalSec = 60;
    };

    explicit ClientSync(Config config, QObject* parent = nullptr);

    bool start(QString* error);
    void syncNow();
    QJsonObject status() const;
    // 本地已同步清单：materials/lighting 数组与 revision，供 Web 页面展示。
    QJsonObject library() const;

    // IFileChannelSink
    void onFileChannelMessage(const protocol::Message& message) override;
    void onFileChannelState(bool ready) override;
    void onFileChannelError(const std::string& message) override;

    // IFileClientListener
    void onLibraryChanged() override;
    void onLibraryStatus(const std::string& message) override;

private:
    void tickClients();

    Config config_;
    fileserver::QtJsonManifestStore materialStore_;
    fileserver::QtJsonManifestStore lightingStore_;
    fileserver::QtFileChannel channel_;
    fileserver::FileClient materials_;
    fileserver::FileClient lighting_;
    QTimer* tickTimer_ = nullptr;
    QTimer* refreshTimer_ = nullptr;
    bool connected_ = false;
    std::string lastStatus_;
};

} // namespace syncplayer::fileserver::app
