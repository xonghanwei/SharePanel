#pragma once

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QString>
#include <QStringList>

enum class MediaSourceType {
    None,
    Image,
    Video,
    Device
};

struct MediaSource {
    MediaSourceType type = MediaSourceType::None;
    QString path;          // 文件路径；设备时为设备名
    QString displayName;
    QString lightPath;     // 关联灯光文件元数据；不参与素材缓存 key 或同源比较

    bool isValid() const
    {
        return type != MediaSourceType::None && !path.isEmpty();
    }

    // 素材名去哈希前缀：素材库 uri/路径形如 <16 位十六进制>_<原始文件名>，
    // 哈希仅用于服务端去重，展示一律还原为原始文件名。
    static QString stripNameHash(const QString& fileName)
    {
        if (fileName.size() <= 17 || fileName.at(16) != QLatin1Char('_'))
            return fileName;
        for (int i = 0; i < 16; ++i) {
            const ushort c = fileName.at(i).unicode();
            const bool hex = (c >= QLatin1Char('0') && c <= QLatin1Char('9'))
                             || (c >= QLatin1Char('a') && c <= QLatin1Char('f'))
                             || (c >= QLatin1Char('A') && c <= QLatin1Char('F'));
            if (!hex)
                return fileName;
        }
        return fileName.mid(17);
    }

    // FrameFanPool 缓存 key：type + ":" + 规范化路径
    // 同一文件用相对/绝对路径书写时应共享同一份解码
    QString key() const
    {
        static const char* kTypeNames[] = {"none", "image", "video", "device"};
        return QStringLiteral("%1:%2").arg(kTypeNames[int(type)]).arg(normalizePath(path));
    }

    // 路径规范化：URL 原样返回；文件优先 canonical（消解 . / .. / 大小写），
    // 文件不存在时退化为绝对化 + cleanPath。仅用于比较，不改变用于播放的 path
    static QString normalizePath(const QString& path)
    {
        if (path.isEmpty())
            return path;
        if (isUrl(path))
            return path;
        const QFileInfo info(path);
        const QString canonical = info.canonicalFilePath();
        if (!canonical.isEmpty())
            return canonical;
        if (info.isAbsolute())
            return QDir::cleanPath(path);
        // 相对路径：先按进程工作目录解析；未命中再按程序目录解析
        // （监控端与终端的工作目录/安装目录不同，同一句相对路径可能指向不同位置）
        const QString byCwd = QDir::cleanPath(QDir::current().absoluteFilePath(path));
        if (QFileInfo::exists(byCwd))
            return QFileInfo(byCwd).canonicalFilePath();
        const QString byApp = QDir::cleanPath(
            QDir(QCoreApplication::applicationDirPath()).absoluteFilePath(path));
        const QString appCanonical = QFileInfo(byApp).canonicalFilePath();
        return appCanonical.isEmpty() ? byCwd : appCanonical;
    }

    // 判断两个路径是否指向同一素材（Windows 下大小写不敏感）
    static bool samePath(const QString& a, const QString& b)
    {
#ifdef Q_OS_WIN
        return normalizePath(a).compare(normalizePath(b), Qt::CaseInsensitive) == 0;
#else
        return normalizePath(a) == normalizePath(b);
#endif
    }

    bool operator==(const MediaSource& o) const { return type == o.type && path == o.path; }
    bool operator!=(const MediaSource& o) const { return !(*this == o); }

    QString typeName() const
    {
        switch (type) {
        case MediaSourceType::Image:
            return QStringLiteral("图片");
        case MediaSourceType::Video:
            return QStringLiteral("视频");
        case MediaSourceType::Device:
            return QStringLiteral("采集设备");
        case MediaSourceType::None:
            break;
        }
        return QStringLiteral("无");
    }

    static MediaSource fromFile(const QString& filePath)
    {
        // 网络视频流地址同样复用该入口（远端载入指令只传路径），按视频源处理
        if (isUrl(filePath))
            return fromUrl(filePath, QString());

        MediaSource source;
        source.path = filePath;
        source.displayName = stripNameHash(QFileInfo(filePath).fileName());
        if (isImageFile(filePath))
            source.type = MediaSourceType::Image;
        else
            source.type = MediaSourceType::Video;
        return source;
    }

    // 是否为网络地址（rtsp/http(s)/rtmp 等），本地路径不含 "://"
    static bool isUrl(const QString& path)
    {
        return path.contains(QStringLiteral("://"));
    }

    static MediaSource fromDevice(const QString& deviceName, const QString& name)
    {
        MediaSource source;
        source.type = MediaSourceType::Device;
        source.path = deviceName;
        source.displayName = name;
        return source;
    }

    // 网络视频流：path 即 rtsp/http(s)/rtmp 等流地址，按视频源打开
    static MediaSource fromUrl(const QString& url, const QString& name)
    {
        MediaSource source;
        source.type = MediaSourceType::Video;
        source.path = url;
        source.displayName = name.isEmpty() ? url : name;
        return source;
    }

    static bool isImageFile(const QString& filePath)
    {
        static const QStringList extensions = {
            QStringLiteral("jpg"), QStringLiteral("jpeg"), QStringLiteral("png"),
            QStringLiteral("bmp"), QStringLiteral("gif"), QStringLiteral("webp"),
            QStringLiteral("tif"), QStringLiteral("tiff")
        };
        return extensions.contains(QFileInfo(filePath).suffix().toLower());
    }

    static bool isVideoFile(const QString& filePath)
    {
        static const QStringList extensions = {
            QStringLiteral("mp4"), QStringLiteral("mov"), QStringLiteral("avi"),
            QStringLiteral("mkv"), QStringLiteral("flv"), QStringLiteral("wmv"),
            QStringLiteral("ts"), QStringLiteral("m4v"), QStringLiteral("mpg"),
            QStringLiteral("mpeg"), QStringLiteral("webm"), QStringLiteral("rmvb")
        };
        return extensions.contains(QFileInfo(filePath).suffix().toLower());
    }
};
