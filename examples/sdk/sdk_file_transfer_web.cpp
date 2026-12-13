#include <algorithm>
#include <cmath>
#include <cstddef>
#include <deque>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <string>

#include <QByteArray>
#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QAbstractSocket>
#include <QHash>
#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QNetworkInterface>
#include <QSaveFile>
#include <QSet>
#include <QSharedPointer>
#include <QStringList>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>
#include <QUrl>
#include <QUrlQuery>
#include <QUuid>

#include "SharePanel/File/FileTransferService.h"
#include "SharePanel/SDK/SharePanelSdk.h"

namespace {

using namespace sc;
using namespace sc::sdk;
using namespace sc::filetransfer;

QString envString(const char* name, const QString& fallback) {
    const QByteArray value = qgetenv(name);
    return value.isEmpty() ? fallback : QString::fromUtf8(value);
}

quint16 envPort(const char* name, quint16 fallback) {
    bool ok = false;
    const quint16 value = static_cast<quint16>(envString(name, QString::number(fallback)).toUInt(&ok));
    return ok && value != 0 ? value : fallback;
}

QString sanitizeRelativePath(const QString& input) {
    QString value = input.trimmed();
    value.replace(QLatin1Char('\\'), QLatin1Char('/'));
    if (value.isEmpty() || value.startsWith(QLatin1Char('/')) || value.contains(QLatin1Char(':'))) {
        return {};
    }
    const QStringList parts = value.split(QLatin1Char('/'), Qt::SkipEmptyParts);
    for (const QString& part : parts) {
        if (part == QLatin1String(".") || part == QLatin1String("..")) {
            return {};
        }
    }
    return value;
}

QString hostFileName(const QString& path) {
    const QString value = path.trimmed();
    const int slash = std::max(value.lastIndexOf(QLatin1Char('/')),
                               value.lastIndexOf(QLatin1Char('\\')));
    return slash >= 0 ? value.mid(slash + 1) : value;
}

struct TransferTask {
    QString id;
    QString direction;
    QString targetGuid;
    QString targetName;
    QString remotePath;
    QString localPath;
    QString tempPath;
    QString status = QStringLiteral("queued");
    QString error;
    qint64 total = 0;
    qint64 transferred = 0;
    double speedBps = 0.0;
    qint64 createdMs = 0;
    qint64 startedMs = 0;
    qint64 finishedMs = 0;
};

struct LogEntry {
    qint64 seq = 0;
    QString time;
    QString level;
    QString scope;
    QString message;
};

struct HttpConnection {
    explicit HttpConnection(QTcpSocket* s) : socket(s) {}

    QTcpSocket* socket = nullptr;
    QByteArray buffer;
    QByteArray requestBody;
    QString method;
    QString target;
    QHash<QString, QString> headers;
    bool headersParsed = false;
    bool finished = false;
    qint64 contentLength = 0;
    QString uploadTaskId;
    QSharedPointer<QFile> uploadFile;
    qint64 uploadRemaining = 0;
    bool chunkedUpload = false;
    QString uploadRoot;
    QString uploadDir;
    QString uploadName;
    QString uploadPartPath;
    QString uploadFinalPath;
    qint64 uploadOffset = 0;
    qint64 uploadTotal = 0;
    QSharedPointer<QFile> downloadFile;
};

using ConnectionPtr = QSharedPointer<HttpConnection>;

struct WebGatewayConfig {
    QString configPath;
    QString httpHost = QStringLiteral("0.0.0.0");
    quint16 httpPort = 19080;
    QString tcpHost = QStringLiteral("127.0.0.1");
    quint16 tcpPort = 19030;
    std::size_t tcpMaxClientCount = 35;
    quint32 tcpMaxFrameBytes = 16u * 1024u * 1024u;
    std::size_t tcpMaxPendingFramesPerClient = 16384;
    std::size_t tcpMaxPendingBytesPerClient = 64u * 1024u * 1024u;
    bool heartbeatReplyEnabled = true;
    QString heartbeatReplySuffix = QStringLiteral("!!");
    QString databasePath = QStringLiteral("sharepanel_web_groups.sqlite3");
    bool groupAutoAssignGroupId = true;
    QString groupAccount = QStringLiteral("admin1");
    QString groupPassword = QStringLiteral("secret");
    QString groupDisplayName = QStringLiteral("Web Console Group");
    QString gatewayGuid = QStringLiteral("guid-web-console");
    QString gatewayName = QStringLiteral("Web Console");
    QString demoPeerGuid = QStringLiteral("guid-web-peer");
    QString demoPeerName = QStringLiteral("Web Demo Peer");
    QString incomingDirectory = QStringLiteral("web-incoming");
    QString outgoingDirectory = QStringLiteral("web-outgoing");
    QString peerIncomingDirectory = QStringLiteral("rootfile");
    QString peerOutgoingDirectory = QStringLiteral("rootfile");
    QString peerRoot = QStringLiteral("rootfile");
    quint32 fileChunkSize = 64u * 1024u;
    bool fileOverwrite = true;
    bool fileResume = true;
    quint64 uploadChunkSize = 4ull * 1024ull * 1024ull;
    bool clientHeartbeatEnabled = false;
    int clientHeartbeatIntervalMs = 15000;
    int clientHeartbeatTimeoutMultiplier = 3;
    QString clientHeartbeatPayload;
    QString clientHeartbeatReplySuffix = QStringLiteral("!!");
    QString htmlPath;
};

quint64 envUInt64(const char* name, quint64 fallback) {
    bool ok = false;
    const quint64 value = envString(name, QString::number(fallback)).toULongLong(&ok);
    return ok ? value : fallback;
}

Bytes gatewayBytes(const QString& value) {
    const QByteArray bytes = value.toUtf8();
    return Bytes(bytes.begin(), bytes.end());
}

QString gatewayString(const Bytes& value) {
    return QString::fromUtf8(reinterpret_cast<const char*>(value.data()),
                             static_cast<int>(value.size()));
}

QString checksumHex(const FileTransferDigest& digest) {
    return QString::fromLatin1(
        QByteArray(reinterpret_cast<const char*>(digest.data()),
                   static_cast<int>(digest.size()))
            .toHex());
}

void clearExecutablePermissions(const QString& path) {
    QFile::setPermissions(path,
                          QFile::ReadOwner | QFile::WriteOwner |
                              QFile::ReadGroup | QFile::ReadOther);
}

bool readStringField(const QJsonObject& object, const QString& key, QString* out) {
    if (!object.contains(key)) {
        return true;
    }
    if (!object.value(key).isString()) {
        return false;
    }
    *out = object.value(key).toString();
    return true;
}

bool readBoolField(const QJsonObject& object, const QString& key, bool* out) {
    if (!object.contains(key)) {
        return true;
    }
    if (!object.value(key).isBool()) {
        return false;
    }
    *out = object.value(key).toBool();
    return true;
}

bool readUIntField(const QJsonObject& object, const QString& key,
                   quint64 minValue, quint64 maxValue, quint64* out) {
    if (!object.contains(key)) {
        return true;
    }
    const QJsonValue value = object.value(key);
    if (!value.isDouble()) {
        return false;
    }
    const double number = value.toDouble();
    if (number < 0 || number != std::floor(number)) {
        return false;
    }
    const quint64 integer = static_cast<quint64>(number);
    if (integer < minValue || integer > maxValue) {
        return false;
    }
    *out = integer;
    return true;
}

bool readIntField(const QJsonObject& object, const QString& key,
                  int minValue, int maxValue, int* out) {
    if (!object.contains(key)) {
        return true;
    }
    const QJsonValue value = object.value(key);
    if (!value.isDouble()) {
        return false;
    }
    const double number = value.toDouble();
    if (number != std::floor(number)) {
        return false;
    }
    const qint64 integer = static_cast<qint64>(number);
    if (integer < minValue || integer > maxValue) {
        return false;
    }
    *out = static_cast<int>(integer);
    return true;
}

void applyEnvironment(WebGatewayConfig* config) {
    config->httpHost = envString("SHAREPANEL_WEB_HOST", config->httpHost);
    config->httpPort = envPort("SHAREPANEL_WEB_HTTP_PORT", config->httpPort);
    config->tcpHost = envString("SHAREPANEL_WEB_TCP_CLIENT_HOST", config->tcpHost);
    config->tcpPort = envPort("SHAREPANEL_WEB_TCP_PORT", config->tcpPort);
    config->tcpMaxClientCount = static_cast<std::size_t>(
        envUInt64("SHAREPANEL_WEB_TCP_MAX_CLIENTS", config->tcpMaxClientCount));
    config->tcpMaxFrameBytes = static_cast<quint32>(
        envUInt64("SHAREPANEL_WEB_TCP_MAX_FRAME", config->tcpMaxFrameBytes));
    config->tcpMaxPendingFramesPerClient = static_cast<std::size_t>(
        envUInt64("SHAREPANEL_WEB_TCP_MAX_PENDING_FRAMES", config->tcpMaxPendingFramesPerClient));
    config->tcpMaxPendingBytesPerClient = static_cast<std::size_t>(
        envUInt64("SHAREPANEL_WEB_TCP_MAX_PENDING_BYTES", config->tcpMaxPendingBytesPerClient));
    config->heartbeatReplyEnabled =
        envString("SHAREPANEL_WEB_HEARTBEAT_REPLY",
                  config->heartbeatReplyEnabled ? QStringLiteral("1") : QStringLiteral("0")) ==
        QLatin1String("1");
    config->heartbeatReplySuffix =
        envString("SHAREPANEL_WEB_HEARTBEAT_SUFFIX", config->heartbeatReplySuffix);
    config->databasePath =
        envString("SHAREPANEL_WEB_DB", config->databasePath);
    config->groupAutoAssignGroupId =
        envString("SHAREPANEL_WEB_AUTO_GROUP_ID",
                  config->groupAutoAssignGroupId ? QStringLiteral("1") : QStringLiteral("0")) ==
        QLatin1String("1");
    config->groupAccount = envString("SHAREPANEL_WEB_GROUP", config->groupAccount);
    config->groupPassword =
        envString("SHAREPANEL_WEB_GROUP_PASSWORD", config->groupPassword);
    config->groupDisplayName =
        envString("SHAREPANEL_WEB_GROUP_NAME", config->groupDisplayName);
    config->gatewayGuid = envString("SHAREPANEL_WEB_GUID", config->gatewayGuid);
    config->gatewayName =
        envString("SHAREPANEL_WEB_GATEWAY_NAME", config->gatewayName);
    config->demoPeerGuid = envString("SHAREPANEL_WEB_PEER_GUID", config->demoPeerGuid);
    config->demoPeerName =
        envString("SHAREPANEL_WEB_PEER_NAME", config->demoPeerName);
    config->incomingDirectory =
        QDir::cleanPath(envString("SHAREPANEL_WEB_INCOMING", config->incomingDirectory));
    config->outgoingDirectory =
        QDir::cleanPath(envString("SHAREPANEL_WEB_OUTGOING", config->outgoingDirectory));
    config->peerIncomingDirectory = QDir::cleanPath(
        envString("SHAREPANEL_WEB_PEER_INCOMING", config->peerIncomingDirectory));
    config->peerOutgoingDirectory = QDir::cleanPath(
        envString("SHAREPANEL_WEB_PEER_OUTGOING", config->peerOutgoingDirectory));
    config->peerRoot = QDir::cleanPath(
        envString("SHAREPANEL_WEB_PEER_ROOT", config->peerRoot));
    config->peerIncomingDirectory = config->peerRoot;
    config->peerOutgoingDirectory = config->peerRoot;
    config->fileChunkSize = static_cast<quint32>(
        envUInt64("SHAREPANEL_WEB_FILE_CHUNK", config->fileChunkSize));
    config->fileOverwrite =
        envString("SHAREPANEL_WEB_FILE_OVERWRITE",
                  config->fileOverwrite ? QStringLiteral("1") : QStringLiteral("0")) ==
        QLatin1String("1");
    config->fileResume =
        envString("SHAREPANEL_WEB_FILE_RESUME",
                  config->fileResume ? QStringLiteral("1") : QStringLiteral("0")) ==
        QLatin1String("1");
    config->uploadChunkSize =
        envUInt64("SHAREPANEL_WEB_UPLOAD_CHUNK", config->uploadChunkSize);
    config->clientHeartbeatEnabled =
        envString("SHAREPANEL_WEB_CLIENT_HEARTBEAT",
                  config->clientHeartbeatEnabled ? QStringLiteral("1") : QStringLiteral("0")) ==
        QLatin1String("1");
    config->clientHeartbeatIntervalMs = static_cast<int>(
        envUInt64("SHAREPANEL_WEB_CLIENT_HEARTBEAT_INTERVAL", config->clientHeartbeatIntervalMs));
    config->clientHeartbeatTimeoutMultiplier = static_cast<int>(envUInt64(
        "SHAREPANEL_WEB_CLIENT_HEARTBEAT_MULTIPLIER", config->clientHeartbeatTimeoutMultiplier));
    config->clientHeartbeatPayload =
        envString("SHAREPANEL_WEB_CLIENT_HEARTBEAT_PAYLOAD", config->clientHeartbeatPayload);
    config->clientHeartbeatReplySuffix = envString(
        "SHAREPANEL_WEB_CLIENT_HEARTBEAT_SUFFIX", config->clientHeartbeatReplySuffix);
    config->htmlPath = envString("SHAREPANEL_WEB_HTML", config->htmlPath);
}

QJsonObject configToJson(const WebGatewayConfig& config, bool includeSecrets) {
    QJsonObject object;
    object[QStringLiteral("httpHost")] = config.httpHost;
    object[QStringLiteral("httpPort")] = static_cast<int>(config.httpPort);
    object[QStringLiteral("tcpHost")] = config.tcpHost;
    object[QStringLiteral("tcpPort")] = static_cast<int>(config.tcpPort);
    object[QStringLiteral("tcpMaxClientCount")] = static_cast<int>(config.tcpMaxClientCount);
    object[QStringLiteral("tcpMaxFrameBytes")] = static_cast<qint64>(config.tcpMaxFrameBytes);
    object[QStringLiteral("tcpMaxPendingFramesPerClient")] =
        static_cast<qint64>(config.tcpMaxPendingFramesPerClient);
    object[QStringLiteral("tcpMaxPendingBytesPerClient")] =
        static_cast<qint64>(config.tcpMaxPendingBytesPerClient);
    object[QStringLiteral("heartbeatReplyEnabled")] = config.heartbeatReplyEnabled;
    object[QStringLiteral("heartbeatReplySuffix")] = config.heartbeatReplySuffix;
    object[QStringLiteral("databasePath")] = config.databasePath;
    object[QStringLiteral("groupAutoAssignGroupId")] = config.groupAutoAssignGroupId;
    object[QStringLiteral("groupAccount")] = config.groupAccount;
    object[QStringLiteral("groupDisplayName")] = config.groupDisplayName;
    object[QStringLiteral("gatewayGuid")] = config.gatewayGuid;
    object[QStringLiteral("gatewayName")] = config.gatewayName;
    object[QStringLiteral("demoPeerGuid")] = config.demoPeerGuid;
    object[QStringLiteral("demoPeerName")] = config.demoPeerName;
    object[QStringLiteral("incomingDirectory")] = config.incomingDirectory;
    object[QStringLiteral("outgoingDirectory")] = config.outgoingDirectory;
    object[QStringLiteral("peerIncomingDirectory")] = config.peerIncomingDirectory;
    object[QStringLiteral("peerOutgoingDirectory")] = config.peerOutgoingDirectory;
    object[QStringLiteral("peerRoot")] = config.peerRoot;
    object[QStringLiteral("fileChunkSize")] = static_cast<qint64>(config.fileChunkSize);
    object[QStringLiteral("fileOverwrite")] = config.fileOverwrite;
    object[QStringLiteral("fileResume")] = config.fileResume;
    object[QStringLiteral("uploadChunkSize")] = static_cast<qint64>(config.uploadChunkSize);
    object[QStringLiteral("clientHeartbeatEnabled")] = config.clientHeartbeatEnabled;
    object[QStringLiteral("clientHeartbeatIntervalMs")] = config.clientHeartbeatIntervalMs;
    object[QStringLiteral("clientHeartbeatTimeoutMultiplier")] =
        config.clientHeartbeatTimeoutMultiplier;
    object[QStringLiteral("clientHeartbeatPayload")] = config.clientHeartbeatPayload;
    object[QStringLiteral("clientHeartbeatReplySuffix")] = config.clientHeartbeatReplySuffix;
    object[QStringLiteral("htmlPath")] = config.htmlPath;
    if (includeSecrets) {
        object[QStringLiteral("groupPassword")] = config.groupPassword;
    }
    return object;
}

QJsonArray configSchema() {
    const WebGatewayConfig defaults;
    auto field = [](const QString& group, const QString& key, const QString& label,
                    const QString& type, const QJsonValue& defaultValue,
                    const QString& hint) {
        return QJsonObject{
            {QStringLiteral("group"), group},
            {QStringLiteral("key"), key},
            {QStringLiteral("label"), label},
            {QStringLiteral("type"), type},
            {QStringLiteral("default"), defaultValue},
            {QStringLiteral("restartRequired"), true},
            {QStringLiteral("hint"), hint}
        };
    };

    QJsonArray schema;
    schema.append(field(QStringLiteral("HTTP 与 TCP 服务"), QStringLiteral("httpHost"),
                        QStringLiteral("HTTP 监听地址"), QStringLiteral("string"),
                        defaults.httpHost,
                        QStringLiteral("0.0.0.0 监听所有网卡；公网请加 HTTPS/认证代理或 VPN")));
    schema.append(field(QStringLiteral("HTTP 与 TCP 服务"), QStringLiteral("httpPort"),
                        QStringLiteral("HTTP 端口"), QStringLiteral("port"),
                        static_cast<int>(defaults.httpPort), QStringLiteral("浏览器访问端口")));
    schema.append(field(QStringLiteral("HTTP 与 TCP 服务"), QStringLiteral("tcpPort"),
                        QStringLiteral("分组 TCP 端口"), QStringLiteral("port"),
                        static_cast<int>(defaults.tcpPort), QStringLiteral("服务端与内置客户端共同使用")));
    schema.append(field(QStringLiteral("HTTP 与 TCP 服务"), QStringLiteral("tcpHost"),
                        QStringLiteral("客户端连接服务器地址"), QStringLiteral("string"),
                        defaults.tcpHost, QStringLiteral("内置网关与演示对端连接该地址的 TCP 端口")));
    schema.append(field(QStringLiteral("HTTP 与 TCP 服务"), QStringLiteral("tcpMaxClientCount"),
                        QStringLiteral("最大客户端数"), QStringLiteral("int"),
                        static_cast<int>(defaults.tcpMaxClientCount), QStringLiteral("范围 1-35")));
    schema.append(field(QStringLiteral("HTTP 与 TCP 服务"), QStringLiteral("tcpMaxFrameBytes"),
                        QStringLiteral("TCP 单帧上限（字节）"), QStringLiteral("bytes"),
                        static_cast<qint64>(defaults.tcpMaxFrameBytes), QStringLiteral("范围 1 KiB-256 MiB")));
    schema.append(field(QStringLiteral("HTTP 与 TCP 服务"), QStringLiteral("tcpMaxPendingFramesPerClient"),
                        QStringLiteral("单客户端待发帧上限"), QStringLiteral("int"),
                        static_cast<qint64>(defaults.tcpMaxPendingFramesPerClient), QStringLiteral("范围 1-1048576")));
    schema.append(field(QStringLiteral("HTTP 与 TCP 服务"), QStringLiteral("tcpMaxPendingBytesPerClient"),
                        QStringLiteral("单客户端待发字节上限"), QStringLiteral("bytes"),
                        static_cast<qint64>(defaults.tcpMaxPendingBytesPerClient), QStringLiteral("范围 1 KiB-1 GiB")));
    schema.append(field(QStringLiteral("HTTP 与 TCP 服务"), QStringLiteral("heartbeatReplyEnabled"),
                        QStringLiteral("回复心跳"), QStringLiteral("bool"),
                        defaults.heartbeatReplyEnabled, QStringLiteral("服务端是否回复心跳包")));
    schema.append(field(QStringLiteral("HTTP 与 TCP 服务"), QStringLiteral("heartbeatReplySuffix"),
                        QStringLiteral("心跳回复后缀"), QStringLiteral("string"),
                        defaults.heartbeatReplySuffix, QStringLiteral("默认 !!")));

    schema.append(field(QStringLiteral("分组身份与数据库"), QStringLiteral("groupAccount"),
                        QStringLiteral("分组账号"), QStringLiteral("string"),
                        defaults.groupAccount, QStringLiteral("客户端接入分组的账号")));
    schema.append(field(QStringLiteral("分组身份与数据库"), QStringLiteral("groupPassword"),
                        QStringLiteral("分组密码"), QStringLiteral("password"),
                        QString(), QStringLiteral("留空表示保持不变；密码不会被页面回显")));
    schema.append(field(QStringLiteral("分组身份与数据库"), QStringLiteral("groupDisplayName"),
                        QStringLiteral("分组显示名称"), QStringLiteral("string"),
                        defaults.groupDisplayName, QStringLiteral("首次创建分组时使用")));
    schema.append(field(QStringLiteral("分组身份与数据库"), QStringLiteral("gatewayGuid"),
                        QStringLiteral("网关 GUID"), QStringLiteral("string"),
                        defaults.gatewayGuid, QStringLiteral("Web 网关在分组中的身份")));
    schema.append(field(QStringLiteral("分组身份与数据库"), QStringLiteral("gatewayName"),
                        QStringLiteral("网关显示名称"), QStringLiteral("string"),
                        defaults.gatewayName, QStringLiteral("在线客户端列表显示名称")));
    schema.append(field(QStringLiteral("分组身份与数据库"), QStringLiteral("demoPeerGuid"),
                        QStringLiteral("演示对端 GUID"), QStringLiteral("string"),
                        defaults.demoPeerGuid, QStringLiteral("内置演示对端身份")));
    schema.append(field(QStringLiteral("分组身份与数据库"), QStringLiteral("demoPeerName"),
                        QStringLiteral("演示对端名称"), QStringLiteral("string"),
                        defaults.demoPeerName, QStringLiteral("内置演示对端显示名称")));
    schema.append(field(QStringLiteral("分组身份与数据库"), QStringLiteral("groupAutoAssignGroupId"),
                        QStringLiteral("自动分配 groupId"), QStringLiteral("bool"),
                        defaults.groupAutoAssignGroupId, QStringLiteral("首次建组时自动分配")));
    schema.append(field(QStringLiteral("分组身份与数据库"), QStringLiteral("databasePath"),
                        QStringLiteral("分组数据库路径"), QStringLiteral("string"),
                        defaults.databasePath, QStringLiteral("保存凭据派生结果与成员信息")));

    schema.append(field(QStringLiteral("目录与文件传输"), QStringLiteral("incomingDirectory"),
                        QStringLiteral("网关接收目录"), QStringLiteral("string"),
                        defaults.incomingDirectory, QStringLiteral("拉取与上传文件落盘位置")));
    schema.append(field(QStringLiteral("目录与文件传输"), QStringLiteral("outgoingDirectory"),
                        QStringLiteral("网关发送目录"), QStringLiteral("string"),
                        defaults.outgoingDirectory, QStringLiteral("网关本地文件推送源目录")));
    schema.append(field(QStringLiteral("目录与文件传输"), QStringLiteral("peerRoot"),
                        QStringLiteral("客户端本地文件根目录"), QStringLiteral("string"),
                        defaults.peerRoot,
                        QStringLiteral("每个客户端统一的文件根目录；推送写入与拉取读取都基于该目录")));
    schema.append(field(QStringLiteral("目录与文件传输"), QStringLiteral("fileChunkSize"),
                        QStringLiteral("SDK 文件分块大小（字节）"), QStringLiteral("bytes"),
                        static_cast<qint64>(defaults.fileChunkSize), QStringLiteral("范围 4 KiB-16 MiB")));
    schema.append(field(QStringLiteral("目录与文件传输"), QStringLiteral("fileOverwrite"),
                        QStringLiteral("允许覆盖"), QStringLiteral("bool"),
                        defaults.fileOverwrite, QStringLiteral("文件传输服务是否覆盖同名文件")));
    schema.append(field(QStringLiteral("目录与文件传输"), QStringLiteral("fileResume"),
                        QStringLiteral("允许续传"), QStringLiteral("bool"),
                        defaults.fileResume, QStringLiteral("文件传输服务是否续传未完成文件")));
    schema.append(field(QStringLiteral("目录与文件传输"), QStringLiteral("uploadChunkSize"),
                        QStringLiteral("浏览器上传分片大小（字节）"), QStringLiteral("bytes"),
                        static_cast<qint64>(defaults.uploadChunkSize), QStringLiteral("范围 64 KiB-64 MiB")));

    schema.append(field(QStringLiteral("客户端心跳"), QStringLiteral("clientHeartbeatEnabled"),
                        QStringLiteral("启用客户端心跳"), QStringLiteral("bool"),
                        defaults.clientHeartbeatEnabled, QStringLiteral("内置网关与演示对端使用")));
    schema.append(field(QStringLiteral("客户端心跳"), QStringLiteral("clientHeartbeatIntervalMs"),
                        QStringLiteral("心跳间隔（毫秒）"), QStringLiteral("int"),
                        defaults.clientHeartbeatIntervalMs, QStringLiteral("最小 15000")));
    schema.append(field(QStringLiteral("客户端心跳"), QStringLiteral("clientHeartbeatTimeoutMultiplier"),
                        QStringLiteral("超时倍数"), QStringLiteral("int"),
                        defaults.clientHeartbeatTimeoutMultiplier, QStringLiteral("范围 1-20")));
    schema.append(field(QStringLiteral("客户端心跳"), QStringLiteral("clientHeartbeatPayload"),
                        QStringLiteral("心跳负载"), QStringLiteral("string"),
                        defaults.clientHeartbeatPayload, QStringLiteral("可选自定义负载")));
    schema.append(field(QStringLiteral("客户端心跳"), QStringLiteral("clientHeartbeatReplySuffix"),
                        QStringLiteral("客户端心跳后缀"), QStringLiteral("string"),
                        defaults.clientHeartbeatReplySuffix, QStringLiteral("默认 !!")));

    schema.append(field(QStringLiteral("页面"), QStringLiteral("htmlPath"),
                        QStringLiteral("页面文件路径"), QStringLiteral("string"),
                        QStringLiteral("<程序目录>/file_transfer_console.html"),
                        QStringLiteral("修改错误会导致页面无法加载")));
    return schema;
}

bool applyConfigPatch(const QJsonObject& body, WebGatewayConfig* config, QString* error) {
    auto fail = [error](const QString& message) {
        *error = message;
        return false;
    };
    quint64 number = 0;
    int intValue = 0;
    bool boolValue = false;

    if (!readStringField(body, QStringLiteral("httpHost"), &config->httpHost)) {
        return fail(QStringLiteral("httpHost 必须是字符串"));
    }
    if (!readUIntField(body, QStringLiteral("httpPort"), 1, 65535, &number)) {
        return fail(QStringLiteral("httpPort 必须是 1-65535"));
    }
    config->httpPort = static_cast<quint16>(number);
    if (!readStringField(body, QStringLiteral("tcpHost"), &config->tcpHost)) {
        return fail(QStringLiteral("tcpHost 必须是字符串"));
    }
    if (!readUIntField(body, QStringLiteral("tcpPort"), 1, 65535, &number)) {
        return fail(QStringLiteral("tcpPort 必须是 1-65535"));
    }
    config->tcpPort = static_cast<quint16>(number);
    if (!readUIntField(body, QStringLiteral("tcpMaxClientCount"), 1, 35, &number)) {
        return fail(QStringLiteral("tcpMaxClientCount 必须是 1-35"));
    }
    config->tcpMaxClientCount = static_cast<std::size_t>(number);
    if (!readUIntField(body, QStringLiteral("tcpMaxFrameBytes"), 1024, 256ull * 1024ull * 1024ull, &number)) {
        return fail(QStringLiteral("tcpMaxFrameBytes 必须是 1 KiB-256 MiB"));
    }
    config->tcpMaxFrameBytes = static_cast<quint32>(number);
    if (!readUIntField(body, QStringLiteral("tcpMaxPendingFramesPerClient"), 1, 1048576, &number)) {
        return fail(QStringLiteral("tcpMaxPendingFramesPerClient 必须是 1-1048576"));
    }
    config->tcpMaxPendingFramesPerClient = static_cast<std::size_t>(number);
    if (!readUIntField(body, QStringLiteral("tcpMaxPendingBytesPerClient"),
                       1024, 1024ull * 1024ull * 1024ull, &number)) {
        return fail(QStringLiteral("tcpMaxPendingBytesPerClient 必须是 1 KiB-1 GiB"));
    }
    config->tcpMaxPendingBytesPerClient = static_cast<std::size_t>(number);
    if (!readBoolField(body, QStringLiteral("heartbeatReplyEnabled"), &boolValue)) {
        return fail(QStringLiteral("heartbeatReplyEnabled 必须是布尔值"));
    }
    config->heartbeatReplyEnabled = boolValue;
    if (!readStringField(body, QStringLiteral("heartbeatReplySuffix"), &config->heartbeatReplySuffix)) {
        return fail(QStringLiteral("heartbeatReplySuffix 必须是字符串"));
    }

    if (!readStringField(body, QStringLiteral("databasePath"), &config->databasePath)) {
        return fail(QStringLiteral("databasePath 必须是字符串"));
    }
    if (!readBoolField(body, QStringLiteral("groupAutoAssignGroupId"), &boolValue)) {
        return fail(QStringLiteral("groupAutoAssignGroupId 必须是布尔值"));
    }
    config->groupAutoAssignGroupId = boolValue;
    if (!readStringField(body, QStringLiteral("groupAccount"), &config->groupAccount)) {
        return fail(QStringLiteral("groupAccount 必须是字符串"));
    }
    if (body.contains(QStringLiteral("groupPassword"))) {
        if (!body.value(QStringLiteral("groupPassword")).isString()) {
            return fail(QStringLiteral("groupPassword 必须是字符串"));
        }
        const QString password = body.value(QStringLiteral("groupPassword")).toString();
        if (!password.isEmpty()) {
            config->groupPassword = password;
        }
    }
    if (!readStringField(body, QStringLiteral("groupDisplayName"), &config->groupDisplayName) ||
        !readStringField(body, QStringLiteral("gatewayGuid"), &config->gatewayGuid) ||
        !readStringField(body, QStringLiteral("gatewayName"), &config->gatewayName) ||
        !readStringField(body, QStringLiteral("demoPeerGuid"), &config->demoPeerGuid) ||
        !readStringField(body, QStringLiteral("demoPeerName"), &config->demoPeerName)) {
        return fail(QStringLiteral("分组身份字段必须是字符串"));
    }

    if (!readStringField(body, QStringLiteral("incomingDirectory"), &config->incomingDirectory) ||
        !readStringField(body, QStringLiteral("outgoingDirectory"), &config->outgoingDirectory) ||
        !readStringField(body, QStringLiteral("peerIncomingDirectory"), &config->peerIncomingDirectory) ||
        !readStringField(body, QStringLiteral("peerOutgoingDirectory"), &config->peerOutgoingDirectory) ||
        !readStringField(body, QStringLiteral("peerRoot"), &config->peerRoot)) {
        return fail(QStringLiteral("目录字段必须是字符串"));
    }
    if (!config->peerRoot.isEmpty()) {
        config->peerIncomingDirectory = config->peerRoot;
        config->peerOutgoingDirectory = config->peerRoot;
    }
    if (!readUIntField(body, QStringLiteral("fileChunkSize"), 4096, 16ull * 1024ull * 1024ull, &number)) {
        return fail(QStringLiteral("fileChunkSize 必须是 4 KiB-16 MiB"));
    }
    config->fileChunkSize = static_cast<quint32>(number);
    if (!readBoolField(body, QStringLiteral("fileOverwrite"), &boolValue)) {
        return fail(QStringLiteral("fileOverwrite 必须是布尔值"));
    }
    config->fileOverwrite = boolValue;
    if (!readBoolField(body, QStringLiteral("fileResume"), &boolValue)) {
        return fail(QStringLiteral("fileResume 必须是布尔值"));
    }
    config->fileResume = boolValue;
    if (!readUIntField(body, QStringLiteral("uploadChunkSize"), 64ull * 1024ull,
                       64ull * 1024ull * 1024ull, &number)) {
        return fail(QStringLiteral("uploadChunkSize 必须是 64 KiB-64 MiB"));
    }
    config->uploadChunkSize = number;

    if (!readBoolField(body, QStringLiteral("clientHeartbeatEnabled"), &boolValue)) {
        return fail(QStringLiteral("clientHeartbeatEnabled 必须是布尔值"));
    }
    config->clientHeartbeatEnabled = boolValue;
    if (!readIntField(body, QStringLiteral("clientHeartbeatIntervalMs"), 15000, 3600000, &intValue)) {
        return fail(QStringLiteral("clientHeartbeatIntervalMs 必须不小于 15000"));
    }
    config->clientHeartbeatIntervalMs = intValue;
    if (!readIntField(body, QStringLiteral("clientHeartbeatTimeoutMultiplier"), 1, 20, &intValue)) {
        return fail(QStringLiteral("clientHeartbeatTimeoutMultiplier 必须是 1-20"));
    }
    config->clientHeartbeatTimeoutMultiplier = intValue;
    if (!readStringField(body, QStringLiteral("clientHeartbeatPayload"), &config->clientHeartbeatPayload) ||
        !readStringField(body, QStringLiteral("clientHeartbeatReplySuffix"),
                         &config->clientHeartbeatReplySuffix)) {
        return fail(QStringLiteral("客户端心跳字符串字段格式错误"));
    }
    if (!readStringField(body, QStringLiteral("htmlPath"), &config->htmlPath)) {
        return fail(QStringLiteral("htmlPath 必须是字符串"));
    }

    if (config->httpHost.isEmpty()) {
        config->httpHost = QStringLiteral("0.0.0.0");
    }
    if (config->groupAccount.isEmpty() || config->gatewayGuid.isEmpty() ||
        config->demoPeerGuid.isEmpty() || config->databasePath.isEmpty() ||
        config->incomingDirectory.isEmpty() || config->outgoingDirectory.isEmpty() ||
        config->peerIncomingDirectory.isEmpty() || config->peerOutgoingDirectory.isEmpty() ||
        config->peerRoot.isEmpty()) {
        return fail(QStringLiteral("账号、GUID、数据库路径与目录不能为空"));
    }
    return true;
}

WebGatewayConfig loadConfig(const QString& path, QString* error) {
    WebGatewayConfig config;
    config.configPath = path;
    applyEnvironment(&config);
    if (config.htmlPath.isEmpty()) {
        config.htmlPath = QDir(QCoreApplication::applicationDirPath())
                              .filePath(QStringLiteral("file_transfer_console.html"));
    }

    QFile file(path);
    if (!file.exists()) {
        return config;
    }
    if (!file.open(QIODevice::ReadOnly)) {
        *error = QStringLiteral("读取配置失败：%1").arg(file.errorString());
        return config;
    }
    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(file.readAll(), &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
        *error = QStringLiteral("配置文件格式错误：%1").arg(parseError.errorString());
        return config;
    }
    QString patchError;
    if (!applyConfigPatch(document.object(), &config, &patchError)) {
        *error = QStringLiteral("配置项无效：%1").arg(patchError);
    }
    config.configPath = path;
    return config;
}

bool saveConfig(const QString& path, const WebGatewayConfig& config, QString* error) {
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly)) {
        *error = QStringLiteral("写入配置失败：%1").arg(file.errorString());
        return false;
    }
    QJsonObject document = configToJson(config, true);
    document[QStringLiteral("configVersion")] = 1;
    file.write(QJsonDocument(document).toJson(QJsonDocument::Indented));
    if (!file.commit()) {
        *error = QStringLiteral("保存配置失败：%1").arg(file.errorString());
        return false;
    }
    return true;
}

class TransferWebGateway final : public QTcpServer {
public:
    void configure(GroupAdminHandle admin,
                   std::shared_ptr<FileTransferService> fileService,
                   const QString& groupAccount,
                   const QString& gatewayGuid,
                   const QString& demoPeerGuid,
                   const QString& incomingDirectory,
                   const QString& outgoingDirectory,
                   const QString& htmlPath,
                   const WebGatewayConfig& config) {
        admin_ = std::move(admin);
        fileService_ = std::move(fileService);
        config_ = config;
        groupAccount_ = groupAccount;
        gatewayGuid_ = gatewayGuid;
        demoPeerGuid_ = demoPeerGuid;
        incomingDirectory_ = incomingDirectory;
        outgoingDirectory_ = outgoingDirectory;
        htmlPath_ = htmlPath;
        appendLog(QStringLiteral("info"), QStringLiteral("gateway"),
                  QStringLiteral("Web 控制台已配置，incoming=%1 outgoing=%2")
                      .arg(incomingDirectory, outgoingDirectory));
    }

    FileTransferEventHandler eventHandler() {
        return [this](const FileTransferEvent& event) { updateTaskFromEvent(event); };
    }

    void updateTaskFromEvent(const FileTransferEvent& event) {
        const QString id = QString::fromStdString(event.transferId);
        std::shared_ptr<TransferTask> task;
        QString finishedTempPath;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const auto it = tasks_.find(id);
            if (it == tasks_.end()) {
                return;
            }
            task = it->second;
            const qint64 now = QDateTime::currentMSecsSinceEpoch();
            switch (event.type) {
            case EventType::Started:
                task->status = QStringLiteral("transferring");
                task->total = static_cast<qint64>(event.totalSize);
                if (task->startedMs == 0) {
                    task->startedMs = now;
                }
                break;
            case EventType::Progress:
                task->status = QStringLiteral("transferring");
                task->total = static_cast<qint64>(event.totalSize);
                task->transferred = static_cast<qint64>(event.transferredBytes);
                task->speedBps = calculateSpeed(*task, now);
                break;
            case EventType::Completed:
                task->status = QStringLiteral("completed");
                task->total = static_cast<qint64>(event.totalSize);
                task->transferred = task->total;
                task->finishedMs = now;
                task->speedBps = calculateSpeed(*task, now);
                if (task->direction == QLatin1String("push") &&
                    !task->tempPath.isEmpty()) {
                    finishedTempPath = task->tempPath;
                    task->tempPath.clear();
                }
                appendLog(QStringLiteral("info"), QStringLiteral("transfer"),
                          QStringLiteral("%1 完成：%2 (%3 B)")
                              .arg(task->direction, task->remotePath,
                                   QString::number(task->total)));
                break;
            case EventType::Failed:
            case EventType::Cancelled:
                task->status = event.type == EventType::Cancelled
                                   ? QStringLiteral("cancelled")
                                   : QStringLiteral("failed");
                task->error = QString::fromStdString(
                    std::string(errorCodeName(event.error)) + ": " + event.message);
                task->finishedMs = now;
                if (task->direction == QLatin1String("push") &&
                    !task->tempPath.isEmpty()) {
                    finishedTempPath = task->tempPath;
                    task->tempPath.clear();
                }
                appendLog(QStringLiteral("warn"), QStringLiteral("transfer"),
                          QStringLiteral("%1 失败：%2 - %3")
                              .arg(task->direction, task->remotePath, task->error));
                break;
            }
        }
        if (!finishedTempPath.isEmpty()) {
            QFile::remove(finishedTempPath);
        }
    }

    QString beginPush(const QString& targetGuid,
                      const QString& remotePath,
                      qint64 size,
                      QString* error) {
        if (!isTargetKnown(targetGuid)) {
            *error = QStringLiteral("目标客户端不在线或不属于当前分组");
            return {};
        }
        const QString id = makeId();
        const QString tempPath = QDir(tempDirectory()).filePath(id + QStringLiteral(".upload"));
        auto task = std::make_shared<TransferTask>();
        task->id = id;
        task->direction = QStringLiteral("push");
        task->targetGuid = targetGuid;
        task->remotePath = remotePath;
        task->status = QStringLiteral("uploading");
        task->total = size;
        task->tempPath = tempPath;
        task->createdMs = QDateTime::currentMSecsSinceEpoch();
        task->startedMs = task->createdMs;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            tasks_[id] = task;
        }
        return id;
    }

    QString finishPush(const QString& taskId) {
        std::shared_ptr<TransferTask> task;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const auto it = tasks_.find(taskId);
            if (it == tasks_.end()) {
                return {};
            }
            task = it->second;
        }
        std::string transferId;
        const auto result = fileService_->pushFile(
            task->targetGuid.toStdString(),
            task->tempPath.toStdString(),
            task->remotePath.toStdString(),
            &transferId);
        if (!result.ok()) {
            updateExplicitFailure(taskId,
                                  QString::fromStdString(result.message));
            return taskId;
        }
        const QString protocolId = QString::fromStdString(transferId);
        std::lock_guard<std::mutex> lock(mutex_);
        tasks_.erase(taskId);
        task->id = protocolId;
        tasks_[protocolId] = task;
        return protocolId;
    }

    QString startPull(const QString& targetGuid,
                      const QString& sourcePath,
                      const QString& localName,
                      QString* error) {
        if (!isTargetKnown(targetGuid)) {
            *error = QStringLiteral("目标客户端不在线或不属于当前分组");
            return {};
        }
        const QString destination = QDir(incomingDirectory_).filePath(localName);
        if (!QDir().mkpath(QFileInfo(destination).absolutePath())) {
            *error = QStringLiteral("无法创建本地接收目录");
            return {};
        }
        std::string transferId;
        const auto result = fileService_->pullFile(
            targetGuid.toStdString(),
            sourcePath.toStdString(),
            destination.toStdString(),
            &transferId);
        if (!result.ok()) {
            *error = QString::fromStdString(result.message);
            return {};
        }
        auto task = std::make_shared<TransferTask>();
        task->id = QString::fromStdString(transferId);
        task->direction = QStringLiteral("pull");
        task->targetGuid = targetGuid;
        task->remotePath = sourcePath;
        task->localPath = destination;
        task->createdMs = QDateTime::currentMSecsSinceEpoch();
        task->startedMs = task->createdMs;
        std::lock_guard<std::mutex> lock(mutex_);
        tasks_[task->id] = task;
        appendLog(QStringLiteral("info"), QStringLiteral("transfer"),
                  QStringLiteral("拉取 %1/%2 -> %3")
                      .arg(targetGuid, sourcePath, localName));
        return task->id;
    }

    void cancelTask(const QString& id) {
        std::shared_ptr<TransferTask> task;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const auto it = tasks_.find(id);
            if (it == tasks_.end()) {
                return;
            }
            task = it->second;
        }
        fileService_->cancel(id.toStdString(), QStringLiteral("cancelled from web console").toStdString());
        appendLog(QStringLiteral("warn"), QStringLiteral("transfer"),
                  QStringLiteral("取消任务 %1").arg(id));
    }

protected:
    void incomingConnection(qintptr socketDescriptor) override {
        auto* socket = new QTcpSocket(this);
        socket->setSocketDescriptor(socketDescriptor);
        ConnectionPtr state(new HttpConnection(socket));
        connections_.insert(socket, state);

        QObject::connect(socket, &QTcpSocket::readyRead, socket,
                         [this, state]() { handleReadyRead(state); });
        QObject::connect(socket, &QTcpSocket::disconnected, socket,
                         [this, socket]() { connections_.remove(socket); socket->deleteLater(); });
    }

private:
    static double calculateSpeed(const TransferTask& task, qint64 now) {
        const qint64 elapsed = task.startedMs > 0 ? now - task.startedMs : 0;
        if (elapsed <= 0) {
            return 0.0;
        }
        return static_cast<double>(task.transferred) * 1000.0 / static_cast<double>(elapsed);
    }

    static QString makeId() {
        return QString::fromLatin1(QUuid::createUuid().toRfc4122().toHex());
    }

    static QString tempDirectory() {
        const QString path = QDir(QDir::tempPath()).filePath(QStringLiteral("sharepanel-web-uploads"));
        QDir().mkpath(path);
        return path;
    }

    void appendLog(const QString& level, const QString& scope, const QString& message) {
        std::lock_guard<std::mutex> lock(logsMutex_);
        LogEntry entry;
        entry.seq = ++logSequence_;
        entry.time = QDateTime::currentDateTime().toString(Qt::ISODateWithMs);
        entry.level = level;
        entry.scope = scope;
        entry.message = message;
        logs_.push_back(std::move(entry));
        while (logs_.size() > 600) {
            logs_.pop_front();
        }
    }

    QString rootDirectory(const QString& root) const {
        if (root == QLatin1String("outgoing")) {
            return QDir(outgoingDirectory_).absolutePath();
        }
        return QDir(incomingDirectory_).absolutePath();
    }

    QString resolveDirPath(const QString& root, const QString& relative,
                           QString* error) const {
        const QString base = rootDirectory(root);
        if (relative.trimmed().isEmpty() || relative == QLatin1String(".")) {
            return base;
        }
        const QString clean = sanitizeRelativePath(relative);
        if (clean.isEmpty()) {
            if (error) {
                *error = QStringLiteral("unsafe path");
            }
            return {};
        }
        const QString absolute = QDir::cleanPath(QDir(base).absoluteFilePath(clean));
        const QString relativeResult = QDir(base).relativeFilePath(absolute);
        if (QDir::isAbsolutePath(relativeResult) ||
            relativeResult == QLatin1String("..") ||
            relativeResult.startsWith(QLatin1String("../"))) {
            if (error) {
                *error = QStringLiteral("path escapes root");
            }
            return {};
        }
        return absolute;
    }

    QString resolveFilePath(const QString& root, const QString& relative,
                            QString* error) const {
        const QString clean = sanitizeRelativePath(relative);
        if (clean.isEmpty()) {
            if (error) {
                *error = QStringLiteral("unsafe path");
            }
            return {};
        }
        const QString base = rootDirectory(root);
        const QString absolute = QDir::cleanPath(QDir(base).absoluteFilePath(clean));
        const QString relativeResult = QDir(base).relativeFilePath(absolute);
        if (QDir::isAbsolutePath(relativeResult) ||
            relativeResult == QLatin1String("..") ||
            relativeResult.startsWith(QLatin1String("../"))) {
            if (error) {
                *error = QStringLiteral("path escapes root");
            }
            return {};
        }
        return absolute;
    }

    static bool isTextName(const QString& name) {
        static const QSet<QString> suffixes{
            QStringLiteral("txt"), QStringLiteral("log"), QStringLiteral("md"),
            QStringLiteral("csv"), QStringLiteral("json"), QStringLiteral("xml"),
            QStringLiteral("html"), QStringLiteral("htm"), QStringLiteral("css"),
            QStringLiteral("js"), QStringLiteral("cpp"), QStringLiteral("h"),
            QStringLiteral("hpp"), QStringLiteral("ini"), QStringLiteral("yaml"),
            QStringLiteral("yml")};
        return suffixes.contains(QFileInfo(name).suffix().toLower());
    }

    static bool isExecutableName(const QString& name) {
        static const QSet<QString> suffixes{
            QStringLiteral("exe"), QStringLiteral("com"), QStringLiteral("msi"),
            QStringLiteral("bat"), QStringLiteral("cmd"), QStringLiteral("ps1"),
            QStringLiteral("sh"), QStringLiteral("bash"), QStringLiteral("zsh"),
            QStringLiteral("py"), QStringLiteral("js"), QStringLiteral("mjs"),
            QStringLiteral("cjs"), QStringLiteral("jsx"), QStringLiteral("ts"),
            QStringLiteral("tsx"), QStringLiteral("vbs"), QStringLiteral("hta"),
            QStringLiteral("jar"), QStringLiteral("apk"), QStringLiteral("app"),
            QStringLiteral("deb"), QStringLiteral("rpm"), QStringLiteral("scr"),
            QStringLiteral("dll"), QStringLiteral("so"), QStringLiteral("dylib"),
            QStringLiteral("svg"), QStringLiteral("html"), QStringLiteral("htm"),
            QStringLiteral("php"), QStringLiteral("cgi"), QStringLiteral("pl"),
            QStringLiteral("rb"), QStringLiteral("lua")};
        return suffixes.contains(QFileInfo(name).suffix().toLower());
    }

    static QString contentTypeFor(const QString& name) {
        if (isExecutableName(name)) {
            return QStringLiteral("application/octet-stream");
        }
        const QString suffix = QFileInfo(name).suffix().toLower();
        if (suffix == QLatin1String("png")) return QStringLiteral("image/png");
        if (suffix == QLatin1String("jpg") || suffix == QLatin1String("jpeg")) return QStringLiteral("image/jpeg");
        if (suffix == QLatin1String("gif")) return QStringLiteral("image/gif");
        if (suffix == QLatin1String("webp")) return QStringLiteral("image/webp");
        if (suffix == QLatin1String("svg")) return QStringLiteral("image/svg+xml");
        if (isTextName(name)) return QStringLiteral("text/plain; charset=utf-8");
        return QStringLiteral("application/octet-stream");
    }

    QJsonObject treeJson(const QString& root, const QString& relative) const {
        QString error;
        const QString directory = resolveDirPath(root, relative, &error);
        if (!error.isEmpty()) {
            return QJsonObject{{QStringLiteral("ok"), false},
                               {QStringLiteral("error"), error}};
        }
        QDir dir(directory);
        if (!dir.exists()) {
            return QJsonObject{{QStringLiteral("ok"), false},
                               {QStringLiteral("error"), QStringLiteral("directory not found")}};
        }
        dir.setFilter(QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot);
        dir.setSorting(QDir::DirsFirst | QDir::Name);
        QJsonArray entries;
        for (const QFileInfo& info : dir.entryInfoList()) {
            if (info.fileName().endsWith(QLatin1String(".part"))) {
                continue;
            }
            QJsonObject item;
            item.insert(QStringLiteral("name"), info.fileName());
            item.insert(QStringLiteral("dir"), info.isDir());
            item.insert(QStringLiteral("size"), static_cast<qint64>(info.size()));
            item.insert(QStringLiteral("mtime"), info.lastModified().toMSecsSinceEpoch());
            entries.append(item);
        }
        return QJsonObject{{QStringLiteral("ok"), true},
                           {QStringLiteral("root"), root},
                           {QStringLiteral("path"), relative.trimmed().isEmpty() ? QStringLiteral(".") : relative},
                           {QStringLiteral("entries"), entries}};
    }

    QJsonObject peerTreeResultJson(const sdk::Result& result,
                                   const std::vector<FileListEntry>& entries,
                                   const QString& guid,
                                   const QString& clean,
                                   const QString& root) const {
        if (!result.ok()) {
            const QString message = result.message.empty()
                                        ? QStringLiteral("读取客户端目录失败")
                                        : QString::fromStdString(result.message);
            return QJsonObject{{QStringLiteral("ok"), false},
                               {QStringLiteral("error"), message}};
        }
        QJsonArray items;
        for (const FileListEntry& entry : entries) {
            if (entry.path.find(".part") != std::string::npos) {
                continue;
            }
            QJsonObject item;
            item.insert(QStringLiteral("name"), QString::fromStdString(entry.path));
            item.insert(QStringLiteral("dir"), entry.directory);
            item.insert(QStringLiteral("size"), static_cast<qint64>(entry.size));
            item.insert(QStringLiteral("mtime"), static_cast<qint64>(entry.mtimeMs));
            items.append(item);
        }
        return QJsonObject{{QStringLiteral("ok"), true},
                           {QStringLiteral("guid"), guid},
                           {QStringLiteral("root"), root},
                           {QStringLiteral("path"), clean.isEmpty() ? QStringLiteral(".") : clean},
                           {QStringLiteral("entries"), items}};
    }

    void peerTreeRequest(const ConnectionPtr& state, const QString& guid,
                         const QString& relative, const QString& rootName) {
        if (guid.isEmpty() || !isTargetKnown(guid)) {
            sendJson(state, QJsonObject{
                                {QStringLiteral("ok"), false},
                                {QStringLiteral("error"), QStringLiteral("客户端不在线或不存在")}});
            return;
        }
        const QString clean = relative.trimmed().isEmpty()
                                  ? QString()
                                  : sanitizeRelativePath(relative);
        if (!relative.trimmed().isEmpty() && clean.isEmpty()) {
            sendJson(state, QJsonObject{
                                {QStringLiteral("ok"), false},
                                {QStringLiteral("error"), QStringLiteral("非法目录路径")}});
            return;
        }
        if (!fileService_) {
            sendJson(state, QJsonObject{
                                {QStringLiteral("ok"), false},
                                {QStringLiteral("error"), QStringLiteral("文件服务未就绪")}});
            return;
        }

        const QString root = rootName == QLatin1String("incoming")
                                 ? QStringLiteral("incoming")
                                 : QStringLiteral("outgoing");
        std::string requestId;
        const auto result = fileService_->listDirectory(
            guid.toStdString(), clean.toStdString(), root == QLatin1String("incoming"),
            [this, state, guid, clean, root](const sdk::Result& result,
                                             const std::vector<FileListEntry>& entries,
                                             const std::string& id) {
                peerTreeRequests_.remove(QString::fromStdString(id));
                if (state->finished) {
                    return;
                }
                sendJson(state, peerTreeResultJson(result, entries, guid, clean, root));
            },
            &requestId);
        if (!result.ok()) {
            sendJson(state, peerTreeResultJson(result, {}, guid, clean, root));
            return;
        }
        peerTreeRequests_.insert(QString::fromStdString(requestId), state);
    }

    void peerChecksumRequest(const ConnectionPtr& state, const QString& guid,
                             const QString& relative, const QString& rootName) {
        if (guid.isEmpty() || !isTargetKnown(guid)) {
            sendJson(state, QJsonObject{
                                {QStringLiteral("ok"), false},
                                {QStringLiteral("error"), QStringLiteral("客户端不在线或不存在")}});
            return;
        }
        const QString clean = sanitizeRelativePath(relative);
        if (clean.isEmpty()) {
            sendJson(state, QJsonObject{
                                {QStringLiteral("ok"), false},
                                {QStringLiteral("error"), QStringLiteral("非法文件路径")}});
            return;
        }
        if (!fileService_) {
            sendJson(state, QJsonObject{
                                {QStringLiteral("ok"), false},
                                {QStringLiteral("error"), QStringLiteral("文件服务未就绪")}});
            return;
        }

        const QString root = rootName == QLatin1String("incoming")
                                 ? QStringLiteral("incoming")
                                 : QStringLiteral("outgoing");
        std::string requestId;
        const auto result = fileService_->requestChecksum(
            guid.toStdString(), clean.toStdString(), root == QLatin1String("incoming"),
            [this, state, guid, clean, root](const sdk::Result& result,
                                             const FileTransferDigest& digest,
                                             bool hasSha256,
                                             const std::string& id) {
                peerChecksumRequests_.remove(QString::fromStdString(id));
                if (state->finished) {
                    return;
                }
                if (!result.ok() || !hasSha256) {
                    sendJson(state, QJsonObject{
                                        {QStringLiteral("ok"), false},
                                        {QStringLiteral("error"),
                                         result.ok()
                                             ? QStringLiteral("对端未返回校验值")
                                             : QString::fromStdString(result.message)}});
                    return;
                }
                sendJson(state, QJsonObject{
                                    {QStringLiteral("ok"), true},
                                    {QStringLiteral("guid"), guid},
                                    {QStringLiteral("root"), root},
                                    {QStringLiteral("path"), clean},
                                    {QStringLiteral("sha256"), checksumHex(digest)}});
            },
            &requestId);
        if (!result.ok()) {
            sendJson(state, QJsonObject{
                                {QStringLiteral("ok"), false},
                                {QStringLiteral("error"), QString::fromStdString(result.message)}});
            return;
        }
        peerChecksumRequests_.insert(QString::fromStdString(requestId), state);
    }

    void peerFsRequest(const ConnectionPtr& state, const QString& path,
                       const QJsonObject& body) {
        const QString guid = body.value(QStringLiteral("guid")).toString();
        const QString root = body.value(QStringLiteral("root")).toString();
        const QString relative = body.value(QStringLiteral("path")).toString();
        FileSystemAction action;
        if (path == QLatin1String("/api/peer/fs/mkdir")) {
            action = FileSystemAction::Mkdir;
        } else if (path == QLatin1String("/api/peer/fs/delete")) {
            action = FileSystemAction::Delete;
        } else {
            action = FileSystemAction::Rmdir;
        }
        if (guid.isEmpty() || !isTargetKnown(guid)) {
            sendError(state, 400, QStringLiteral("客户端不在线或不存在"));
            return;
        }
        const QString clean = sanitizeRelativePath(relative);
        if (clean.isEmpty()) {
            sendError(state, 400, QStringLiteral("非法路径"));
            return;
        }
        if (!fileService_) {
            sendError(state, 500, QStringLiteral("文件服务未就绪"));
            return;
        }
        const bool incomingRoot = root != QLatin1String("outgoing");
        std::string requestId;
        const auto result = fileService_->requestFileSystemAction(
            guid.toStdString(), clean.toStdString(), incomingRoot, action,
            [this, state](const sdk::Result& result, const std::string& id) {
                peerFsRequests_.remove(QString::fromStdString(id));
                if (state->finished) {
                    return;
                }
                if (!result.ok()) {
                    sendError(state, 400, QString::fromStdString(result.message));
                    return;
                }
                sendJson(state, QJsonObject{{QStringLiteral("ok"), true}});
            },
            &requestId);
        if (!result.ok()) {
            sendError(state, 400, QString::fromStdString(result.message));
            return;
        }
        peerFsRequests_.insert(QString::fromStdString(requestId), state);
    }

    void peerSyncRequest(const ConnectionPtr& state, const QJsonObject& body) {
        const QString guid = body.value(QStringLiteral("guid")).toString();
        if (guid.isEmpty() || !isTargetKnown(guid)) {
            sendError(state, 400, QStringLiteral("客户端不在线或不存在"));
            return;
        }
        std::vector<FileSyncItem> items;
        const QJsonArray values = body.value(QStringLiteral("items")).toArray();
        for (const QJsonValue& value : values) {
            const QJsonObject entry = value.toObject();
            FileSyncItem item;
            item.sourcePath = entry.value(QStringLiteral("sourcePath")).toString().toStdString();
            item.targetPath = entry.value(QStringLiteral("targetPath")).toString().toStdString();
            const QString action = entry.value(QStringLiteral("action")).toString();
            if (action == QLatin1String("delete")) {
                item.action = SyncAction::Delete;
            } else if (action == QLatin1String("rmdir")) {
                item.action = SyncAction::Rmdir;
            } else if (action == QLatin1String("skip")) {
                item.action = SyncAction::Skip;
            } else {
                item.action = SyncAction::Copy;
            }
            items.push_back(std::move(item));
        }
        if (items.empty()) {
            sendError(state, 400, QStringLiteral("同步项不能为空"));
            return;
        }
        if (!fileService_) {
            sendError(state, 500, QStringLiteral("文件服务未就绪"));
            return;
        }
        std::string requestId;
        const auto result = fileService_->syncFiles(
            guid.toStdString(), items,
            [this, state](const sdk::Result& result, const std::string& id) {
                peerFsRequests_.remove(QString::fromStdString(id));
                if (state->finished) {
                    return;
                }
                if (!result.ok()) {
                    sendError(state, 400, QString::fromStdString(result.message));
                    return;
                }
                sendJson(state, QJsonObject{{QStringLiteral("ok"), true}});
            },
            &requestId);
        if (!result.ok()) {
            sendError(state, 400, QString::fromStdString(result.message));
            return;
        }
        peerFsRequests_.insert(QString::fromStdString(requestId), state);
    }

    QJsonObject logsJson(qint64 since, int limit) const {
        std::lock_guard<std::mutex> lock(logsMutex_);
        QJsonArray entries;
        for (const LogEntry& entry : logs_) {
            if (entry.seq <= since || entries.size() >= limit) {
                continue;
            }
            QJsonObject item;
            item.insert(QStringLiteral("seq"), entry.seq);
            item.insert(QStringLiteral("ts"), entry.time);
            item.insert(QStringLiteral("level"), entry.level);
            item.insert(QStringLiteral("scope"), entry.scope);
            item.insert(QStringLiteral("msg"), entry.message);
            entries.append(item);
        }
        return QJsonObject{{QStringLiteral("ok"), true},
                           {QStringLiteral("last"), logSequence_},
                           {QStringLiteral("entries"), entries}};
    }

    QJsonObject parseBody(const ConnectionPtr& state, QString* error) const {
        QJsonParseError parseError;
        const QJsonDocument document =
            QJsonDocument::fromJson(state->requestBody, &parseError);
        if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
            if (error) {
                *error = QStringLiteral("invalid JSON body");
            }
            return {};
        }
        return document.object();
    }

    void startFileResponse(const ConnectionPtr& state, const QString& path,
                           const QString& name, bool inlineResponse) {
        auto file = QSharedPointer<QFile>(new QFile(path));
        if (!file->open(QIODevice::ReadOnly)) {
            sendError(state, 404, QStringLiteral("file not found"));
            return;
        }
        QByteArray header = "HTTP/1.1 200 OK\r\n";
        header += "Content-Type: " + contentTypeFor(name).toUtf8() + "\r\n";
        header += "Content-Length: " + QByteArray::number(file->size()) + "\r\n";
        const bool forceAttachment = isExecutableName(name);
        if (!inlineResponse || forceAttachment) {
            const QByteArray encodedName = QUrl::toPercentEncoding(name.toUtf8());
            header += "Content-Disposition: attachment; filename*=UTF-8''" +
                      encodedName + "\r\n";
        }
        header += "X-Content-Type-Options: nosniff\r\n";
        header += "Content-Security-Policy: sandbox\r\n";
        header += "Cache-Control: no-store\r\nConnection: close\r\n\r\n";
        state->socket->write(header);
        state->downloadFile = file;
        QTimer::singleShot(0, state->socket, [this, state]() { writeDownloadChunk(state); });
    }

    void servePreview(const ConnectionPtr& state, const QUrlQuery& query) {
        const QString root = query.queryItemValue(QStringLiteral("root"), QUrl::FullyDecoded);
        const QString relative = query.queryItemValue(QStringLiteral("path"), QUrl::FullyDecoded);
        QString error;
        const QString path = resolveFilePath(root, relative, &error);
        if (!error.isEmpty()) {
            sendError(state, 400, error);
            return;
        }
        QFileInfo info(path);
        if (!info.isFile()) {
            sendError(state, 404, QStringLiteral("file not found"));
            return;
        }
        if (isTextName(info.fileName())) {
            QFile file(path);
            if (!file.open(QIODevice::ReadOnly)) {
                sendError(state, 404, QStringLiteral("file not readable"));
                return;
            }
            const QByteArray raw = file.read(512 * 1024);
            sendJson(state, QJsonObject{{QStringLiteral("ok"), true},
                                        {QStringLiteral("kind"), QStringLiteral("text")},
                                        {QStringLiteral("text"), QString::fromUtf8(raw)},
                                        {QStringLiteral("truncated"), info.size() > raw.size()}});
            return;
        }
        const QString contentType = contentTypeFor(info.fileName());
        sendJson(state, QJsonObject{{QStringLiteral("ok"), true},
                                    {QStringLiteral("kind"), contentType.startsWith(QLatin1String("image/")) ? QStringLiteral("image") : QStringLiteral("binary")},
                                    {QStringLiteral("size"), static_cast<qint64>(info.size())}});
    }

    QJsonObject uploadStatusJson(const QUrlQuery& query) const {
        const QString root = query.queryItemValue(QStringLiteral("root"), QUrl::FullyDecoded);
        const QString dir = query.queryItemValue(QStringLiteral("dir"), QUrl::FullyDecoded);
        const QString name = query.queryItemValue(QStringLiteral("name"), QUrl::FullyDecoded);
        QString error;
        const QString directory = resolveDirPath(root, dir, &error);
        const QString cleanName = hostFileName(sanitizeRelativePath(name));
        if (!error.isEmpty() || cleanName.isEmpty()) {
            return QJsonObject{{QStringLiteral("ok"), false},
                               {QStringLiteral("error"), error.isEmpty() ? QStringLiteral("unsafe name") : error}};
        }
        const QString finalPath = QDir(directory).filePath(cleanName);
        const QString partPath = finalPath + QStringLiteral(".part");
        const qint64 offset = QFileInfo::exists(partPath) ? QFileInfo(partPath).size() : 0;
        const bool complete = QFileInfo::exists(finalPath);
        const qint64 size = complete ? QFileInfo(finalPath).size()
                                     : QFileInfo::exists(partPath) ? QFileInfo(partPath).size() : 0;
        return QJsonObject{{QStringLiteral("ok"), true},
                           {QStringLiteral("offset"), offset},
                           {QStringLiteral("complete"), complete},
                           {QStringLiteral("size"), size}};
    }

    void prepareChunkedUpload(const ConnectionPtr& state, const QUrlQuery& query) {
        const QString root = query.queryItemValue(QStringLiteral("root"), QUrl::FullyDecoded);
        const QString dir = query.queryItemValue(QStringLiteral("dir"), QUrl::FullyDecoded);
        const QString name = hostFileName(sanitizeRelativePath(
            query.queryItemValue(QStringLiteral("name"), QUrl::FullyDecoded)));
        bool offsetOk = false;
        bool totalOk = false;
        const qint64 offset = query.queryItemValue(QStringLiteral("offset"), QUrl::FullyDecoded).toLongLong(&offsetOk);
        const qint64 total = query.queryItemValue(QStringLiteral("total"), QUrl::FullyDecoded).toLongLong(&totalOk);
        const bool emptyUpload = offsetOk && totalOk && offset == 0 && total == 0 &&
            state->contentLength == 0;
        QString error;
        const QString directory = resolveDirPath(root, dir, &error);
        if (!error.isEmpty() || name.isEmpty() || !offsetOk || !totalOk ||
            offset < 0 || offset > total ||
            (!emptyUpload && (total <= 0 || state->contentLength <= 0)) ||
            offset + state->contentLength > total) {
            sendError(state, 400, QStringLiteral("root, dir, name, offset, total and Content-Length are required"));
            return;
        }
        if (!QDir().mkpath(directory)) {
            sendError(state, 500, QStringLiteral("cannot create upload directory"));
            return;
        }
        const QString finalPath = QDir(directory).filePath(name);
        if (emptyUpload) {
            if (QFileInfo::exists(finalPath) && !QFile::remove(finalPath)) {
                sendError(state, 500, QStringLiteral("cannot replace existing file"));
                return;
            }
            QFile emptyFile(finalPath);
            if (!emptyFile.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
                sendError(state, 500, QStringLiteral("cannot create empty file"));
                return;
            }
            emptyFile.close();
            clearExecutablePermissions(finalPath);
            appendLog(QStringLiteral("info"), QStringLiteral("upload"),
                      QStringLiteral("上传完成（空文件）：%1/%2").arg(root, dir));
            sendJson(state, QJsonObject{{QStringLiteral("ok"), true},
                                        {QStringLiteral("name"), name},
                                        {QStringLiteral("size"), 0},
                                        {QStringLiteral("offset"), 0},
                                        {QStringLiteral("complete"), true}});
            return;
        }
        const QString partPath = finalPath + QStringLiteral(".part");
        const qint64 existing = QFileInfo::exists(partPath) ? QFileInfo(partPath).size() : 0;
        if (offset != existing) {
            sendJson(state, QJsonObject{{QStringLiteral("ok"), false},
                                        {QStringLiteral("error"), QStringLiteral("upload offset mismatch")},
                                        {QStringLiteral("offset"), existing}}, 409);
            return;
        }
        auto file = QSharedPointer<QFile>(new QFile(partPath));
        const QIODevice::OpenMode mode = offset == 0
            ? QIODevice::WriteOnly | QIODevice::Truncate
            : QIODevice::WriteOnly | QIODevice::Append;
        if (!file->open(mode)) {
            sendError(state, 500, QStringLiteral("cannot open upload part file"));
            return;
        }
        clearExecutablePermissions(partPath);
        state->chunkedUpload = true;
        state->uploadRoot = root;
        state->uploadDir = dir;
        state->uploadName = name;
        state->uploadPartPath = partPath;
        state->uploadFinalPath = finalPath;
        state->uploadOffset = offset;
        state->uploadTotal = total;
        state->uploadFile = file;
        state->uploadRemaining = state->contentLength;
    }

    void consumeChunkedUploadBody(const ConnectionPtr& state) {
        while (state->uploadRemaining > 0 && !state->buffer.isEmpty()) {
            const qsizetype take = static_cast<qsizetype>(
                std::min<qint64>(state->uploadRemaining, state->buffer.size()));
            const QByteArray chunk = state->buffer.left(take);
            state->buffer.remove(0, take);
            if (state->uploadFile->write(chunk) != take) {
                state->uploadFile->close();
                sendError(state, 500, QStringLiteral("write upload part failed"));
                return;
            }
            state->uploadRemaining -= take;
        }
        if (state->uploadRemaining > 0) {
            return;
        }
        state->uploadFile->flush();
        state->uploadFile->close();
        const qint64 committed = state->uploadOffset + state->contentLength;
        if (committed > state->uploadTotal) {
            sendJson(state, QJsonObject{{QStringLiteral("ok"), false},
                                        {QStringLiteral("error"), QStringLiteral("upload length mismatch")},
                                        {QStringLiteral("offset"), state->uploadOffset}}, 409);
            return;
        }
        if (committed < state->uploadTotal) {
            sendJson(state, QJsonObject{{QStringLiteral("ok"), true},
                                        {QStringLiteral("name"), state->uploadName},
                                        {QStringLiteral("size"), state->uploadTotal},
                                        {QStringLiteral("offset"), committed},
                                        {QStringLiteral("complete"), false}});
            return;
        }
        if (QFileInfo::exists(state->uploadFinalPath) &&
            !QFile::remove(state->uploadFinalPath)) {
            sendError(state, 500, QStringLiteral("cannot replace existing file"));
            return;
        }
        if (!QFile::rename(state->uploadPartPath, state->uploadFinalPath)) {
            sendError(state, 500, QStringLiteral("commit upload failed"));
            return;
        }
        clearExecutablePermissions(state->uploadFinalPath);
        appendLog(QStringLiteral("info"), QStringLiteral("upload"),
                  QStringLiteral("上传完成：%1/%2 (%3 B)")
                      .arg(state->uploadRoot, state->uploadDir, QString::number(state->uploadTotal)));
        sendJson(state, QJsonObject{{QStringLiteral("ok"), true},
                                    {QStringLiteral("name"), state->uploadName},
                                    {QStringLiteral("size"), state->uploadTotal},
                                    {QStringLiteral("offset"), committed},
                                    {QStringLiteral("complete"), true}});
    }

    QJsonObject handleFsAction(const QString& path, const QJsonObject& body) {
        const QString root = body.value(QStringLiteral("root")).toString();
        QString error;
        if (path == QLatin1String("/api/fs/mkdir")) {
            const QString target = resolveDirPath(root, body.value(QStringLiteral("path")).toString(), &error);
            if (!error.isEmpty() || !QDir().mkpath(target)) {
                return QJsonObject{{QStringLiteral("ok"), false},
                                   {QStringLiteral("error"), error.isEmpty() ? QStringLiteral("mkdir failed") : error}};
            }
            appendLog(QStringLiteral("info"), QStringLiteral("fs"), QStringLiteral("新建目录：%1").arg(target));
            return QJsonObject{{QStringLiteral("ok"), true}};
        }
        if (path == QLatin1String("/api/fs/rename")) {
            const QString from = resolveFilePath(root, body.value(QStringLiteral("from")).toString(), &error);
            const QString to = resolveFilePath(root, body.value(QStringLiteral("to")).toString(), &error);
            if (!error.isEmpty() || !QFileInfo::exists(from) || QFileInfo::exists(to) ||
                !QFile::rename(from, to)) {
                return QJsonObject{{QStringLiteral("ok"), false},
                                   {QStringLiteral("error"), error.isEmpty() ? QStringLiteral("rename failed") : error}};
            }
            appendLog(QStringLiteral("info"), QStringLiteral("fs"), QStringLiteral("重命名：%1 -> %2").arg(from, to));
            return QJsonObject{{QStringLiteral("ok"), true}};
        }
        if (path == QLatin1String("/api/fs/delete")) {
            const QString target = resolveFilePath(root, body.value(QStringLiteral("path")).toString(), &error);
            const bool recursive = body.value(QStringLiteral("recursive")).toBool();
            bool removed = false;
            if (error.isEmpty() && QFileInfo(target).isDir() && recursive) {
                removed = QDir(target).removeRecursively();
            } else if (error.isEmpty() && QFileInfo(target).isFile()) {
                removed = QFile::remove(target);
            }
            if (!error.isEmpty() || !removed) {
                return QJsonObject{{QStringLiteral("ok"), false},
                                   {QStringLiteral("error"), error.isEmpty() ? QStringLiteral("delete failed") : error}};
            }
            appendLog(QStringLiteral("warn"), QStringLiteral("fs"), QStringLiteral("删除：%1").arg(target));
            return QJsonObject{{QStringLiteral("ok"), true}};
        }
        return QJsonObject{{QStringLiteral("ok"), false},
                           {QStringLiteral("error"), QStringLiteral("unsupported fs action")}};
    }

    QString pushLocalFile(const QString& targetGuid, const QString& root,
                          const QString& relative, const QString& remotePath,
                          QString* error) {
        if (!isTargetKnown(targetGuid)) {
            *error = QStringLiteral("目标客户端不在线或不属于当前分组");
            return {};
        }
        const QString source = resolveFilePath(root, relative, error);
        if (!error->isEmpty()) {
            return {};
        }
        QFileInfo info(source);
        if (!info.isFile()) {
            *error = QStringLiteral("源文件不存在");
            return {};
        }
        const QString cleanRemote = sanitizeRelativePath(remotePath);
        if (cleanRemote.isEmpty()) {
            *error = QStringLiteral("客户端保存路径无效");
            return {};
        }
        const QString placeholder = makeId();
        auto task = std::make_shared<TransferTask>();
        task->id = placeholder;
        task->direction = QStringLiteral("push");
        task->targetGuid = targetGuid;
        task->remotePath = cleanRemote;
        task->status = QStringLiteral("transferring");
        task->total = static_cast<qint64>(info.size());
        task->createdMs = QDateTime::currentMSecsSinceEpoch();
        task->startedMs = task->createdMs;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            tasks_[placeholder] = task;
        }
        std::string transferId;
        const auto result = fileService_->pushFile(
            targetGuid.toStdString(), source.toStdString(),
            cleanRemote.toStdString(), &transferId);
        if (!result.ok()) {
            updateExplicitFailure(placeholder, QString::fromStdString(result.message));
            *error = QString::fromStdString(result.message);
            return {};
        }
        const QString protocolId = QString::fromStdString(transferId);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            tasks_.erase(placeholder);
            task->id = protocolId;
            tasks_[protocolId] = task;
        }
        appendLog(QStringLiteral("info"), QStringLiteral("transfer"),
                  QStringLiteral("推送 %1 -> %2/%3")
                      .arg(relative, targetGuid, cleanRemote));
        return protocolId;
    }

    void updateExplicitFailure(const QString& id, const QString& message) {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = tasks_.find(id);
        if (it == tasks_.end()) {
            return;
        }
        it->second->status = QStringLiteral("failed");
        it->second->error = message;
        it->second->finishedMs = QDateTime::currentMSecsSinceEpoch();
    }

    bool isTargetKnown(const QString& targetGuid) {
        if (!admin_) {
            return false;
        }
        std::vector<GroupPeerInfo> peers;
        if (!admin_.listClients(groupAccount_.toStdString(), &peers).ok()) {
            return false;
        }
        return std::any_of(peers.begin(), peers.end(),
                           [&](const GroupPeerInfo& peer) {
                               return QString::fromStdString(peer.guid) == targetGuid &&
                                      peer.online;
                           });
    }

    void handleReadyRead(const ConnectionPtr& state) {
        if (state->finished) {
            return;
        }
        state->buffer += state->socket->readAll();
        if (!state->headersParsed) {
            parseHeaders(state);
            if (state->finished) {
                return;
            }
        }

        if (state->uploadFile) {
            if (state->chunkedUpload) {
                consumeChunkedUploadBody(state);
            } else {
                consumeUploadBody(state);
            }
            return;
        }

        if (state->contentLength > 0) {
            if (static_cast<qint64>(state->buffer.size()) < state->contentLength) {
                return;
            }
            state->requestBody = state->buffer.left(static_cast<qsizetype>(state->contentLength));
            state->buffer.remove(0, static_cast<qsizetype>(state->contentLength));
        }
        handleRequest(state);
    }

    void parseHeaders(const ConnectionPtr& state) {
        const int end = state->buffer.indexOf("\r\n\r\n");
        if (end < 0) {
            return;
        }
        const QByteArray headerBytes = state->buffer.left(end);
        state->buffer.remove(0, end + 4);
        QList<QByteArray> lines = headerBytes.split('\n');
        for (QByteArray& line : lines) {
            if (line.endsWith('\r')) {
                line.chop(1);
            }
        }
        if (lines.isEmpty()) {
            sendError(state, 400, QStringLiteral("empty request"));
            return;
        }
        const QList<QByteArray> requestParts = lines.first().split(' ');
        if (requestParts.size() < 2) {
            sendError(state, 400, QStringLiteral("invalid request line"));
            return;
        }
        state->method = QString::fromLatin1(requestParts[0]);
        state->target = QString::fromLatin1(requestParts[1]);
        for (int i = 1; i < lines.size(); ++i) {
            const int colon = lines[i].indexOf(':');
            if (colon <= 0) {
                continue;
            }
            const QString key = QString::fromLatin1(lines[i].left(colon)).trimmed().toLower();
            const QString value = QString::fromLatin1(lines[i].mid(colon + 1)).trimmed();
            state->headers.insert(key, value);
        }
        state->contentLength = state->headers.value(QStringLiteral("content-length")).toLongLong();
        state->headersParsed = true;

        const QUrl url(state->target);
        const QUrlQuery query(url);
        if (!isAuthenticated(state) &&
            state->method == QLatin1String("POST") &&
            (url.path() == QLatin1String("/api/push") ||
             url.path() == QLatin1String("/upload"))) {
            sendError(state, 401, QStringLiteral("请先登录"));
            return;
        }
        if (state->method == QLatin1String("POST") &&
            url.path() == QLatin1String("/api/push")) {
            preparePushUpload(state, query);
        } else if (state->method == QLatin1String("POST") &&
                   url.path() == QLatin1String("/upload")) {
            prepareChunkedUpload(state, query);
        }
    }

    void preparePushUpload(const ConnectionPtr& state, const QUrlQuery& query) {
        const QString targetGuid = query.queryItemValue(
            QStringLiteral("targetGuid"), QUrl::FullyDecoded);
        const QString remotePath = sanitizeRelativePath(query.queryItemValue(
            QStringLiteral("remotePath"), QUrl::FullyDecoded));
        if (targetGuid.isEmpty() || remotePath.isEmpty() || state->contentLength <= 0) {
            sendError(state, 400,
                      QStringLiteral("targetGuid, safe remotePath and Content-Length are required"));
            return;
        }
        QString error;
        const QString id = beginPush(targetGuid, remotePath, state->contentLength, &error);
        if (id.isEmpty()) {
            sendError(state, 403, error);
            return;
        }
        auto file = QSharedPointer<QFile>(new QFile(QDir(tempDirectory()).filePath(id + QStringLiteral(".upload"))));
        if (!file->open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            updateExplicitFailure(id, QStringLiteral("cannot create upload temporary file"));
            sendError(state, 500, QStringLiteral("cannot create upload temporary file"));
            return;
        }
        clearExecutablePermissions(file->fileName());
        state->uploadTaskId = id;
        state->uploadFile = file;
        state->uploadRemaining = state->contentLength;
    }

    void consumeUploadBody(const ConnectionPtr& state) {
        while (state->uploadRemaining > 0 && !state->buffer.isEmpty()) {
            const qsizetype take = static_cast<qsizetype>(
                std::min<qint64>(state->uploadRemaining, state->buffer.size()));
            const QByteArray chunk = state->buffer.left(take);
            state->buffer.remove(0, take);
            if (state->uploadFile->write(chunk) != take) {
                state->uploadFile->close();
                updateExplicitFailure(state->uploadTaskId,
                                      QStringLiteral("write upload temporary file failed"));
                sendError(state, 500, QStringLiteral("write upload temporary file failed"));
                return;
            }
            state->uploadRemaining -= take;
        }
        if (state->uploadRemaining == 0) {
            state->uploadFile->close();
            const QString finalTaskId = finishPush(state->uploadTaskId);
            sendJson(state, QJsonObject{{QStringLiteral("ok"), true},
                                        {QStringLiteral("taskId"), finalTaskId}});
        }
    }

    QString sessionToken(const ConnectionPtr& state) const {
        const QString cookie = state->headers.value(QStringLiteral("cookie"));
        const QStringList parts = cookie.split(QLatin1Char(';'));
        for (const QString& part : parts) {
            const QString pair = part.trimmed();
            const int equals = pair.indexOf(QLatin1Char('='));
            if (equals > 0 &&
                pair.left(equals) == QLatin1String("sp_session")) {
                return pair.mid(equals + 1).trimmed();
            }
        }
        const QString authorization =
            state->headers.value(QStringLiteral("authorization"));
        if (authorization.startsWith(QLatin1String("Bearer "))) {
            return authorization.mid(7).trimmed();
        }
        return QString();
    }

    bool isAuthenticated(const ConnectionPtr& state) const {
        const QString token = sessionToken(state);
        if (token.isEmpty()) {
            return false;
        }
        std::lock_guard<std::mutex> lock(sessionsMutex_);
        const auto it = sessions_.constFind(token);
        if (it == sessions_.constEnd()) {
            return false;
        }
        if (it.value() <= QDateTime::currentMSecsSinceEpoch()) {
            sessions_.remove(token);
            return false;
        }
        return true;
    }

    QString issueSession() {
        const QString token = QUuid::createUuid().toRfc4122().toHex();
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        std::lock_guard<std::mutex> lock(sessionsMutex_);
        QStringList expired;
        for (auto it = sessions_.constBegin(); it != sessions_.constEnd(); ++it) {
            if (it.value() <= now) {
                expired.append(it.key());
            }
        }
        for (const QString& key : expired) {
            sessions_.remove(key);
            sessionClients_.remove(key);
        }
        sessions_.insert(token, now + 12 * 60 * 60 * 1000LL);
        return token;
    }

    void authorizeClientForToken(const QString& token,
                                 const QString& guid) const {
        if (token.isEmpty() || guid.isEmpty()) {
            return;
        }
        std::lock_guard<std::mutex> lock(sessionsMutex_);
        QStringList authorized = sessionClients_.value(token);
        if (!authorized.contains(guid)) {
            authorized.append(guid);
            sessionClients_.insert(token, authorized);
        }
    }

    void authorizeClientForSession(const ConnectionPtr& state,
                                   const QString& guid) const {
        authorizeClientForToken(sessionToken(state), guid);
    }

    bool isClientAuthorized(const ConnectionPtr& state,
                            const QString& guid) const {
        if (guid.isEmpty() || !isAuthenticated(state)) {
            return false;
        }
        std::lock_guard<std::mutex> lock(sessionsMutex_);
        return sessionClients_.value(sessionToken(state)).contains(guid);
    }

    bool requireClientAuth(const ConnectionPtr& state, const QString& guid) {
        if (guid.isEmpty() || isClientAuthorized(state, guid)) {
            return true;
        }
        sendError(state, 403, QStringLiteral("请先使用该客户端账号登录"));
        return false;
    }

    void handleRequest(const ConnectionPtr& state) {
        const QUrl url(state->target);
        const QString path = url.path();
        const QUrlQuery query(url);

        if (state->method == QLatin1String("GET") &&
            (path == QLatin1String("/login") || path == QLatin1String("/login.html"))) {
            sendLoginPage(state);
            return;
        }
        // Browser navigation to the console page should land on the login page
        // instead of showing a raw 401 JSON body when the session is absent.
        if (!isAuthenticated(state) && state->method == QLatin1String("GET") &&
            (path == QLatin1String("/") || path == QLatin1String("/index.html"))) {
            sendBytes(state, 302, QStringLiteral("text/plain; charset=utf-8"),
                      QByteArray(), "Location: /login\r\n");
            return;
        }
        if (state->method == QLatin1String("GET") && path == QLatin1String("/api/session")) {
            sendJson(state, QJsonObject{
                                {QStringLiteral("ok"), true},
                                {QStringLiteral("authenticated"), isAuthenticated(state)},
                                {QStringLiteral("passwordRequired"),
                                 !config_.groupPassword.isEmpty()}});
            return;
        }
        if (state->method == QLatin1String("POST") && path == QLatin1String("/api/login")) {
            QString error;
            const QJsonObject body = parseBody(state, &error);
            if (!error.isEmpty()) {
                sendError(state, 400, error);
                return;
            }
            if (config_.groupPassword.isEmpty()) {
                sendError(state, 503, QStringLiteral("网关未配置 Web 登录密码"));
                return;
            }
            const QString password = body.value(QStringLiteral("password")).toString();
            if (password != config_.groupPassword) {
                sendError(state, 401, QStringLiteral("密码错误"));
                return;
            }
            const QString token = issueSession();
            const QByteArray cookie =
                "Set-Cookie: sp_session=" + token.toUtf8() +
                "; Path=/; HttpOnly; SameSite=Lax; Max-Age=43200";
            sendJson(state, QJsonObject{{QStringLiteral("ok"), true},
                                        {QStringLiteral("authenticated"), true}},
                     200, cookie);
            return;
        }
        if (state->method == QLatin1String("POST") &&
            path == QLatin1String("/api/client-login")) {
            QString error;
            const QJsonObject body = parseBody(state, &error);
            if (!error.isEmpty()) {
                sendError(state, 400, error);
                return;
            }
            const std::string account =
                body.value(QStringLiteral("account")).toString().toStdString();
            const std::string password =
                body.value(QStringLiteral("password")).toString().toStdString();
            const std::string guid =
                body.value(QStringLiteral("guid")).toString().toStdString();
            ClientAccountInfo info;
            const auto result = admin_.authenticateClient(account, password, guid, &info);
            if (!result.ok()) {
                sendError(state, 401, QString::fromStdString(result.message));
                return;
            }
            const QString clientGuid = QString::fromStdString(info.guid);
            if (!isTargetKnown(clientGuid)) {
                sendError(state, 403, QStringLiteral("客户端不属于当前分组或不在线"));
                return;
            }
            const QString token = issueSession();
            authorizeClientForToken(token, clientGuid);
            authorizeClientForToken(token, gatewayGuid_);
            const QByteArray cookie =
                "Set-Cookie: sp_session=" + token.toUtf8() +
                "; Path=/; HttpOnly; SameSite=Lax; Max-Age=43200";
            sendJson(state, QJsonObject{{QStringLiteral("ok"), true},
                                        {QStringLiteral("authenticated"), true},
                                        {QStringLiteral("guid"), clientGuid},
                                        {QStringLiteral("displayName"),
                                         QString::fromStdString(info.displayName)}},
                     200, cookie);
            return;
        }
        if (!isAuthenticated(state)) {
            sendError(state, 401, QStringLiteral("请先登录"));
            return;
        }

        const bool needsClientLogin =
            (state->method == QLatin1String("GET") &&
             (path == QLatin1String("/api/peer/tree") ||
              path == QLatin1String("/api/peer/checksum"))) ||
            (state->method == QLatin1String("POST") &&
             (path.startsWith(QLatin1String("/api/peer/fs/")) ||
              path == QLatin1String("/api/peer/sync") ||
              path == QLatin1String("/api/pull") ||
              path == QLatin1String("/api/push-local"))) ||
            path == QLatin1String("/upload") ||
            path == QLatin1String("/api/upload/status") ||
            path == QLatin1String("/api/download") ||
            path == QLatin1String("/api/file") ||
            path == QLatin1String("/api/fs/rename") ||
            path == QLatin1String("/api/fs/delete") ||
            path == QLatin1String("/api/fs/mkdir") ||
            path == QLatin1String("/download") ||
            path == QLatin1String("/raw");
        if (needsClientLogin &&
            !requireClientAuth(state, gatewayGuid_)) {
            return;
        }

        if (state->method == QLatin1String("GET") &&
            (path == QLatin1String("/") || path == QLatin1String("/index.html"))) {
            sendHtmlPage(state);
            return;
        }
        if (state->method == QLatin1String("GET") && path == QLatin1String("/api/config")) {
            sendJson(state, configJson());
            return;
        }
        if (state->method == QLatin1String("POST") && path == QLatin1String("/api/config")) {
            QString error;
            const QJsonObject body = parseBody(state, &error);
            if (!error.isEmpty()) {
                sendError(state, 400, error);
                return;
            }
            WebGatewayConfig candidate = config_;
            if (!applyConfigPatch(body, &candidate, &error)) {
                sendError(state, 400, error);
                return;
            }
            if (!saveConfig(candidate.configPath, candidate, &error)) {
                sendError(state, 500, error);
                return;
            }
            config_ = candidate;
            appendLog(QStringLiteral("warn"), QStringLiteral("config"),
                      QStringLiteral("配置已保存，需重启进程后完全生效：%1")
                          .arg(candidate.configPath));
            sendJson(state, QJsonObject{
                                {QStringLiteral("ok"), true},
                                {QStringLiteral("restartRequired"), true},
                                {QStringLiteral("configPath"), candidate.configPath},
                                {QStringLiteral("passwordConfigured"),
                                 !candidate.groupPassword.isEmpty()}});
            return;
        }
        if (state->method == QLatin1String("GET") && path == QLatin1String("/api/clients")) {
            sendJson(state, clientsJson());
            return;
        }
        if (state->method == QLatin1String("GET") && path == QLatin1String("/api/group")) {
            const QJsonObject info = groupInfoJson();
            sendJson(state, info, info.value(QStringLiteral("ok")).toBool() ? 200 : 500);
            return;
        }
        if (state->method == QLatin1String("GET") && path == QLatin1String("/api/tasks")) {
            sendJson(state, tasksJson(query.queryItemValue(
                               QStringLiteral("id"), QUrl::FullyDecoded)));
            return;
        }
        if (state->method == QLatin1String("GET") && path == QLatin1String("/api/files")) {
            sendJson(state, filesJson());
            return;
        }
        if (state->method == QLatin1String("GET") && path == QLatin1String("/api/tree")) {
            sendJson(state, treeJson(query.queryItemValue(QStringLiteral("root"), QUrl::FullyDecoded),
                                     query.queryItemValue(QStringLiteral("path"), QUrl::FullyDecoded)));
            return;
        }
        if (state->method == QLatin1String("GET") && path == QLatin1String("/api/peer/tree")) {
            peerTreeRequest(
                state,
                query.queryItemValue(QStringLiteral("guid"), QUrl::FullyDecoded),
                query.queryItemValue(QStringLiteral("path"), QUrl::FullyDecoded),
                query.queryItemValue(QStringLiteral("root"), QUrl::FullyDecoded));
            return;
        }
        if (state->method == QLatin1String("GET") && path == QLatin1String("/api/peer/checksum")) {
            peerChecksumRequest(
                state,
                query.queryItemValue(QStringLiteral("guid"), QUrl::FullyDecoded),
                query.queryItemValue(QStringLiteral("path"), QUrl::FullyDecoded),
                query.queryItemValue(QStringLiteral("root"), QUrl::FullyDecoded));
            return;
        }
        if (state->method == QLatin1String("GET") && path == QLatin1String("/api/preview")) {
            servePreview(state, query);
            return;
        }
        if (state->method == QLatin1String("GET") && path == QLatin1String("/api/upload/status")) {
            sendJson(state, uploadStatusJson(query));
            return;
        }
        if (state->method == QLatin1String("GET") && path == QLatin1String("/api/logs")) {
            bool sinceOk = false;
            bool limitOk = false;
            const qint64 since = query.queryItemValue(QStringLiteral("since"), QUrl::FullyDecoded).toLongLong(&sinceOk);
            const int limit = query.queryItemValue(QStringLiteral("limit"), QUrl::FullyDecoded).toInt(&limitOk);
            sendJson(state, logsJson(sinceOk ? since : -1,
                                     limitOk && limit > 0 ? std::min(limit, 500) : 300));
            return;
        }
        if (state->method == QLatin1String("GET") && path == QLatin1String("/raw")) {
            const QString root = query.queryItemValue(QStringLiteral("root"), QUrl::FullyDecoded);
            const QString relative = query.queryItemValue(QStringLiteral("path"), QUrl::FullyDecoded);
            QString error;
            const QString absolute = resolveFilePath(root, relative, &error);
            if (!error.isEmpty()) {
                sendError(state, 400, error);
                return;
            }
            startFileResponse(state, absolute, hostFileName(relative), true);
            return;
        }
        if (state->method == QLatin1String("GET") &&
            (path == QLatin1String("/api/download") || path == QLatin1String("/api/file") ||
             path == QLatin1String("/download"))) {
            if (path == QLatin1String("/download")) {
                const QString root = query.queryItemValue(QStringLiteral("root"), QUrl::FullyDecoded);
                const QString relative = query.queryItemValue(QStringLiteral("path"), QUrl::FullyDecoded);
                QString error;
                const QString absolute = resolveFilePath(root, relative, &error);
                if (!error.isEmpty()) {
                    sendError(state, 400, error);
                    return;
                }
                startFileResponse(state, absolute, hostFileName(relative), false);
                return;
            }
            serveDownload(state, query);
            return;
        }
        if (state->method == QLatin1String("POST") && path == QLatin1String("/api/cancel")) {
            const QString id = query.queryItemValue(QStringLiteral("id"),
                                                    QUrl::FullyDecoded);
            cancelTask(id);
            sendJson(state, QJsonObject{{QStringLiteral("ok"), true}});
            return;
        }
        if (state->method == QLatin1String("POST") &&
            (path == QLatin1String("/api/peer/fs/mkdir") ||
             path == QLatin1String("/api/peer/fs/delete") ||
             path == QLatin1String("/api/peer/fs/rmdir") ||
             path == QLatin1String("/api/peer/fs/sync"))) {
            QString error;
            const QJsonObject body = parseBody(state, &error);
            if (!error.isEmpty()) {
                sendError(state, 400, error);
                return;
            }
            if (path == QLatin1String("/api/peer/fs/sync")) {
                peerSyncRequest(state, body);
            } else {
                peerFsRequest(state, path, body);
            }
            return;
        }
        if (state->method == QLatin1String("POST") &&
            (path == QLatin1String("/api/fs/mkdir") ||
             path == QLatin1String("/api/fs/rename") ||
             path == QLatin1String("/api/fs/delete"))) {
            QString error;
            const QJsonObject body = parseBody(state, &error);
            if (!error.isEmpty()) {
                sendError(state, 400, error);
                return;
            }
            const QJsonObject result = handleFsAction(path, body);
            sendJson(state, result, result.value(QStringLiteral("ok")).toBool() ? 200 : 400);
            return;
        }
        if (state->method == QLatin1String("POST") && path == QLatin1String("/api/push-local")) {
            QString error;
            const QJsonObject body = parseBody(state, &error);
            if (!error.isEmpty()) {
                sendError(state, 400, error);
                return;
            }
            const QString taskId = pushLocalFile(
                body.value(QStringLiteral("targetGuid")).toString(),
                body.value(QStringLiteral("root")).toString(),
                body.value(QStringLiteral("path")).toString(),
                body.value(QStringLiteral("remotePath")).toString(), &error);
            if (taskId.isEmpty()) {
                sendError(state, 400, error);
                return;
            }
            sendJson(state, QJsonObject{{QStringLiteral("ok"), true},
                                        {QStringLiteral("taskId"), taskId}});
            return;
        }
        if (state->method == QLatin1String("POST") && path == QLatin1String("/api/pull")) {
            handlePullRequest(state);
            return;
        }
        sendError(state, 404, QStringLiteral("not found"));
    }

    void handlePullRequest(const ConnectionPtr& state) {
        QJsonParseError parseError;
        const QJsonDocument document = QJsonDocument::fromJson(state->requestBody, &parseError);
        if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
            sendError(state, 400, QStringLiteral("invalid JSON body"));
            return;
        }
        const QJsonObject body = document.object();
        const QString targetGuid = body.value(QStringLiteral("targetGuid")).toString();
        const QString sourcePath =
            sanitizeRelativePath(body.value(QStringLiteral("sourcePath")).toString());
        const QString localName =
            sanitizeRelativePath(body.value(QStringLiteral("localName")).toString());
        if (targetGuid.isEmpty() || sourcePath.isEmpty() || localName.isEmpty()) {
            sendError(state, 400,
                      QStringLiteral("targetGuid, safe sourcePath and localName are required"));
            return;
        }
        QString error;
        const QString id = startPull(targetGuid, sourcePath, localName, &error);
        if (id.isEmpty()) {
            sendError(state, 400, error);
            return;
        }
        sendJson(state, QJsonObject{{QStringLiteral("ok"), true},
                                    {QStringLiteral("taskId"), id}});
    }

    QJsonObject configJson() const {
        QJsonObject result = configToJson(config_, false);
        result[QStringLiteral("ok")] = true;
        result[QStringLiteral("configPath")] = config_.configPath;
        result[QStringLiteral("passwordConfigured")] = !config_.groupPassword.isEmpty();
        result[QStringLiteral("schema")] = configSchema();
        result[QStringLiteral("pushPathHint")] =
            QStringLiteral("目标客户端 incomingDirectory 下的相对路径");
        result[QStringLiteral("pullPathHint")] =
            QStringLiteral("目标客户端 outgoingRoot 下的相对路径");
        return result;
    }

    QJsonObject clientsJson() {
        QJsonArray clients;
        if (admin_) {
            std::vector<GroupPeerInfo> peers;
            if (admin_.listClients(groupAccount_.toStdString(), &peers).ok()) {
                for (const auto& peer : peers) {
                    const QString guid = QString::fromStdString(peer.guid);
                    QJsonObject item;
                    item.insert(QStringLiteral("guid"), guid);
                    item.insert(QStringLiteral("name"), QString::fromStdString(peer.name));
                    item.insert(QStringLiteral("alias"), QString::fromStdString(peer.alias));
                    item.insert(QStringLiteral("displayName"),
                                QString::fromStdString(peer.alias.empty() ? peer.name
                                                                          : peer.alias));
                    item.insert(QStringLiteral("transport"),
                                QString::fromStdString(groupTransportName(peer.transport)));
                    item.insert(QStringLiteral("online"), peer.online);
                    item.insert(QStringLiteral("address"),
                                QString::fromStdString(peer.transportAddress));
                    item.insert(QStringLiteral("self"), guid == gatewayGuid_);
                    clients.append(item);
                }
            }
        }
        return QJsonObject{{QStringLiteral("ok"), true},
                           {QStringLiteral("clients"), clients}};
    }

    QJsonObject groupInfoJson() {
        QJsonObject result{{QStringLiteral("ok"), false}};
        if (!admin_) {
            result.insert(QStringLiteral("error"), QStringLiteral("分组目录未就绪"));
            return result;
        }
        std::vector<GroupInfo> groups;
        const auto listed = admin_.listGroups(&groups);
        if (!listed.ok()) {
            result.insert(QStringLiteral("error"),
                          QString::fromStdString(listed.message));
            return result;
        }
        bool found = false;
        for (const GroupInfo& group : groups) {
            if (group.account == groupAccount_.toStdString()) {
                result.insert(QStringLiteral("ok"), true);
                result.insert(QStringLiteral("account"),
                              QString::fromStdString(group.account));
                result.insert(QStringLiteral("groupId"),
                              static_cast<int>(group.groupId));
                result.insert(QStringLiteral("displayName"),
                              QString::fromStdString(group.displayName));
                found = true;
                break;
            }
        }
        if (!found) {
            result.insert(QStringLiteral("error"), QStringLiteral("未找到当前分组"));
            return result;
        }
        result.insert(QStringLiteral("gatewayGuid"), gatewayGuid_);
        result.insert(QStringLiteral("gatewayName"), config_.gatewayName);
        std::vector<GroupPeerInfo> peers;
        int online = 0;
        if (admin_.listClients(groupAccount_.toStdString(), &peers).ok()) {
            for (const GroupPeerInfo& peer : peers) {
                if (peer.online) {
                    ++online;
                }
            }
        }
        result.insert(QStringLiteral("clientCount"), static_cast<int>(peers.size()));
        result.insert(QStringLiteral("onlineCount"), online);
        return result;
    }

    QJsonObject tasksJson(const QString& idFilter) const {
        QJsonArray tasks;
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& item : tasks_) {
            const auto& task = *item.second;
            if (!idFilter.isEmpty() && task.id != idFilter) {
                continue;
            }
            const qint64 now = QDateTime::currentMSecsSinceEpoch();
            const qint64 elapsed = task.finishedMs > 0
                                       ? task.finishedMs - task.startedMs
                                       : (task.startedMs > 0 ? now - task.startedMs : 0);
            QJsonObject entry;
            entry.insert(QStringLiteral("id"), task.id);
            entry.insert(QStringLiteral("direction"), task.direction);
            entry.insert(QStringLiteral("targetGuid"), task.targetGuid);
            entry.insert(QStringLiteral("remotePath"), task.remotePath);
            entry.insert(QStringLiteral("localPath"), task.localPath);
            entry.insert(QStringLiteral("status"), task.status);
            entry.insert(QStringLiteral("total"), task.total);
            entry.insert(QStringLiteral("transferred"), task.transferred);
            entry.insert(QStringLiteral("speedBps"), task.speedBps);
            entry.insert(QStringLiteral("elapsedMs"), std::max<qint64>(0, elapsed));
            entry.insert(QStringLiteral("error"), task.error);
            entry.insert(QStringLiteral("downloadable"),
                         task.direction == QLatin1String("pull") &&
                             task.status == QLatin1String("completed"));
            tasks.append(entry);
        }
        return QJsonObject{{QStringLiteral("ok"), true},
                           {QStringLiteral("tasks"), tasks}};
    }

    QJsonObject filesJson() const {
        QJsonArray files;
        const QString root = QDir(incomingDirectory_).absolutePath();
        QDirIterator iterator(root, QDir::Files, QDirIterator::Subdirectories);
        while (iterator.hasNext()) {
            const QString path = iterator.next();
            if (path.endsWith(QLatin1String(".part"))) {
                continue;
            }
            QFileInfo info(path);
            QJsonObject item;
            item.insert(QStringLiteral("name"), QDir(root).relativeFilePath(path));
            item.insert(QStringLiteral("size"), static_cast<qint64>(info.size()));
            item.insert(QStringLiteral("modifiedMs"), info.lastModified().toMSecsSinceEpoch());
            files.append(item);
        }
        return QJsonObject{{QStringLiteral("ok"), true},
                           {QStringLiteral("files"), files}};
    }

    void serveDownload(const ConnectionPtr& state, const QUrlQuery& query) {
        QString path;
        QString name;
        const QString taskId = query.queryItemValue(QStringLiteral("id"),
                                                    QUrl::FullyDecoded);
        if (!taskId.isEmpty()) {
            std::shared_ptr<TransferTask> task;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                const auto it = tasks_.find(taskId);
                if (it != tasks_.end()) {
                    task = it->second;
                }
            }
            if (!task || task->direction != QLatin1String("pull") ||
                task->status != QLatin1String("completed")) {
                sendError(state, 404, QStringLiteral("download task is not completed"));
                return;
            }
            path = task->localPath;
            name = hostFileName(task->remotePath);
        } else {
            name = sanitizeRelativePath(query.queryItemValue(
                QStringLiteral("name"), QUrl::FullyDecoded));
            if (name.isEmpty()) {
                sendError(state, 400, QStringLiteral("id or safe name is required"));
                return;
            }
            path = QDir(incomingDirectory_).filePath(name);
        }

        auto file = QSharedPointer<QFile>(new QFile(path));
        if (!file->open(QIODevice::ReadOnly)) {
            sendError(state, 404, QStringLiteral("file not found"));
            return;
        }
        const QByteArray encodedName = QUrl::toPercentEncoding(name.toUtf8());
        QByteArray header = "HTTP/1.1 200 OK\r\n";
        header += "Content-Type: application/octet-stream\r\n";
        header += "Content-Length: " + QByteArray::number(file->size()) + "\r\n";
        header += "Content-Disposition: attachment; filename*=UTF-8''" + encodedName + "\r\n";
        header += "X-Content-Type-Options: nosniff\r\n";
        header += "Content-Security-Policy: sandbox\r\n";
        header += "Cache-Control: no-store\r\n";
        header += "Connection: close\r\n\r\n";
        state->socket->write(header);
        state->downloadFile = file;
        QTimer::singleShot(0, state->socket, [this, state]() { writeDownloadChunk(state); });
    }

    void writeDownloadChunk(const ConnectionPtr& state) {
        if (!state->downloadFile || state->finished) {
            return;
        }
        if (state->downloadFile->atEnd()) {
            state->downloadFile->close();
            state->downloadFile.clear();
            state->socket->disconnectFromHost();
            return;
        }
        if (state->socket->bytesToWrite() > 512 * 1024) {
            QTimer::singleShot(5, state->socket, [this, state]() { writeDownloadChunk(state); });
            return;
        }
        state->socket->write(state->downloadFile->read(64 * 1024));
        QTimer::singleShot(0, state->socket, [this, state]() { writeDownloadChunk(state); });
    }

    void sendLoginPage(const ConnectionPtr& state) const {
        QByteArray guidJson =
            QJsonDocument(QJsonObject{{QStringLiteral("guid"), config_.gatewayGuid}})
                .toJson(QJsonDocument::Compact);
        guidJson.replace(QByteArray("<"), QByteArray("\\u003c"));
        guidJson.replace(QByteArray(">"), QByteArray("\\u003e"));
        guidJson.replace(QByteArray("&"), QByteArray("\\u0026"));
        const bool guidConfigured = !config_.gatewayGuid.isEmpty();
        const QString guidToggleChecked =
            guidConfigured ? QString() : QStringLiteral(" checked");
        const QString guidBoxHidden =
            guidConfigured ? QStringLiteral(" hidden") : QString();
        const QString guidHint =
            guidConfigured
                ? QStringLiteral("可展开后覆盖配置 GUID；留空则继续使用配置值。")
                : QStringLiteral("配置未填写 GUID，请展开并输入该客户端账号绑定的 GUID。");
        const QByteArray html = QString::fromUtf8(R"html(<!doctype html>
<html lang="zh-CN"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>SharePanel 登录</title>
<style>
:root{color-scheme:dark}body{margin:0;min-height:100vh;display:grid;place-items:center;background:#0f141a;color:#dde3e8;font:14px/1.5 system-ui,sans-serif}
.card{width:min(420px,92vw);background:#161d25;border:1px solid #232c37;border-radius:12px;padding:28px;box-shadow:0 16px 48px #0008}
h1{margin:0 0 6px;font-size:20px}p.meta{margin:0 0 22px;color:#7a8894}p.hint{margin:6px 0 12px;color:#7a8894;font-size:12px}
label{display:block;margin:0 0 6px;color:#9fb0bd}input{width:100%;box-sizing:border-box;padding:10px 12px;border:1px solid #2b3948;border-radius:6px;background:#0f151c;color:#dde3e8;outline:none}
.guid-toggle{display:flex;align-items:center;gap:8px;margin:14px 0 8px;font-size:12px;cursor:pointer}
.guid-toggle input{width:auto;accent-color:#3b82f6}
.guid-box{border-left:2px solid #2b3948;padding-left:12px;margin-bottom:12px}
.guid-box[hidden]{display:none}
input:focus{border-color:#3b82f6}button{margin-top:18px;width:100%;padding:10px;border:0;border-radius:6px;background:#3b82f6;color:#fff;font-weight:600;cursor:pointer}
button:disabled{opacity:.6;cursor:wait}#error{margin-top:12px;color:#ff8b8b;min-height:20px}
</style></head><body><div class="card">
<h1>SharePanel 文件传输控制台</h1><p class="meta">请输入客户端账号与密码登录。</p>
<form id="form">
<label for="account">账号</label><input id="account" name="account" autocomplete="username" required autofocus>
<label for="password">密码</label><input id="password" name="password" type="password" autocomplete="current-password" required>
<label class="guid-toggle"><input type="checkbox" id="guidToggle"%2>显示 GUID（可选）</label>
<div id="guidBox" class="guid-box"%3>
<label for="guid">GUID</label><input id="guid" name="guid" autocomplete="off" autocapitalize="off" spellcheck="false">
<p class="hint">%4</p>
</div>
<button id="submit" type="submit">登录</button><div id="error"></div></form></div>
<script>
var configuredGuid = %1.guid;
var guidToggle = document.getElementById('guidToggle');
var guidBox = document.getElementById('guidBox');
function syncGuidBox(){ guidBox.hidden = !guidToggle.checked; }
guidToggle.addEventListener('change', syncGuidBox);
syncGuidBox();
document.getElementById('form').addEventListener('submit',function(ev){
  ev.preventDefault();
  var btn=document.getElementById('submit'),err=document.getElementById('error');
  btn.disabled=true;err.textContent='';
  var customGuid = document.getElementById('guid').value.trim();
  var guid = guidToggle.checked ? (customGuid || configuredGuid) : configuredGuid;
  if(!guid){err.textContent='请勾选“显示 GUID（可选）”并填写 GUID';btn.disabled=false;return;}
  fetch('/api/client-login',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({account:document.getElementById('account').value,password:document.getElementById('password').value,guid:guid})})
    .then(function(r){return r.json().then(function(j){return {status:r.status,body:j};});})
    .then(function(x){if(x.status===200&&x.body.ok){localStorage.setItem('spClientGuid',x.body.guid||'');localStorage.setItem('spClientName',x.body.displayName||'');location.replace('/');return;}err.textContent=x.body.error||('登录失败：HTTP '+x.status);btn.disabled=false;})
    .catch(function(e){err.textContent='网络错误：'+e.message;btn.disabled=false;});
});
</script></body></html>)html").arg(QString::fromUtf8(guidJson), guidToggleChecked, guidBoxHidden, guidHint).toUtf8();
        sendBytes(state, 200, QStringLiteral("text/html; charset=utf-8"), html);
    }

    void sendHtmlPage(const ConnectionPtr& state) const {
        QFile file(htmlPath_);
        QByteArray html;
        if (!file.open(QIODevice::ReadOnly) ||
            (html = file.readAll()).isEmpty()) {
            html = "<!doctype html><meta charset=\"utf-8\"><title>SharePanel</title>"
                   "<h1>Web console page not found</h1>"
                   "<p>Expected file: " + htmlPath_.toUtf8() + "</p>";
        }
        sendBytes(state, 200, QStringLiteral("text/html; charset=utf-8"), html);
    }

    void sendJson(const ConnectionPtr& state, const QJsonObject& object,
                  int status = 200,
                  const QByteArray& extraHeaders = QByteArray()) const {
        const QByteArray body = QJsonDocument(object).toJson(QJsonDocument::Compact);
        sendBytes(state, status, QStringLiteral("application/json; charset=utf-8"),
                  body, extraHeaders);
    }

    void sendError(const ConnectionPtr& state, int status, const QString& message,
                   const QByteArray& extraHeaders = QByteArray()) const {
        sendJson(state, QJsonObject{{QStringLiteral("ok"), false},
                                    {QStringLiteral("error"), message}},
                 status, extraHeaders);
    }

    void sendBytes(const ConnectionPtr& state, int status,
                   const QString& contentType, const QByteArray& body,
                   const QByteArray& extraHeaders = QByteArray()) const {
        if (state->finished) {
            return;
        }
        QByteArray header = "HTTP/1.1 " + QByteArray::number(status) + " ";
        header += status == 200 ? "OK" : status == 302 ? "Found"
                  : status == 400 ? "Bad Request" : status == 401 ? "Unauthorized"
                  : status == 403 ? "Forbidden" : status == 404 ? "Not Found"
                                                                  : "Internal Server Error";
        header += "\r\nContent-Type: " + contentType.toUtf8() + "\r\n";
        header += "Content-Length: " + QByteArray::number(body.size()) + "\r\n";
        header += "Cache-Control: no-store\r\n";
        header += "X-Content-Type-Options: nosniff\r\n";
        header += "Referrer-Policy: no-referrer\r\n";
        if (!extraHeaders.isEmpty()) {
            header += extraHeaders;
            if (!extraHeaders.endsWith("\r\n")) {
                header += "\r\n";
            }
        }
        header += "Connection: close\r\n\r\n";
        state->socket->write(header + body);
        state->socket->flush();
        state->socket->disconnectFromHost();
        state->finished = true;
    }

    GroupAdminHandle admin_;
    std::shared_ptr<FileTransferService> fileService_;
    WebGatewayConfig config_;
    QString groupAccount_;
    QString gatewayGuid_;
    QString demoPeerGuid_;
    QString incomingDirectory_;
    QString outgoingDirectory_;
    QString htmlPath_;
    mutable std::mutex mutex_;
    std::map<QString, std::shared_ptr<TransferTask>> tasks_;
    QHash<QTcpSocket*, ConnectionPtr> connections_;
    mutable QHash<QString, qint64> sessions_;
    mutable std::mutex sessionsMutex_;
    mutable QHash<QString, QStringList> sessionClients_;
    QHash<QString, ConnectionPtr> peerTreeRequests_;
    QHash<QString, ConnectionPtr> peerChecksumRequests_;
    QHash<QString, ConnectionPtr> peerFsRequests_;
    mutable std::mutex logsMutex_;
    std::deque<LogEntry> logs_;
    qint64 logSequence_ = 0;
};

bool ensureGroup(GroupAdminHandle* admin,
                 const QString& account,
                 const QString& password,
                 const QString& displayName,
                 GroupInfo* out) {
    std::vector<GroupInfo> groups;
    if (!admin->listGroups(&groups).ok()) {
        return false;
    }
    for (const auto& group : groups) {
        if (QString::fromStdString(group.account) == account) {
            *out = group;
            return true;
        }
    }
    return admin->createGroup("admin", "admin", account.toStdString(),
                              password.toStdString(), displayName.toStdString(), 0, out).ok();
}

// Group clients authenticate as individual client accounts (resolved by guid),
// never with the group account. Provision accounts idempotently so restarting
// against an existing database does not fail on duplicates.
bool ensureClientAccount(GroupAdminHandle* admin,
                         const QString& superAccount,
                         const QString& superPassword,
                         const QString& account,
                         const QString& guid,
                         std::uint32_t groupId,
                         const QString& password,
                         const QString& displayName) {
    std::vector<ClientAccountInfo> accounts;
    if (!admin->listClientAccounts(superAccount.toStdString(),
                                   superPassword.toStdString(), groupId,
                                   &accounts).ok()) {
        return false;
    }
    for (const auto& info : accounts) {
        if (QString::fromStdString(info.account) == account ||
            QString::fromStdString(info.guid) == guid) {
            return true;
        }
    }
    return admin->createClientAccount(superAccount.toStdString(),
                                      superPassword.toStdString(),
                                      account.toStdString(), guid.toStdString(),
                                      groupId, password.toStdString(),
                                      displayName.toStdString(), nullptr).ok();
}

void writeDemoFile(const QString& directory) {
    QDir().mkpath(directory);
    const QString path = QDir(directory).filePath(QStringLiteral("sample.txt"));
    if (QFileInfo::exists(path)) {
        return;
    }
    QFile file(path);
    if (file.open(QIODevice::WriteOnly)) {
        file.write("SharePanel web console sample file\n");
        file.write("This file is served by the demo peer's outgoingRoot.\n");
    }
}

QStringList webAccessUrls(const QString& host, quint16 port) {
    const QString suffix = QStringLiteral(":%1/").arg(port);
    if (!host.isEmpty() && host != QLatin1String("0.0.0.0") && host != QLatin1String("::")) {
        return {QStringLiteral("http://%1%2").arg(host, suffix)};
    }

    QStringList urls;
    urls << QStringLiteral("http://127.0.0.1%1").arg(suffix);
    const QList<QHostAddress> addresses = QNetworkInterface::allAddresses();
    for (const QHostAddress& address : addresses) {
        if (address.isLoopback() || address.isMulticast() ||
            address.protocol() != QAbstractSocket::IPv4Protocol) {
            continue;
        }
        const QString url = QStringLiteral("http://%1%2").arg(address.toString(), suffix);
        if (!urls.contains(url)) {
            urls << url;
        }
    }
    return urls;
}

} // namespace

int main(int argc, char** argv) {
    QCoreApplication app(argc, argv);

    const QString configPath = envString(
        "SHAREPANEL_WEB_CONFIG",
        QDir::current().filePath(QStringLiteral("sharepanel_web_config.json")));
    QString configError;
    const WebGatewayConfig config = loadConfig(configPath, &configError);
    if (!configError.isEmpty()) {
        std::cerr << "load web config failed: " << configError.toStdString() << std::endl;
    }

    const QString databasePath = config.databasePath;
    const QString groupAccount = config.groupAccount;
    const QString groupPassword = config.groupPassword;
    const QString groupDisplayName = config.groupDisplayName;
    // A fresh install may not have a configured gateway GUID. Keep the login
    // page aware of that (config.gatewayGuid stays empty), but give the backend
    // a stable identity derived from the database and group so it can join.
    QString gatewayGuid = config.gatewayGuid;
    if (gatewayGuid.isEmpty()) {
        const QByteArray seed =
            (config.databasePath + QLatin1Char('\n') + config.groupAccount).toUtf8();
        const QByteArray digest =
            QCryptographicHash::hash(seed, QCryptographicHash::Sha256);
        gatewayGuid = QStringLiteral("web-gateway-") +
                      QString::fromLatin1(digest.toHex().left(24));
    }
    const QString demoPeerGuid = config.demoPeerGuid;
    // 当前客户端统一使用 peerRoot 作为本地文件根目录，页面右侧也展示该目录。
    const QString incomingDirectory = config.peerRoot;
    const QString gatewayOutgoing = config.outgoingDirectory;
    const QString peerIncoming = config.peerIncomingDirectory;
    const QString peerOutgoing = config.peerOutgoingDirectory;
    const quint16 tcpPort = config.tcpPort;
    const quint16 httpPort = config.httpPort;
    const QString httpHost = config.httpHost;
    const QString htmlPath = config.htmlPath;

    QDir().mkpath(incomingDirectory);
    QDir().mkpath(gatewayOutgoing);
    QDir().mkpath(peerIncoming);
    writeDemoFile(peerOutgoing);

    GroupServerOptions groupOptions;
    groupOptions.enabled = true;
    groupOptions.autoAssignGroupId = config.groupAutoAssignGroupId;
    groupOptions.databasePath = databasePath.toStdString();

    GroupAdminHandle admin;
    auto result = SharePanelSdk::openGroupDatabase(groupOptions, &admin);
    if (!result.ok()) {
        std::cerr << "open group database failed: " << result.message << std::endl;
        return 1;
    }
    GroupInfo group;
    if (!ensureGroup(&admin, groupAccount, groupPassword, groupDisplayName, &group)) {
        std::cerr << "prepare group failed" << std::endl;
        return 2;
    }

    const QString gatewayClientAccount = QStringLiteral("web-gateway");
    const QString peerClientAccount = QStringLiteral("web-peer");
    if (!ensureClientAccount(&admin, QStringLiteral("admin"), QStringLiteral("admin"),
                             gatewayClientAccount, gatewayGuid, group.groupId,
                             groupPassword, config.gatewayName) ||
        !ensureClientAccount(&admin, QStringLiteral("admin"), QStringLiteral("admin"),
                             peerClientAccount, demoPeerGuid, group.groupId,
                             groupPassword, config.demoPeerName)) {
        std::cerr << "prepare client accounts failed" << std::endl;
        return 6;
    }

    TcpServerHandle tcpServer;
    TcpServerOptions serverOptions;
    serverOptions.port = tcpPort;
    serverOptions.maxClientCount = config.tcpMaxClientCount;
    serverOptions.maxFrameBytes = config.tcpMaxFrameBytes;
    serverOptions.maxPendingFramesPerClient = config.tcpMaxPendingFramesPerClient;
    serverOptions.maxPendingBytesPerClient = config.tcpMaxPendingBytesPerClient;
    serverOptions.heartbeatReplyEnabled = config.heartbeatReplyEnabled;
    serverOptions.heartbeatReplySuffix = gatewayBytes(config.heartbeatReplySuffix);
    serverOptions.groupServer = groupOptions;
    result = SharePanelSdk::startTcpServer(serverOptions, &tcpServer);
    if (!result.ok()) {
        std::cerr << "start tcp server failed: " << result.message << std::endl;
        return 3;
    }

    std::function<sdk::Result(const std::string&, const Bytes&)> gatewaySend;
    std::function<sdk::Result(const std::string&, const Bytes&)> peerSend;

    FileTransferOptions gatewayFileOptions;
    gatewayFileOptions.selfGuid = gatewayGuid.toStdString();
    gatewayFileOptions.incomingDirectory = incomingDirectory.toStdString();
    gatewayFileOptions.outgoingRoot = gatewayOutgoing.toStdString();
    gatewayFileOptions.chunkSize = config.fileChunkSize;
    gatewayFileOptions.overwrite = config.fileOverwrite;
    gatewayFileOptions.resume = config.fileResume;

    FileTransferOptions peerFileOptions = gatewayFileOptions;
    peerFileOptions.selfGuid = demoPeerGuid.toStdString();
    peerFileOptions.localRoot = config.peerRoot.toStdString();
    peerFileOptions.incomingDirectory = peerIncoming.toStdString();
    peerFileOptions.outgoingRoot = peerOutgoing.toStdString();

    auto gatewayFile = std::make_shared<FileTransferService>(
        gatewayFileOptions,
        [&gatewaySend](const std::string& peer, const Bytes& frame) {
            return gatewaySend(peer, frame);
        });
    auto peerFile = std::make_shared<FileTransferService>(
        peerFileOptions,
        [&peerSend](const std::string& peer, const Bytes& frame) {
            return peerSend(peer, frame);
        });

    TransferWebGateway web;
    web.configure(admin, gatewayFile, groupAccount, gatewayGuid, demoPeerGuid,
                  incomingDirectory, gatewayOutgoing, htmlPath, config);
    gatewayFile->setEventHandler(web.eventHandler());

    TcpClientOptions gatewayOptions;
    gatewayOptions.host = config.tcpHost.toStdString();
    gatewayOptions.port = tcpPort;
    gatewayOptions.maxFrameBytes = config.tcpMaxFrameBytes;
    gatewayOptions.heartbeat.enabled = config.clientHeartbeatEnabled;
    gatewayOptions.heartbeat.intervalMs =
        static_cast<std::uint32_t>(config.clientHeartbeatIntervalMs);
    gatewayOptions.heartbeat.timeoutMultiplier =
        static_cast<std::uint32_t>(config.clientHeartbeatTimeoutMultiplier);
    gatewayOptions.heartbeat.payload = gatewayBytes(config.clientHeartbeatPayload);
    gatewayOptions.heartbeat.replySuffix =
        gatewayBytes(config.clientHeartbeatReplySuffix);
    gatewayOptions.groupClient.account = gatewayClientAccount.toStdString();
    gatewayOptions.groupClient.password = groupPassword.toStdString();
    gatewayOptions.groupClient.guid = gatewayGuid.toStdString();
    gatewayOptions.groupClient.name = config.gatewayName.toStdString();
    gatewayOptions.groupClient.dataMessageHandler =
        [gatewayFile](const std::string& sender, const Bytes& wire) {
            std::string error;
            gatewayFile->handleFrame(sender, wire, &error);
        };

    TcpClientOptions peerOptions = gatewayOptions;
    peerOptions.groupClient.account = peerClientAccount.toStdString();
    peerOptions.groupClient.password = groupPassword.toStdString();
    peerOptions.groupClient.guid = demoPeerGuid.toStdString();
    peerOptions.groupClient.name = config.demoPeerName.toStdString();
    peerOptions.groupClient.dataMessageHandler =
        [peerFile](const std::string& sender, const Bytes& wire) {
            std::string error;
            peerFile->handleFrame(sender, wire, &error);
        };

    TcpClientHandle gateway;
    TcpClientHandle peer;
    result = SharePanelSdk::connectTcpClient(gatewayOptions, &gateway);
    if (!result.ok()) {
        std::cerr << "connect web gateway failed: " << result.message << std::endl;
        return 4;
    }
    result = SharePanelSdk::connectTcpClient(peerOptions, &peer);
    if (!result.ok()) {
        std::cerr << "connect demo peer failed: " << result.message << std::endl;
        return 5;
    }

    gatewaySend = [&gateway](const std::string&, const Bytes& wire) {
        return gateway.send(wire);
    };
    peerSend = [&peer](const std::string&, const Bytes& wire) {
        return peer.send(wire);
    };

    auto startupTimer = new QTimer(&app);
    qint64 startupElapsed = 0;
    QObject::connect(startupTimer, &QTimer::timeout, [&]() {
        startupElapsed += 20;
        if (!gateway.groupAuthState().authenticated ||
            !peer.groupAuthState().authenticated) {
            if (startupElapsed >= 10000) {
                startupTimer->stop();
                std::cerr << "group authentication timeout" << std::endl;
                app.quit();
            }
            return;
        }
        startupTimer->stop();
        if (!web.listen(QHostAddress(httpHost), httpPort)) {
            std::cerr << "start web gateway failed" << std::endl;
            app.quit();
            return;
        }
        std::cout << "SharePanel file transfer web console" << std::endl;
        const bool listensOnAllInterfaces =
            httpHost.isEmpty() || httpHost == QLatin1String("0.0.0.0") ||
            httpHost == QLatin1String("::");
        const QStringList accessUrls = webAccessUrls(httpHost, httpPort);
        if (listensOnAllInterfaces) {
            std::cout << "web access (choose an address reachable by your browser):"
                      << std::endl;
            for (const QString& url : accessUrls) {
                std::cout << "  " << url.toStdString() << std::endl;
            }
        } else {
            std::cout << "open " << accessUrls.first().toStdString() << std::endl;
        }
        std::cout << "tcp group port=" << tcpPort << " group=" << groupAccount.toStdString()
                  << std::endl;
        std::cout << "gateway guid=" << gatewayGuid.toStdString()
                  << " demo peer guid=" << demoPeerGuid.toStdString() << std::endl;
        std::cout << "demo peer outgoing root=" << peerOutgoing.toStdString() << std::endl;
        std::cout << "gateway incoming root=" << incomingDirectory.toStdString() << std::endl;
    });
    startupTimer->start(20);

    return app.exec();
}
