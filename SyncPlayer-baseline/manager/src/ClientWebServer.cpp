#include "ClientWebServer.h"

#include <QDateTime>
#include <QCryptographicHash>
#include <QDir>
#include <QProcess>
#include <QStandardPaths>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSet>
#include <QUrl>
#include <QUrlQuery>

#include <cstdint>
#include <cstdio>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#  include <mmsystem.h>
#endif

#include "ClientService.h"
#include "ProcessControl.h"

namespace syncplayer::manager {

namespace {

constexpr qint64 kMaxRawFileBytes = 512LL * 1024 * 1024;

QJsonObject errorObject(const QString& code, const QString& detail)
{
    QJsonObject object;
    object.insert(QStringLiteral("ok"), false);
    object.insert(QStringLiteral("code"), code);
    object.insert(QStringLiteral("detail"), detail);
    return object;
}

std::string compactJson(const QJsonObject& object)
{
    return QJsonDocument(object).toJson(QJsonDocument::Compact).toStdString();
}

QString queryValue(const http::HttpRequest& request, const char* key)
{
    return QUrlQuery(QString::fromStdString(request.query))
        .queryItemValue(QString::fromLatin1(key), QUrl::FullyDecoded);
}

// 已知枚举型配置项提供固定选项，网页只允许下拉选择。
QJsonArray optionValues(const QString& key)
{
    QStringList values;
    if (key.compare(QLatin1String("mode"), Qt::CaseInsensitive) == 0) {
        values = QStringList{QStringLiteral("manager"), QStringLiteral("client")};
    } else if (key.compare(QLatin1String("role"), Qt::CaseInsensitive) == 0) {
        values = QStringList{QStringLiteral("host"), QStringLiteral("replica")};
    } else if (key.compare(QLatin1String("source"), Qt::CaseInsensitive) == 0) {
        values = QStringList{QStringLiteral("file"), QStringLiteral("udp")};
    } else if (key.compare(QLatin1String("outputs"), Qt::CaseInsensitive) == 0) {
        values = QStringList{QStringLiteral("slot"), QStringLiteral("udp"),
                             QStringLiteral("midi")};
    } else if (key.compare(QLatin1String("enabled"), Qt::CaseInsensitive) == 0 ||
               key.compare(QLatin1String("autoStart"), Qt::CaseInsensitive) == 0 ||
               key.compare(QLatin1String("autoRestart"), Qt::CaseInsensitive) == 0 ||
               key.compare(QLatin1String("discover"), Qt::CaseInsensitive) == 0 ||
               key.compare(QLatin1String("autoReconnect"), Qt::CaseInsensitive) == 0 ||
               key.compare(QLatin1String("autoPlay"), Qt::CaseInsensitive) == 0 ||
               key.compare(QLatin1String("autoSelectPlaylist"), Qt::CaseInsensitive) == 0 ||
               key.compare(QLatin1String("manualSwitchEnabled"), Qt::CaseInsensitive) == 0 ||
               key.compare(QLatin1String("replicaControlEnabled"), Qt::CaseInsensitive) == 0 ||
               key.compare(QLatin1String("startFullscreen"), Qt::CaseInsensitive) == 0 ||
               key.compare(QLatin1String("topmost"), Qt::CaseInsensitive) == 0 ||
               key.compare(QLatin1String("toolbarAutoHide"), Qt::CaseInsensitive) == 0 ||
               key.compare(QLatin1String("opaqueWindow"), Qt::CaseInsensitive) == 0) {
        values = QStringList{QStringLiteral("true"), QStringLiteral("false")};
    } else if (key.compare(QLatin1String("bindAddress"), Qt::CaseInsensitive) == 0) {
        values = QStringList{QStringLiteral("127.0.0.1"), QStringLiteral("0.0.0.0")};
    } else if (key.compare(QLatin1String("logLevel"), Qt::CaseInsensitive) == 0) {
        values = QStringList{QStringLiteral("debug"), QStringLiteral("info"), QStringLiteral("warn"),
                             QStringLiteral("error")};
    }
    QJsonArray array;
    for (const QString& value : values) {
        array.append(value);
    }
    return array;
}

// 读取灯光 index.json，返回 fileName -> mediaMaterialId。
QHash<QString, QString> loadLightingAssociations(const QString& root)
{
    QHash<QString, QString> result;
    QFile file(QDir(root).filePath(QStringLiteral("index.json")));
    if (!file.open(QIODevice::ReadOnly)) {
        return result;
    }
    const QJsonArray entries = QJsonDocument::fromJson(file.readAll())
                                   .object()
                                   .value(QStringLiteral("entries"))
                                   .toArray();
    for (const QJsonValue& value : entries) {
        const QJsonObject entry = value.toObject();
        result.insert(entry.value(QStringLiteral("fileName")).toString(),
                      entry.value(QStringLiteral("mediaMaterialId")).toString());
    }
    return result;
}

QString fileSha256(const QString& path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        return {};
    }
    QCryptographicHash hash(QCryptographicHash::Sha256);
    hash.addData(&file);
    return QString::fromLatin1(hash.result().toHex());
}

std::uint64_t readLe64(const QByteArray& data, int offset)
{
    std::uint64_t value = 0;
    for (int i = 0; i < 8; ++i) {
        value |= static_cast<std::uint64_t>(
                     static_cast<unsigned char>(data.at(offset + i)))
                 << (i * 8);
    }
    return value;
}

std::uint16_t readLe16(const QByteArray& data, int offset)
{
    return static_cast<std::uint16_t>(
        static_cast<unsigned char>(data.at(offset)) |
        (static_cast<unsigned char>(data.at(offset + 1)) << 8));
}

// 读取 .artrec 头中的时长；非 artrec 或头部无效返回 0。
qint64 artRecDurationUs(const QString& path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        return 0;
    }
    const QByteArray header = file.read(64);
    if (header.size() < 64 || !header.startsWith("ARTREC")) {
        return 0;
    }
    if (readLe16(header, 8) != 0x0100) {
        return 0;
    }
    const std::uint64_t durationUs = readLe64(header, 20);
    if (durationUs == 0 || durationUs > 24ULL * 3600ULL * 1000000ULL) {
        return 0;
    }
    return static_cast<qint64>(durationUs);
}

// 用 ffprobe 读取媒体时长；失败返回 0。
qint64 probeMediaDurationUs(const QString& path)
{
    static const QString ffprobe = QStandardPaths::findExecutable(QStringLiteral("ffprobe"));
    if (ffprobe.isEmpty()) {
        return 0;
    }
    QProcess process;
    process.start(ffprobe,
                  {QStringLiteral("-v"), QStringLiteral("error"),
                   QStringLiteral("-show_entries"), QStringLiteral("format=duration"),
                   QStringLiteral("-of"), QStringLiteral("default=noprint_wrappers=1:nokey=1"),
                   path});
    if (!process.waitForStarted(1500) || !process.waitForFinished(4000)) {
        process.kill();
        return 0;
    }
    if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0) {
        return 0;
    }
    const double seconds = process.readAllStandardOutput().trimmed().toDouble();
    if (seconds <= 0.0 || seconds > 24.0 * 3600.0) {
        return 0;
    }
    return static_cast<qint64>(seconds * 1000000.0);
}

QJsonArray midiDeviceOptions(QJsonObject* labels);
QString iniPlaceholder(const QString& target, const QString& section, const QString& key);
QString iniPattern(const QString& section, const QString& key);

// 按原始行解析 ini，保留 section/key 顺序；只返回可编辑的值项。
// target 用于区分播放器配置与客户端配置，示例提示互不串用。
QJsonObject parseIniItems(const QString& text, const QString& target)
{
    QJsonArray sections;
    QJsonArray items;
    QString section;
    bool open = false;
    auto flush = [&] {
        if (!open) {
            return;
        }
        QJsonObject object;
        object.insert(QStringLiteral("name"), section);
        object.insert(QStringLiteral("items"), items);
        sections.append(object);
        items = QJsonArray();
    };
    const QStringList lines = text.split(QLatin1Char('\n'));
    for (const QString& line : lines) {
        const QString trimmed = line.trimmed();
        if (trimmed.startsWith(QLatin1Char('[')) && trimmed.endsWith(QLatin1Char(']'))) {
            flush();
            section = trimmed.mid(1, trimmed.size() - 2).trimmed();
            open = true;
            continue;
        }
        if (trimmed.isEmpty() || trimmed.startsWith(QLatin1Char(';')) ||
            trimmed.startsWith(QLatin1Char('#'))) {
            continue;
        }
        const int equals = trimmed.indexOf(QLatin1Char('='));
        if (equals <= 0) {
            continue;
        }
        if (!open) {
            open = true;
        }
        QJsonObject item;
        const QString key = trimmed.left(equals).trimmed();
        // 角色属于播放器配置：客户端管理配置页不再展示 client/role。
        if (target == QLatin1String("client") && section == QLatin1String("client") &&
            key.compare(QLatin1String("role"), Qt::CaseInsensitive) == 0) {
            continue;
        }
        item.insert(QStringLiteral("key"), key);
        item.insert(QStringLiteral("value"), trimmed.mid(equals + 1).trimmed());
        const QString placeholder = iniPlaceholder(target, section, key);
        if (!placeholder.isEmpty()) {
            item.insert(QStringLiteral("placeholder"), placeholder);
        }
        const QString pattern = iniPattern(section, key);
        if (!pattern.isEmpty()) {
            item.insert(QStringLiteral("pattern"), pattern);
        }
        QJsonObject optionLabels;
        QJsonArray options;
        if (key.compare(QLatin1String("midiDevice"), Qt::CaseInsensitive) == 0) {
            options = midiDeviceOptions(&optionLabels);
        } else {
            options = optionValues(key);
        }
        if (!options.isEmpty()) {
            item.insert(QStringLiteral("options"), options);
            if (!optionLabels.isEmpty()) {
                item.insert(QStringLiteral("optionLabels"), optionLabels);
            }
        }
        items.append(item);
    }
    flush();
    QJsonObject root;
    root.insert(QStringLiteral("sections"), sections);
    return root;
}

// 空值配置项的示例写法，仅作为输入框提示，不会写入配置文件。
// 播放器配置与客户端配置各自维护一套示例，同名键不会互相串用。
QString iniPlaceholder(const QString& target, const QString& section, const QString& key)
{
    const bool player = target == QLatin1String("player");

    static const QHash<QString, QString> playerBySection{
        {QStringLiteral("player/cacheDir"), QStringLiteral("D:/sp-cache/host")},
        {QStringLiteral("player/materialDir"), QStringLiteral("D:/media")},
        {QStringLiteral("snapshot/intervalMs"), QStringLiteral("1000")},
        {QStringLiteral("timecode/intervalMs"), QStringLiteral("50")},
        {QStringLiteral("timecode/ip"), QStringLiteral("127.0.0.1")},
        {QStringLiteral("timecode/port"), QStringLiteral("19300")},
        {QStringLiteral("lighting/sourceDir"), QStringLiteral("D:/sp-cache/host/lighting")},
        {QStringLiteral("lighting/cacheDir"), QStringLiteral("D:/sp-cache/host/lighting")}};
    static const QHash<QString, QString> playerByKey{
        {QStringLiteral("serverHost"), QStringLiteral("127.0.0.1")},
        {QStringLiteral("serverPort"), QStringLiteral("19100")},
        {QStringLiteral("serverPort2"), QStringLiteral("19101")},
        {QStringLiteral("filePort"), QStringLiteral("9900")},
        {QStringLiteral("roomId"), QStringLiteral("0")},
        {QStringLiteral("instance"), QStringLiteral("1")},
        {QStringLiteral("mac"), QStringLiteral("host-pc")},
        {QStringLiteral("name"), QStringLiteral("Host-1")},
        {QStringLiteral("materialDir"), QStringLiteral("D:/media")},
        {QStringLiteral("cacheDir"), QStringLiteral("D:/sp-cache/host")},
        {QStringLiteral("sourceDir"), QStringLiteral("D:/sp-cache/host/lighting")},
        {QStringLiteral("dmxPort"), QStringLiteral("COM3")},
        {QStringLiteral("dmxBaud"), QStringLiteral("250000")},
        {QStringLiteral("dmxUniverse"), QStringLiteral("0")},
        {QStringLiteral("artnetTarget"), QStringLiteral("192.168.1.100")},
        {QStringLiteral("intervalMs"), QStringLiteral("1000")},
        {QStringLiteral("ip"), QStringLiteral("127.0.0.1")},
        {QStringLiteral("port"), QStringLiteral("19300")},
        {QStringLiteral("midiDevice"), QStringLiteral("-1")}};

    static const QHash<QString, QString> clientBySection{
        {QStringLiteral("client/token"), QStringLiteral("sp-token-01")},
        {QStringLiteral("client/downloadDir"), QStringLiteral("incoming")},
        {QStringLiteral("client/materialDir"), QStringLiteral("incoming/materials")},
        {QStringLiteral("client/lightingDir"), QStringLiteral("incoming/lighting")},
        {QStringLiteral("client/heartbeatMs"), QStringLiteral("2000")},
        {QStringLiteral("web/bindAddress"), QStringLiteral("127.0.0.1")},
        {QStringLiteral("web/port"), QStringLiteral("9801")},
        {QStringLiteral("web/root"), QStringLiteral("../incoming")},
        {QStringLiteral("web/token"), QStringLiteral("sp-web-token")}};
    static const QHash<QString, QString> clientByKey{
        {QStringLiteral("managerHost"), QStringLiteral("127.0.0.1")},
        {QStringLiteral("managerPort"), QStringLiteral("9800")},
        {QStringLiteral("token"), QStringLiteral("sp-token-01")},
        {QStringLiteral("deviceId"), QStringLiteral("host-pc-01")},
        {QStringLiteral("deviceName"), QStringLiteral("Host-PC")},
        {QStringLiteral("heartbeatMs"), QStringLiteral("2000")},
        {QStringLiteral("downloadDir"), QStringLiteral("incoming")},
        {QStringLiteral("materialDir"), QStringLiteral("incoming/materials")},
        {QStringLiteral("lightingDir"), QStringLiteral("incoming/lighting")},
        {QStringLiteral("bindAddress"), QStringLiteral("127.0.0.1")},
        {QStringLiteral("port"), QStringLiteral("9801")},
        {QStringLiteral("root"), QStringLiteral("../incoming")},
        {QStringLiteral("name"), QStringLiteral("Host-1")},
        {QStringLiteral("guid"), QStringLiteral("3F2A9C10-7B4D-4E8A-9F61-2C5D8E7A1B30")},
        {QStringLiteral("path"), QStringLiteral("C:/SyncPlayer/sp_host_ui.exe")},
        {QStringLiteral("args"), QStringLiteral("--config C:/SyncPlayer/config/host.ini")},
        {QStringLiteral("workDir"), QStringLiteral("C:/SyncPlayer")}};

    const auto& bySection = player ? playerBySection : clientBySection;
    const auto& byKey = player ? playerByKey : clientByKey;
    const QString scoped = section + QLatin1Char('/') + key;
    const auto scopedIt = bySection.constFind(scoped);
    if (scopedIt != bySection.constEnd()) {
        return scopedIt.value();
    }
    return byKey.value(key);
}

// 输入值的格式校验正则（JS RegExp 语法）；返回空表示不限制格式。
QString iniPattern(const QString& section, const QString& key)
{
    Q_UNUSED(section);
    const QString lower = key.toLower();
    static const QString hostPattern =
        QStringLiteral("^[A-Za-z0-9](?:[A-Za-z0-9_.-]{0,63})$");
    static const QString portPattern = QStringLiteral(
        "^(?:[1-9]\\d{0,3}|[1-5]\\d{4}|6[0-4]\\d{3}|65[0-4]\\d{2}|655[0-2]\\d|6553[0-5])$");
    static const QString pathPattern =
        QStringLiteral("^(?:[A-Za-z]:)?[^<>:\"|?*\\r\\n]+$");
    static const QString textPattern = QStringLiteral("^[^=\\r\\n]{1,64}$");
    static const QString idPattern = QStringLiteral("^[A-Za-z0-9_.:-]{1,64}$");

    if (lower == QLatin1String("serverhost") || lower == QLatin1String("managerhost") ||
        lower == QLatin1String("ip") || lower == QLatin1String("bindaddress")) {
        return hostPattern;
    }
    if (lower == QLatin1String("serverport") || lower == QLatin1String("serverport2") ||
        lower == QLatin1String("fileport") || lower == QLatin1String("managerport") ||
        lower == QLatin1String("port")) {
        return portPattern;
    }
    if (lower == QLatin1String("artnettarget")) {
        return QStringLiteral("^[A-Za-z0-9][A-Za-z0-9_.-]*(?::\\d{1,5})?$");
    }
    if (lower == QLatin1String("roomid")) {
        return QStringLiteral("^\\d{1,5}$");
    }
    if (lower == QLatin1String("instance")) {
        return QStringLiteral("^[1-9]\\d{0,2}$");
    }
    if (lower == QLatin1String("heartbeatms") || lower == QLatin1String("intervalms")) {
        return QStringLiteral("^[1-9]\\d{0,7}$");
    }
    if (lower == QLatin1String("dmxbaud")) {
        return QStringLiteral("^(?:0|[1-9]\\d{0,7})$");
    }
    if (lower == QLatin1String("dmxuniverse")) {
        return QStringLiteral("^(?:-1|\\d{1,5})$");
    }
    if (lower == QLatin1String("mac") || lower == QLatin1String("guid")) {
        return idPattern;
    }
    if (lower == QLatin1String("name") || lower == QLatin1String("devicename") ||
        lower == QLatin1String("deviceid")) {
        return textPattern;
    }
    if (lower == QLatin1String("dmxport")) {
        return QStringLiteral("^(?:COM\\d{1,3}|/dev/[A-Za-z0-9._/-]+|[A-Za-z0-9._-]+)$");
    }
    if (lower == QLatin1String("token")) {
        return QStringLiteral("^[A-Za-z0-9._-]*$");
    }
    if (lower == QLatin1String("args")) {
        return QStringLiteral("^[^\\r\\n]*$");
    }
    if (lower == QLatin1String("path") || lower == QLatin1String("workdir") ||
        lower == QLatin1String("materialdir") || lower == QLatin1String("lightingdir") ||
        lower == QLatin1String("cachedir") || lower == QLatin1String("sourcedir") ||
        lower == QLatin1String("downloaddir") || lower == QLatin1String("root")) {
        return pathPattern;
    }
    return {};
}

// 本机 MIDI 输出设备；-1 表示系统默认，没有任何设备时显示“无”。
QJsonArray midiDeviceOptions(QJsonObject* labels)
{
    QJsonArray array;
    array.append(QStringLiteral("-1"));
#if defined(_WIN32)
    const UINT count = midiOutGetNumDevs();
    for (UINT index = 0; index < count; ++index) {
        MIDIOUTCAPSW caps{};
        if (midiOutGetDevCapsW(static_cast<UINT_PTR>(index), &caps, sizeof(caps)) !=
            MMSYSERR_NOERROR) {
            continue;
        }
        const QString name = QString::fromWCharArray(caps.szPname).trimmed();
        const QString key = QString::number(index);
        array.append(key);
        if (labels != nullptr) {
            labels->insert(key, name.isEmpty()
                                    ? QStringLiteral("MIDI %1").arg(index)
                                    : name);
        }
    }
#endif
    return array;
}

// 只替换已有 key 的值，section 标题与 key 保持不变。
QString applyIniItems(const QString& text, const QJsonArray& items, int* applied, int* ignored,
                      QJsonArray* changes)
{
    QHash<QString, QString> wanted;
    for (const QJsonValue& value : items) {
        const QJsonObject item = value.toObject();
        const QString section = item.value(QStringLiteral("section")).toString();
        const QString key = item.value(QStringLiteral("key")).toString();
        if (key.isEmpty()) {
            continue;
        }
        wanted.insert(section + QChar(0x1f) + key, item.value(QStringLiteral("value")).toString());
    }
    QStringList lines = text.split(QLatin1Char('\n'));
    QString section;
    QSet<QString> used;
    for (QString& line : lines) {
        const QString trimmed = line.trimmed();
        if (trimmed.startsWith(QLatin1Char('[')) && trimmed.endsWith(QLatin1Char(']'))) {
            section = trimmed.mid(1, trimmed.size() - 2).trimmed();
            continue;
        }
        if (trimmed.isEmpty() || trimmed.startsWith(QLatin1Char(';')) ||
            trimmed.startsWith(QLatin1Char('#'))) {
            continue;
        }
        const int equals = trimmed.indexOf(QLatin1Char('='));
        if (equals <= 0) {
            continue;
        }
        const QString key = trimmed.left(equals).trimmed();
        const QString lookup = section + QChar(0x1f) + key;
        if (wanted.contains(lookup)) {
            const QString oldValue = trimmed.mid(equals + 1).trimmed();
            const QString newValue = wanted.value(lookup);
            line = key + QLatin1Char('=') + newValue;
            used.insert(lookup);
            if (changes != nullptr && oldValue != newValue) {
                QJsonObject change;
                change.insert(QStringLiteral("section"), section);
                change.insert(QStringLiteral("key"), key);
                change.insert(QStringLiteral("from"), oldValue);
                change.insert(QStringLiteral("to"), newValue);
                changes->append(change);
            }
        }
    }
    if (applied != nullptr) {
        *applied = used.size();
    }
    if (ignored != nullptr) {
        *ignored = wanted.size() - used.size();
    }
    return lines.join(QLatin1Char('\n'));
}

} // namespace

ClientWebServer::ClientWebServer(ClientService& service, ManagerConfig config)
    : service_(service)
    , config_(std::move(config))
    , files_(config_.webRoot)
    , materials_(config_.materialDir)
    , lighting_(config_.lightingDir)
{
}

ClientWebServer::~ClientWebServer()
{
    stop();
}

bool ClientWebServer::start(QString* error)
{
    if (!config_.webEnabled) {
        return true;
    }
    if (!files_.ensure(error) || !materials_.ensure(error) || !lighting_.ensure(error)) {
        return false;
    }
    server_ = std::make_unique<http::HttpServer>();
    server_->setHandler(
        [this](const http::HttpRequest& request) { return handle(request); });
    const QString bind = config_.webBindAddress.trimmed().isEmpty()
        ? QStringLiteral("127.0.0.1")
        : config_.webBindAddress.trimmed();
    if (!server_->listen(bind, config_.webPort)) {
        if (error != nullptr) {
            *error = QStringLiteral("Web 端口监听失败: %1 (端口 %2)")
                         .arg(server_->errorText())
                         .arg(config_.webPort);
        }
        return false;
    }
    port_ = server_->port();
    std::fprintf(stdout, "[client] web=http://%s:%u root=%s materials=%s lighting=%s\n",
                 bind.toUtf8().constData(), static_cast<unsigned>(port_),
                 config_.webRoot.toUtf8().constData(),
                 config_.materialDir.toUtf8().constData(),
                 config_.lightingDir.toUtf8().constData());
    std::fflush(stdout);
    return true;
}

void ClientWebServer::stop()
{
    server_.reset();
    port_ = 0;
}

void ClientWebServer::setSyncProvider(std::function<QJsonObject()> status,
                                      std::function<void()> refresh)
{
    syncStatus_ = std::move(status);
    syncRefresh_ = std::move(refresh);
}

bool ClientWebServer::authorized(const http::HttpRequest& request) const
{
    if (config_.webToken.isEmpty()) {
        return true;
    }
    if (queryValue(request, "token") == config_.webToken) {
        return true;
    }
    const auto it = request.headers.find("authorization");
    if (it == request.headers.end()) {
        return false;
    }
    return QString::fromStdString(it->second).trimmed().compare(
               QStringLiteral("Bearer %1").arg(config_.webToken), Qt::CaseInsensitive) == 0;
}

http::HttpResponse ClientWebServer::handle(const http::HttpRequest& request)
{
    const std::string& path = request.path;
    if (path == "/" || path == "/index.html") {
        if (!authorized(request)) {
            return http::HttpResponse::json(401, "{\"code\":\"unauthorized\"}");
        }
        return indexHtml();
    }
    if (path.rfind("/api/", 0) != 0) {
        return http::HttpResponse::json(404, "{\"code\":\"not_found\"}");
    }
    if (!authorized(request)) {
        return http::HttpResponse::json(401, "{\"code\":\"unauthorized\"}");
    }
    return [&]() -> http::HttpResponse {
        if (path == "/api/health" && request.method == "GET") {
            QJsonObject object;
            object.insert(QStringLiteral("ok"), true);
            object.insert(QStringLiteral("deviceId"), service_.config().deviceId);
            object.insert(QStringLiteral("root"), config_.webRoot);
            return http::HttpResponse::json(200, compactJson(object));
        }
        if (path == "/api/apps" && request.method == "GET") {
            QJsonObject object = appsJson();
            object.insert(QStringLiteral("ok"), true);
            return http::HttpResponse::json(200, compactJson(object));
        }
        const std::string appsPrefix = "/api/apps/";
        if (path.rfind(appsPrefix, 0) == 0 && request.method == "POST") {
            const QString rest = QString::fromStdString(path.substr(appsPrefix.size()));
            const int slash = rest.lastIndexOf(QLatin1Char('/'));
            if (slash <= 0) {
                return http::HttpResponse::json(400, "{\"code\":\"bad_request\"}");
            }
            const QString appId = QUrl::fromPercentEncoding(rest.left(slash).toUtf8());
            const QString action = rest.mid(slash + 1);
            QString error;
            QString detail;
            bool ok = false;
            if (action == QLatin1String("start")) {
                ok = service_.startApp(appId, &error);
            } else if (action == QLatin1String("stop")) {
                ok = service_.stopApp(appId, &error);
            } else if (action == QLatin1String("restart")) {
                ok = service_.restartApp(appId, &error);
            } else if (action == QLatin1String("upgrade")) {
                const QJsonObject body = QJsonDocument::fromJson(
                    QByteArray::fromStdString(request.body)).object();
                const QString source = body.value(QStringLiteral("source")).toString();
                const QString sha = body.value(QStringLiteral("sha256")).toString();
                const bool restart = body.value(QStringLiteral("restart")).toBool(true);
                QString packagePath;
                if (!source.isEmpty()) {
                    packagePath = files_.resolve(source, &error);
                }
                if (packagePath.isEmpty()) {
                    if (error.isEmpty()) {
                        error = QStringLiteral("缺少升级包路径");
                    }
                } else {
                    ok = service_.upgradeAppLocal(appId, packagePath, sha, restart, &error,
                                                  &detail);
                }
            } else {
                return http::HttpResponse::json(404, "{\"code\":\"unknown_action\"}");
            }
            QJsonObject response;
            response.insert(QStringLiteral("ok"), ok);
            response.insert(QStringLiteral("detail"), ok ? detail : error);
            return http::HttpResponse::json(200, compactJson(response));
        }
        if (path == "/api/sync/status" && request.method == "GET") {
            QJsonObject response = syncStatus_ ? syncStatus_() : QJsonObject();
            response.insert(QStringLiteral("ok"), true);
            return http::HttpResponse::json(200, compactJson(response));
        }
        if (path == "/api/sync/refresh" && request.method == "POST") {
            if (syncRefresh_) {
                syncRefresh_();
            }
            QJsonObject response;
            response.insert(QStringLiteral("ok"), true);
            return http::HttpResponse::json(200, compactJson(response));
        }
        if (path == "/api/files/list" && request.method == "GET") {
            const QString relative = queryValue(request, "path");
            const QString kind = queryValue(request, "kind");
            QString error;
            SharedFileStore* store = storeFor(kind, &error);
            if (store == nullptr) {
                return http::HttpResponse::json(
                    400, compactJson(errorObject(QStringLiteral("bad_kind"), error)));
            }
            const QString absolute = store->resolve(relative, &error);
            const QFileInfo info(absolute);
            if (absolute.isEmpty() || !info.isDir()) {
                return http::HttpResponse::json(
                    400, compactJson(errorObject(QStringLiteral("bad_path"),
                                                 error.isEmpty() ? QStringLiteral("目录不存在")
                                                                 : error)));
            }
            QString prefix = QDir(store->root()).relativeFilePath(absolute);
            if (prefix == QLatin1String(".")) {
                prefix.clear();
            }
            prefix.replace(QLatin1Char('\\'), QLatin1Char('/'));
            QJsonArray entries;
            // 同步目录根部用清单里的素材/灯光名称替换哈希文件名，其余文件原样显示。
            QHash<QString, QString> syncedNames;
            if (prefix.isEmpty() && !kind.isEmpty()) {
                QFile manifestFile(
                    QDir(absolute).filePath(QStringLiteral("fileserver-manifest.json")));
                if (manifestFile.open(QIODevice::ReadOnly)) {
                    const QJsonObject manifest =
                        QJsonDocument::fromJson(manifestFile.readAll()).object();
                    for (const QJsonValue& value :
                         manifest.value(QStringLiteral("materials")).toArray()) {
                        const QJsonObject material = value.toObject();
                        const QString sha = material.value(QStringLiteral("sha256")).toString();
                        const QString materialId =
                            material.value(QStringLiteral("materialId")).toString();
                        if (!sha.isEmpty() && !materialId.isEmpty()) {
                            syncedNames.insert(sha, materialId);
                        }
                    }
                }
            }
            const QHash<QString, QString> associations =
                (kind.isEmpty() || kind == QLatin1String("lighting"))
                ? loadLightingAssociations(config_.lightingDir)
                : QHash<QString, QString>();
            QDir dir(absolute);
            const QFileInfoList children = dir.entryInfoList(
                QDir::Files | QDir::Dirs | QDir::NoDotAndDotDot,
                QDir::DirsFirst | QDir::Name);
            for (const QFileInfo& child : children) {
                const QString name = child.fileName();
                if (kind == QLatin1String("lighting") &&
                    name.compare(QLatin1String("index.json"), Qt::CaseInsensitive) == 0) {
                    continue;
                }
                // 已导出为原始名称的文件优先显示，隐藏对应的哈希文件，避免重复。
                const auto synced = syncedNames.constFind(name);
                if (!child.isDir() && synced != syncedNames.constEnd() &&
                    synced.value() != name &&
                    QFileInfo::exists(dir.filePath(synced.value()))) {
                    continue;
                }
                const QString childPath =
                    prefix.isEmpty() ? name : prefix + QLatin1Char('/') + name;
                QJsonObject entry;
                entry.insert(QStringLiteral("name"),
                             (child.isDir() || synced == syncedNames.constEnd())
                                 ? name
                                 : synced.value());
                entry.insert(QStringLiteral("path"), childPath);
                entry.insert(QStringLiteral("isDir"), child.isDir());
                entry.insert(QStringLiteral("sizeBytes"),
                             static_cast<double>(child.isDir() ? 0 : child.size()));
                entry.insert(QStringLiteral("modifiedMs"),
                             static_cast<double>(child.lastModified().toMSecsSinceEpoch()));
                if (!child.isDir()) {
                    const QString cacheKey =
                        child.absoluteFilePath() + QLatin1Char('|') +
                        QString::number(child.size()) + QLatin1Char('|') +
                        QString::number(child.lastModified().toMSecsSinceEpoch());
                    auto cached = durationCache_.constFind(cacheKey);
                    qint64 durationUs = 0;
                    if (cached != durationCache_.constEnd()) {
                        durationUs = cached.value();
                    } else {
                        durationUs = child.suffix().compare(QLatin1String("artrec"),
                                                            Qt::CaseInsensitive) == 0
                                         ? artRecDurationUs(child.absoluteFilePath())
                                         : probeMediaDurationUs(child.absoluteFilePath());
                        durationCache_.insert(cacheKey, durationUs);
                    }
                    entry.insert(QStringLiteral("durationUs"),
                                 static_cast<double>(durationUs));
                }
                if (kind == QLatin1String("lighting") && !child.isDir()) {
                    entry.insert(QStringLiteral("material"), associations.value(name));
                }
                entries.append(entry);
            }
            QString parent;
            const int lastSlash = prefix.lastIndexOf(QLatin1Char('/'));
            if (lastSlash > 0) {
                parent = prefix.left(lastSlash);
            }
            QJsonObject response;
            response.insert(QStringLiteral("ok"), true);
            response.insert(QStringLiteral("path"), prefix);
            response.insert(QStringLiteral("parent"), parent);
            response.insert(QStringLiteral("entries"), entries);
            return http::HttpResponse::json(200, compactJson(response));
        }
        if (path == "/api/files/upload" && request.method == "POST") {
            const QString relative = queryValue(request, "path");
            bool offsetOk = false;
            const qint64 offset = queryValue(request, "offset").toLongLong(&offsetOk);
            if (relative.isEmpty() || !offsetOk || offset < 0) {
                return http::HttpResponse::json(400, "{\"code\":\"bad_request\"}");
            }
            QString error;
            SharedFileStore* store = storeFor(queryValue(request, "kind"), &error);
            if (store == nullptr) {
                return http::HttpResponse::json(
                    400, compactJson(errorObject(QStringLiteral("bad_kind"), error)));
            }
            const QByteArray data = QByteArray::fromStdString(request.body);
            if (!store->writeChunk(relative, offset, data, &error)) {
                return http::HttpResponse::json(500, compactJson(
                                                        errorObject(QStringLiteral("write_failed"),
                                                                    error)));
            }
            QJsonObject response;
            response.insert(QStringLiteral("ok"), true);
            response.insert(QStringLiteral("nextOffset"), static_cast<double>(offset + data.size()));
            return http::HttpResponse::json(200, compactJson(response));
        }
        if (path == "/api/files/create" && request.method == "POST") {
            const QJsonObject body = QJsonDocument::fromJson(
                QByteArray::fromStdString(request.body)).object();
            QString error;
            SharedFileStore* store = storeFor(body.value(QStringLiteral("kind")).toString(),
                                              &error);
            if (store == nullptr) {
                return http::HttpResponse::json(
                    400, compactJson(errorObject(QStringLiteral("bad_kind"), error)));
            }
            const QString relative = body.value(QStringLiteral("path")).toString();
            const bool isDir = body.value(QStringLiteral("isDir")).toBool();
            if (relative.trimmed().isEmpty()) {
                return http::HttpResponse::json(400, "{\"code\":\"bad_path\"}");
            }
            const QString absolute = store->resolve(relative, &error);
            if (absolute.isEmpty()) {
                return http::HttpResponse::json(
                    400, compactJson(errorObject(QStringLiteral("bad_path"), error)));
            }
            if (QFileInfo::exists(absolute)) {
                return http::HttpResponse::json(
                    400, compactJson(errorObject(QStringLiteral("exists"),
                                                 QStringLiteral("文件已存在"))));
            }
            bool ok = false;
            if (isDir) {
                ok = QDir().mkpath(absolute);
            } else {
                QFile file(absolute);
                ok = file.open(QIODevice::WriteOnly);
                if (ok) {
                    file.close();
                }
            }
            QJsonObject response;
            response.insert(QStringLiteral("ok"), ok);
            response.insert(QStringLiteral("detail"),
                            ok ? QStringLiteral("创建成功")
                               : QStringLiteral("创建失败（父目录不存在或无权限）"));
            return http::HttpResponse::json(200, compactJson(response));
        }
        if (path == "/api/files/delete" && request.method == "POST") {
            const QJsonObject body = QJsonDocument::fromJson(
                QByteArray::fromStdString(request.body)).object();
            QString error;
            SharedFileStore* store = storeFor(body.value(QStringLiteral("kind")).toString(),
                                              &error);
            if (store == nullptr) {
                return http::HttpResponse::json(
                    400, compactJson(errorObject(QStringLiteral("bad_kind"), error)));
            }
            const QString relative = body.value(QStringLiteral("path")).toString();
            if (relative.trimmed().isEmpty()) {
                return http::HttpResponse::json(400, "{\"code\":\"bad_path\"}");
            }
            const QString absolute = store->resolve(relative, &error);
            if (absolute.isEmpty()) {
                return http::HttpResponse::json(
                    400, compactJson(errorObject(QStringLiteral("bad_path"), error)));
            }
            if (QDir::cleanPath(absolute).compare(QDir::cleanPath(store->root()),
                                                  Qt::CaseInsensitive) == 0) {
                return http::HttpResponse::json(
                    400, compactJson(errorObject(QStringLiteral("bad_path"),
                                                 QStringLiteral("不能删除根目录"))));
            }
            const QFileInfo info(absolute);
            if (!info.exists()) {
                return http::HttpResponse::json(404, "{\"code\":\"not_found\"}");
            }
            bool ok = false;
            if (info.isDir() && !info.isSymLink()) {
                ok = QDir(absolute).removeRecursively();
            } else {
                ok = QFile::remove(absolute);
            }
            QJsonObject response;
            response.insert(QStringLiteral("ok"), ok);
            response.insert(QStringLiteral("detail"),
                            ok ? QStringLiteral("已删除") : QStringLiteral("删除失败"));
            return http::HttpResponse::json(200, compactJson(response));
        }
        if (path == "/api/lighting/associate" && request.method == "POST") {
            const QJsonObject body = QJsonDocument::fromJson(
                QByteArray::fromStdString(request.body)).object();
            const QString lightingFile = body.value(QStringLiteral("file")).toString();
            const QString material = body.value(QStringLiteral("material")).toString();
            QString error;
            const QString lightingPath = lighting_.resolve(lightingFile, &error);
            if (lightingPath.isEmpty() || !QFileInfo(lightingPath).isFile()) {
                return http::HttpResponse::json(
                    400, compactJson(errorObject(QStringLiteral("bad_file"),
                                                 QStringLiteral("灯光文件不存在"))));
            }
            QString materialId;
            QString materialHash;
            if (!material.isEmpty()) {
                const QString materialPath = materials_.resolve(material, &error);
                if (materialPath.isEmpty() || !QFileInfo(materialPath).isFile()) {
                    return http::HttpResponse::json(
                        400, compactJson(errorObject(QStringLiteral("bad_material"),
                                                     QStringLiteral("素材文件不存在"))));
                }
                materialId = QFileInfo(materialPath).fileName();
                materialHash = fileSha256(materialPath);
            }
            const QString indexPath = QDir(config_.lightingDir).filePath(QStringLiteral("index.json"));
            QFile indexFile(indexPath);
            if (!indexFile.open(QIODevice::ReadOnly)) {
                return http::HttpResponse::json(
                    400, compactJson(errorObject(QStringLiteral("no_index"),
                                                 QStringLiteral("灯光 index.json 不存在"))));
            }
            QJsonObject root = QJsonDocument::fromJson(indexFile.readAll()).object();
            indexFile.close();
            QJsonArray entries = root.value(QStringLiteral("entries")).toArray();
            const QString fileName = QFileInfo(lightingPath).fileName();
            bool found = false;
            for (int i = 0; i < entries.size(); ++i) {
                QJsonObject entry = entries[i].toObject();
                if (entry.value(QStringLiteral("fileName")).toString() != fileName) {
                    continue;
                }
                entry.insert(QStringLiteral("mediaMaterialId"), materialId);
                entry.insert(QStringLiteral("mediaMaterialHash"), materialHash);
                entry.insert(QStringLiteral("updatedAtMs"),
                             static_cast<double>(QDateTime::currentMSecsSinceEpoch()));
                entries[i] = entry;
                found = true;
                break;
            }
            if (!found) {
                return http::HttpResponse::json(
                    400, compactJson(errorObject(
                             QStringLiteral("entry_not_found"),
                             QStringLiteral("index.json 中未找到该灯光文件"))));
            }
            root.insert(QStringLiteral("entries"), entries);
            QSaveFile out(indexPath);
            if (!out.open(QIODevice::WriteOnly) ||
                out.write(QJsonDocument(root).toJson(QJsonDocument::Indented)) < 0 ||
                !out.commit()) {
                return http::HttpResponse::json(500, "{\"code\":\"write_failed\"}");
            }
            QJsonObject response;
            response.insert(QStringLiteral("ok"), true);
            response.insert(QStringLiteral("detail"),
                            materialId.isEmpty()
                                ? QStringLiteral("已取消关联")
                                : QStringLiteral("已关联素材 %1").arg(materialId));
            return http::HttpResponse::json(200, compactJson(response));
        }
        if (path == "/api/files/download" && request.method == "GET") {
            const QString relative = queryValue(request, "path");
            bool offsetOk = false;
            const qint64 offset = queryValue(request, "offset").toLongLong(&offsetOk);
            bool lengthOk = false;
            const int length = queryValue(request, "length").toInt(&lengthOk);
            if (relative.isEmpty() || !offsetOk || !lengthOk) {
                return http::HttpResponse::json(400, "{\"code\":\"bad_request\"}");
            }
            QString error;
            SharedFileStore* store = storeFor(queryValue(request, "kind"), &error);
            if (store == nullptr) {
                return http::HttpResponse::json(
                    400, compactJson(errorObject(QStringLiteral("bad_kind"), error)));
            }
            const QByteArray data = store->readChunk(relative, offset, length, &error);
            if (data.isEmpty() && !error.isEmpty()) {
                return http::HttpResponse::json(404, compactJson(
                                                        errorObject(QStringLiteral("read_failed"),
                                                                    error)));
            }
            http::HttpResponse response;
            response.status = 200;
            response.contentType = "application/octet-stream";
            response.body = data.toStdString();
            return response;
        }
        if (path == "/api/files/export" && request.method == "POST") {
            const QJsonObject body = QJsonDocument::fromJson(
                QByteArray::fromStdString(request.body)).object();
            const QString kind = body.value(QStringLiteral("kind")).toString();
            const QString relative = body.value(QStringLiteral("path")).toString();
            const QString targetRelative = body.value(QStringLiteral("dir")).toString();
            const QString displayName = QFileInfo(
                body.value(QStringLiteral("name")).toString()).fileName();
            QString error;
            SharedFileStore* store = storeFor(kind, &error);
            if (store == nullptr) {
                return http::HttpResponse::json(
                    400, compactJson(errorObject(QStringLiteral("bad_kind"), error)));
            }
            const QString source = store->resolve(relative, &error);
            if (source.isEmpty() || !QFileInfo(source).isFile()) {
                return http::HttpResponse::json(
                    404, compactJson(errorObject(QStringLiteral("not_found"),
                                                 QStringLiteral("文件不存在"))));
            }
            const QString targetDir = store->resolve(targetRelative, &error);
            if (targetDir.isEmpty() || !QFileInfo(targetDir).isDir()) {
                return http::HttpResponse::json(
                    400, compactJson(errorObject(QStringLiteral("bad_path"),
                                                 QStringLiteral("目标目录不存在"))));
            }
            QJsonObject response;
            const QFileInfo sourceInfo(source);
            const QString fileName =
                displayName.isEmpty() ? sourceInfo.fileName() : displayName;
            const QString target = QDir(targetDir).filePath(fileName);
            if (QFileInfo(target).absoluteFilePath() == sourceInfo.absoluteFilePath()) {
                response.insert(QStringLiteral("ok"), true);
                response.insert(QStringLiteral("detail"), QStringLiteral("文件已在当前目录"));
                return http::HttpResponse::json(200, compactJson(response));
            }
            if (QFileInfo::exists(target)) {
                return http::HttpResponse::json(
                    409, compactJson(errorObject(QStringLiteral("exists"),
                                                 QStringLiteral("目标文件已存在"))));
            }
            if (!QFile::copy(source, target)) {
                return http::HttpResponse::json(
                    500, compactJson(errorObject(QStringLiteral("copy_failed"),
                                                 QStringLiteral("复制文件失败"))));
            }
            response.insert(QStringLiteral("ok"), true);
            response.insert(QStringLiteral("detail"),
                            QStringLiteral("已导出到当前目录"));
            return http::HttpResponse::json(200, compactJson(response));
        }
        if (path == "/api/files/raw" && request.method == "GET") {
            const QString relative = queryValue(request, "path");
            QString error;
            SharedFileStore* store = storeFor(queryValue(request, "kind"), &error);
            if (store == nullptr) {
                return http::HttpResponse::json(
                    400, compactJson(errorObject(QStringLiteral("bad_kind"), error)));
            }
            const QString absolute = store->resolve(relative, &error);
            const QFileInfo info(absolute);
            if (!info.isFile()) {
                return http::HttpResponse::json(404, "{\"code\":\"not_found\"}");
            }
            if (info.size() > kMaxRawFileBytes) {
                return http::HttpResponse::json(413, "{\"code\":\"too_large\"}");
            }
            QFile file(absolute);
            if (!file.open(QIODevice::ReadOnly)) {
                return http::HttpResponse::json(500, "{\"code\":\"read_failed\"}");
            }
            http::HttpResponse response;
            response.status = 200;
            response.contentType = "application/octet-stream";
            response.body = file.readAll().toStdString();
            return response;
        }
        if (path == "/api/logs" && request.method == "GET") {
            bool limitOk = false;
            int limit = queryValue(request, "limit").toInt(&limitOk);
            if (!limitOk || limit <= 0) {
                limit = 100;
            }
            limit = qBound(1, limit, 500);
            QJsonObject response;
            response.insert(QStringLiteral("ok"), true);
            response.insert(QStringLiteral("entries"), recentActionLogs(limit));
            return http::HttpResponse::json(200, compactJson(response));
        }
        if (path == "/api/config" && request.method == "GET") {
            const QString target = queryValue(request, "target");
            const QString configPath =
                target == QLatin1String("player") ? playerConfigPath() : config_.configPath;
            if (configPath.isEmpty()) {
                return http::HttpResponse::json(
                    400, compactJson(errorObject(QStringLiteral("no_player_config"),
                                                 QStringLiteral("未找到播放器配置文件"))));
            }
            QFile file(configPath);
            if (!file.open(QIODevice::ReadOnly)) {
                return http::HttpResponse::json(500, "{\"code\":\"read_failed\"}");
            }
            QJsonObject response =
                parseIniItems(QString::fromUtf8(file.readAll()), target);
            response.insert(QStringLiteral("ok"), true);
            response.insert(QStringLiteral("path"), configPath);
            response.insert(QStringLiteral("target"), target);
            if (target == QLatin1String("player")) {
                // 设备角色归属播放器配置：显示当前客户端角色，提交时一并切换。
                response.insert(QStringLiteral("role"), config_.role);
            }
            return http::HttpResponse::json(200, compactJson(response));
        }
        if (path == "/api/config" && request.method == "POST") {
            const QJsonObject body = QJsonDocument::fromJson(
                QByteArray::fromStdString(request.body)).object();
            const QJsonArray items = body.value(QStringLiteral("items")).toArray();
            const QString target = body.value(QStringLiteral("target")).toString();
            const QString requestedRole =
                body.value(QStringLiteral("role")).toString().trimmed().toLower();
            if (!requestedRole.isEmpty() && requestedRole != QLatin1String("host") &&
                requestedRole != QLatin1String("replica")) {
                return http::HttpResponse::json(
                    400, compactJson(errorObject(QStringLiteral("bad_role"),
                                                 QStringLiteral("角色只能是 host 或 replica"))));
            }
            const bool playerTarget = target == QLatin1String("player");
            const QString configPath = playerTarget ? playerConfigPath() : config_.configPath;
            if (configPath.isEmpty()) {
                return http::HttpResponse::json(
                    400, compactJson(errorObject(QStringLiteral("no_player_config"),
                                                 QStringLiteral("未找到播放器配置文件"))));
            }
            QFile file(configPath);
            if (!file.open(QIODevice::ReadOnly)) {
                QJsonObject entry;
                entry.insert(QStringLiteral("time"),
                             QDateTime::currentDateTime().toString(Qt::ISODate));
                entry.insert(QStringLiteral("action"),
                             playerTarget ? QStringLiteral("config.player.submit")
                                          : QStringLiteral("config.submit"));
                entry.insert(QStringLiteral("ok"), false);
                entry.insert(QStringLiteral("detail"), QStringLiteral("读取配置失败"));
                appendActionLog(entry);
                return http::HttpResponse::json(500, "{\"code\":\"read_failed\"}");
            }
            const QString original = QString::fromUtf8(file.readAll());
            file.close();
            int applied = 0;
            int ignored = 0;
            QJsonArray changes;
            const QString updated =
                applyIniItems(original, items, &applied, &ignored, &changes);
            auto logSubmit = [&](bool ok, const QString& detail) {
                QJsonObject entry;
                entry.insert(QStringLiteral("time"),
                             QDateTime::currentDateTime().toString(Qt::ISODate));
                entry.insert(QStringLiteral("action"),
                             playerTarget ? QStringLiteral("config.player.submit")
                                          : QStringLiteral("config.submit"));
                entry.insert(QStringLiteral("ok"), ok);
                entry.insert(QStringLiteral("applied"), applied);
                entry.insert(QStringLiteral("ignored"), ignored);
                entry.insert(QStringLiteral("detail"), detail);
                entry.insert(QStringLiteral("changes"), changes);
                appendActionLog(entry);
            };
            if (applied == 0 && !items.isEmpty()) {
                logSubmit(false, QStringLiteral("没有匹配到可修改的配置项"));
                return http::HttpResponse::json(
                    400, compactJson(errorObject(QStringLiteral("no_match"),
                                                 QStringLiteral("没有匹配到可修改的配置项"))));
            }
            // 服务端再次校验文本格式，避免绕过网页直接调用接口写入非法值。
            QJsonArray invalid;
            QStringList invalidKeys;
            for (const QJsonValue& value : items) {
                const QJsonObject item = value.toObject();
                const QString sectionName = item.value(QStringLiteral("section")).toString();
                const QString itemKey = item.value(QStringLiteral("key")).toString();
                const QString text = item.value(QStringLiteral("value")).toString().trimmed();
                if (text.isEmpty()) {
                    continue;
                }
                const QString pattern = iniPattern(sectionName, itemKey);
                if (pattern.isEmpty()) {
                    continue;
                }
                if (!QRegularExpression(pattern).match(text).hasMatch()) {
                    QJsonObject entry;
                    entry.insert(QStringLiteral("section"), sectionName);
                    entry.insert(QStringLiteral("key"), itemKey);
                    entry.insert(QStringLiteral("value"), text);
                    invalid.append(entry);
                    invalidKeys.append(sectionName + QLatin1Char('/') + itemKey);
                }
            }
            if (!invalid.isEmpty()) {
                logSubmit(false, QStringLiteral("配置值格式不正确：%1")
                                     .arg(invalidKeys.join(QStringLiteral(", "))));
                QJsonObject response = errorObject(
                    QStringLiteral("invalid_format"),
                    QStringLiteral("配置值格式不正确：%1")
                        .arg(invalidKeys.join(QStringLiteral(", "))));
                response.insert(QStringLiteral("errors"), invalid);
                return http::HttpResponse::json(400, compactJson(response));
            }
            QSaveFile out(configPath);
            if (!out.open(QIODevice::WriteOnly) || out.write(updated.toUtf8()) < 0 ||
                !out.commit()) {
                logSubmit(false, QStringLiteral("写入配置文件失败"));
                return http::HttpResponse::json(500, "{\"code\":\"write_failed\"}");
            }
            QStringList summary;
            for (const QJsonValue& value : changes) {
                const QJsonObject change = value.toObject();
                summary.append(QStringLiteral("%1/%2: %3 -> %4")
                                   .arg(change.value(QStringLiteral("section")).toString(),
                                        change.value(QStringLiteral("key")).toString(),
                                        change.value(QStringLiteral("from")).toString(),
                                        change.value(QStringLiteral("to")).toString()));
            }
            if (playerTarget) {
                QString detail;
                bool ok = true;
                if (!requestedRole.isEmpty()) {
                    // 角色写入目标播放器 ini，避免把当前播放器配置写到另一个角色文件。
                    const QString roleConfigPath = playerConfigPathForRole(requestedRole);
                    if (!roleConfigPath.isEmpty()) {
                        QFile roleFile(roleConfigPath);
                        if (!roleFile.open(QIODevice::ReadOnly)) {
                            ok = false;
                            detail = QStringLiteral("读取角色播放器配置失败");
                        } else {
                            const QString roleText = QString::fromUtf8(roleFile.readAll());
                            roleFile.close();
                            QJsonArray roleItems;
                            QJsonObject roleItem;
                            roleItem.insert(QStringLiteral("section"), QStringLiteral("player"));
                            roleItem.insert(QStringLiteral("key"), QStringLiteral("role"));
                            roleItem.insert(QStringLiteral("value"), requestedRole);
                            roleItems.append(roleItem);
                            int roleApplied = 0;
                            int roleIgnored = 0;
                            QJsonArray roleChanges;
                            const QString nextRole = applyIniItems(
                                roleText, roleItems, &roleApplied, &roleIgnored, &roleChanges);
                            QSaveFile roleOut(roleConfigPath);
                            if (!roleOut.open(QIODevice::WriteOnly) ||
                                roleOut.write(nextRole.toUtf8()) < 0 || !roleOut.commit()) {
                                ok = false;
                                detail = QStringLiteral("写入角色播放器配置失败");
                            }
                        }
                    }
                }
                if (ok && !requestedRole.isEmpty()) {
                    QFile clientFile(config_.configPath);
                    if (!clientFile.open(QIODevice::ReadOnly)) {
                        ok = false;
                        detail = QStringLiteral("读取客户端配置失败");
                    } else {
                        const QString clientText = QString::fromUtf8(clientFile.readAll());
                        clientFile.close();
                        QJsonArray roleItems;
                        QJsonObject roleItem;
                        roleItem.insert(QStringLiteral("section"), QStringLiteral("client"));
                        roleItem.insert(QStringLiteral("key"), QStringLiteral("role"));
                        roleItem.insert(QStringLiteral("value"), requestedRole);
                        roleItems.append(roleItem);
                        int roleApplied = 0;
                        int roleIgnored = 0;
                        QJsonArray roleChanges;
                        const QString nextClient = applyIniItems(
                            clientText, roleItems, &roleApplied, &roleIgnored, &roleChanges);
                        QSaveFile clientOut(config_.configPath);
                        if (!clientOut.open(QIODevice::WriteOnly) ||
                            clientOut.write(nextClient.toUtf8()) < 0 || !clientOut.commit()) {
                            ok = false;
                            detail = QStringLiteral("写入客户端配置失败");
                        } else {
                            QString switchError;
                            ok = service_.reloadConfig(&switchError);
                            if (ok) {
                                config_ = service_.config();
                            }
                            detail = ok
                                ? QStringLiteral("已写入播放器配置，角色切换为 %1")
                                      .arg(requestedRole)
                                : switchError;
                        }
                    }
                } else if (requestedRole.isEmpty()) {
                    detail = summary.isEmpty()
                                 ? QStringLiteral("播放器配置无值变化")
                                 : QStringLiteral("修改播放器配置 %1 项：%2")
                                       .arg(summary.size())
                                       .arg(summary.join(QStringLiteral("; ")));
                }
                logSubmit(ok, detail);
                QJsonObject response;
                response.insert(QStringLiteral("ok"), ok);
                response.insert(QStringLiteral("applied"), applied);
                response.insert(QStringLiteral("ignored"), ignored);
                response.insert(QStringLiteral("target"), target);
                response.insert(QStringLiteral("path"), configPath);
                response.insert(QStringLiteral("detail"), detail);
                return http::HttpResponse::json(200, compactJson(response));
            }
            QString error;
            const bool ok = service_.reloadConfig(&error);
            if (ok) {
                config_ = service_.config();
            }
            const QString detail = ok
                ? (summary.isEmpty() ? QStringLiteral("无值变化")
                                     : QStringLiteral("修改 %1 项：%2")
                                           .arg(summary.size())
                                           .arg(summary.join(QStringLiteral("; "))))
                : error;
            logSubmit(ok, detail);
            QJsonObject response;
            response.insert(QStringLiteral("ok"), ok);
            response.insert(QStringLiteral("applied"), applied);
            response.insert(QStringLiteral("ignored"), ignored);
            response.insert(QStringLiteral("target"), target);
            response.insert(QStringLiteral("path"), configPath);
            response.insert(QStringLiteral("detail"),
                            ok ? QStringLiteral("提交成功，配置已重新加载") : error);
            return http::HttpResponse::json(200, compactJson(response));
        }
        return http::HttpResponse::json(404, "{\"code\":\"not_found\"}");
    }();
}

QString ClientWebServer::actionLogPath() const
{
    return QDir(QFileInfo(config_.configPath).absolutePath())
        .filePath(QStringLiteral("logs/web-actions.log"));
}

void ClientWebServer::appendActionLog(const QJsonObject& entry) const
{
    const QString path = actionLogPath();
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Append)) {
        return;
    }
    file.write(QJsonDocument(entry).toJson(QJsonDocument::Compact));
    file.write("\n");
}

QJsonArray ClientWebServer::recentActionLogs(int limit) const
{
    QFile file(actionLogPath());
    if (!file.open(QIODevice::ReadOnly)) {
        return {};
    }
    const QStringList lines =
        QString::fromUtf8(file.readAll()).split(QLatin1Char('\n'), Qt::SkipEmptyParts);
    QJsonArray entries;
    const int start = qMax(0, lines.size() - limit);
    for (int i = start; i < lines.size(); ++i) {
        const QJsonObject entry = QJsonDocument::fromJson(lines[i].toUtf8()).object();
        if (!entry.isEmpty()) {
            entries.append(entry);
        }
    }
    return entries;
}

SharedFileStore* ClientWebServer::storeFor(const QString& kind, QString* error)
{
    if (kind.isEmpty() || kind == QLatin1String("material")) {
        return &materials_;
    }
    if (kind == QLatin1String("lighting")) {
        return &lighting_;
    }
    if (kind == QLatin1String("web")) {
        return &files_;
    }
    if (error != nullptr) {
        *error = QStringLiteral("未知文件类型: %1").arg(kind);
    }
    return nullptr;
}

// 从被管理程序的 --config 参数解析播放器 ini；默认 player.ini。
QString ClientWebServer::playerConfigPath() const
{
    const ManagedAppConfig* app = currentApp();
    return app == nullptr ? QString() : configPathForApp(*app);
}

const ManagedAppConfig* ClientWebServer::currentApp() const
{
    if (service_.apps().isEmpty()) {
        return nullptr;
    }
    for (const ManagedAppConfig& app : service_.apps()) {
        if (app.id.compare(config_.role, Qt::CaseInsensitive) == 0) {
            return &app;
        }
    }
    return &service_.apps().first();
}

QString ClientWebServer::playerConfigPathForRole(const QString& role) const
{
    for (const ManagedAppConfig& app : service_.apps()) {
        if (app.id.compare(role, Qt::CaseInsensitive) == 0) {
            return configPathForApp(app);
        }
    }
    return {};
}

QString ClientWebServer::configPathForApp(const ManagedAppConfig& app) const
{
    const QStringList args = QProcess::splitCommand(app.arguments);
    QString value;
    for (int i = 0; i < args.size(); ++i) {
        if (args[i] == QLatin1String("--config") && i + 1 < args.size()) {
            value = args[i + 1];
            break;
        }
        if (args[i].startsWith(QLatin1String("--config="))) {
            value = args[i].mid(9);
            break;
        }
    }
    if (value.isEmpty()) {
        value = QStringLiteral("player.ini");
    }
    QString base = app.workDir;
    if (base.isEmpty()) {
        base = QFileInfo(config_.configPath).absolutePath();
    }
    const QFileInfo info(value);
    return info.isAbsolute() ? QDir::cleanPath(value) : QDir(base).filePath(value);
}

QJsonObject ClientWebServer::appsJson() const
{
    QJsonArray apps;
    // Web 只展示当前客户端程序（主播或分播），不列出多个。
    const ManagedAppConfig* active = currentApp();
    if (active != nullptr) {
        const ManagedAppConfig& app = *active;
        const ProcessStatus status = service_.appStatus(app);
        QJsonObject object;
        object.insert(QStringLiteral("id"), app.id);
        object.insert(QStringLiteral("guid"), app.guid);
        object.insert(QStringLiteral("name"), app.name);
        object.insert(QStringLiteral("path"), app.path);
        object.insert(QStringLiteral("version"), ProcessControl::fileVersion(app.path));
        object.insert(QStringLiteral("modifiedMs"),
                      static_cast<double>(QFileInfo(app.path).lastModified().toMSecsSinceEpoch()));
        object.insert(QStringLiteral("running"), status.running);
        object.insert(QStringLiteral("pid"), static_cast<double>(status.pid));
        apps.append(object);
    }
    QJsonObject root;
    root.insert(QStringLiteral("apps"), apps);
    root.insert(QStringLiteral("role"), config_.role);
    return root;
}

http::HttpResponse ClientWebServer::indexHtml() const
{
    static const char* kHtml = R"HTML(<!doctype html>
<html lang="zh-CN"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>SyncPlayer 设备端</title>
<style>
:root{--bg:#0f172a;--panel:#1e293b;--line:#334155;--text:#e2e8f0;--muted:#94a3b8;--accent:#38bdf8;--ok:#22c55e;--bad:#ef4444}
*{box-sizing:border-box}body{margin:0;font:14px/1.5 system-ui,"Segoe UI",sans-serif;background:var(--bg);color:var(--text)}
header{padding:14px 20px;border-bottom:1px solid var(--line);display:flex;align-items:center;gap:12px}
h1{font-size:18px;margin:0}nav button{background:transparent;border:1px solid var(--line);color:var(--text);padding:6px 14px;border-radius:6px;cursor:pointer}
nav button.active{border-color:var(--accent);color:var(--accent)}
main{padding:18px;max-width:1100px;margin:0 auto}.page{display:none}.page.active{display:block}
.row{display:flex;gap:8px;align-items:center;flex-wrap:wrap;margin-bottom:12px}
button.act{background:var(--panel);border:1px solid var(--line);color:var(--text);padding:6px 12px;border-radius:6px;cursor:pointer}
button.act:hover{border-color:var(--accent)}
button.act.kind.active{border-color:var(--accent);color:var(--accent)}
button.act.danger{color:#f87171;border-color:#7f1d1d}
button.act.cfg-target.active{border-color:var(--accent);color:var(--accent)}input[type=text],textarea,select{background:var(--panel);border:1px solid var(--line);color:var(--text);padding:7px 10px;border-radius:6px}
input[type=text]{min-width:320px}
.section{margin-bottom:18px;background:var(--panel);border:1px solid var(--line);border-radius:8px;padding:12px 16px}
.section h3{margin:0 0 10px;font-size:14px;color:var(--accent);font-weight:600}
.item{display:grid;grid-template-columns:300px 1fr;gap:14px;align-items:center;padding:5px 0}
.item span{color:var(--muted);font-family:Consolas,monospace;font-size:13px;overflow:hidden;text-overflow:ellipsis}
.item input,.item select{width:100%;min-width:0}
input.invalid{border-color:var(--bad);outline:1px solid var(--bad)}
table{width:100%;border-collapse:collapse;background:var(--panel);border:1px solid var(--line);border-radius:8px;overflow:hidden}
a{color:var(--text);text-decoration:none}a:hover{color:var(--accent);text-decoration:underline}
th,td{padding:8px 10px;border-bottom:1px solid var(--line);text-align:left;font-size:13px}th{color:var(--muted);font-weight:500}
tr:last-child td{border-bottom:none}.muted{color:var(--muted)}.ok{color:var(--ok)}.bad{color:var(--bad)}
#status{color:var(--muted);margin-left:8px}
.langs{margin-left:auto;display:flex;gap:6px}.langs button{background:transparent;border:1px solid var(--line);color:var(--muted);padding:5px 10px;border-radius:6px;cursor:pointer}
.langs button.active{border-color:var(--accent);color:var(--accent)}
</style></head><body>
<header><h1 data-i18n="title">SyncPlayer 设备端</h1><nav>
<button data-page="files" class="active" data-i18n="nav.files">文件</button>
<button data-page="apps" data-i18n="nav.apps">软件</button>
<button data-page="config" data-i18n="nav.config">配置</button>
<button data-page="logs" data-i18n="nav.logs">日志</button>
</nav><span id="status"></span>
<span class="langs"><button class="lang active" data-lang="zh">中文</button><button class="lang" data-lang="en">English</button></span></header>
<main>
<section id="files" class="page active">
  <div class="row">
    <button class="act kind active" data-kind="material" data-i18n="files.material">素材</button>
    <button class="act kind" data-kind="lighting" data-i18n="files.lighting">灯光</button>
    <span class="muted" id="fileRoot"></span>
  </div>
  <div class="row"><span class="muted" data-i18n="sync.label">素材同步</span><span id="syncState" class="muted"></span><span id="syncCounts" class="muted"></span><button class="act" id="syncNow" data-i18n="sync.now">立即同步</button></div>
  <div class="row"><input type="text" id="path" data-i18n-placeholder="files.pathPlaceholder" placeholder="子目录，如 /lighting/2026"><button class="act" id="refresh" data-i18n="common.refresh">刷新</button>
  <button class="act" id="pickUpload" data-i18n="files.upload">上传文件</button>
  <input type="file" id="uploads" multiple hidden>
  <button class="act" id="newFile" data-i18n="files.newFile">新建文件</button>
  <button class="act" id="newDir" data-i18n="files.newDir">新建文件夹</button></div>
  <table><thead><tr><th data-i18n="files.name">名称</th><th data-i18n="files.related">关联素材</th><th data-i18n="files.duration">时长</th><th data-i18n="files.size">大小</th><th data-i18n="files.modified">修改时间</th><th data-i18n="files.actions">操作</th></tr></thead><tbody id="fileRows"></tbody></table>
</section>
<section id="apps" class="page">
  <div class="row"><button class="act" id="refreshApps" data-i18n="common.refresh">刷新</button><span class="muted" data-i18n="apps.current">当前客户端程序</span></div>
  <div id="appCard" class="section"></div>
  <div class="row" style="margin-top:14px"><input type="file" id="upgradeFile"><label><input type="checkbox" id="restartAfter" checked> <span data-i18n="apps.restartAfter">升级后启动</span></label><button class="act" id="doUpgrade" data-i18n="apps.upgrade">上传并升级</button></div>
</section>
<section id="config" class="page">
  <div class="row">
    <button class="act cfg-target active" data-target="player" data-i18n="config.player">主播/分播播放器配置</button>
    <button class="act cfg-target" data-target="client" data-i18n="config.client">客户端管理配置</button>
    <button class="act" id="loadConfig" data-i18n="config.reload">重新加载</button>
    <button class="act" id="saveConfig" data-i18n="config.submit">提交</button>
    <span class="muted" id="configPath"></span>
  </div>
  <div class="row"><span class="muted" data-i18n="config.hint">只修改配置值，标题和键名不可编辑</span></div>
  <div class="row"><span class="muted" id="configTargetHint"></span></div>
  <div id="configSections"></div>
</section>
<section id="logs" class="page">
  <div class="row"><button class="act" id="refreshLogs" data-i18n="common.refresh">刷新</button><span class="muted" data-i18n="logs.hint">最近 100 条操作记录</span></div>
  <table><thead><tr><th data-i18n="logs.time">时间</th><th data-i18n="logs.action">操作</th><th data-i18n="logs.result">结果</th><th data-i18n="logs.detail">详情</th></tr></thead><tbody id="logRows"></tbody></table>
</section>
</main>
<script>
const token = new URLSearchParams(location.search).get('token') || '';
function q(url){ if(!token) return url; return url + (url.includes('?')?'&':'?') + 'token=' + encodeURIComponent(token); }
function encPath(p){ return p.split('/').filter(Boolean).map(encodeURIComponent).join('/'); }
function setStatus(t, bad){ const el=document.getElementById('status'); el.textContent=t; el.className=bad?'bad':'muted'; }
async function api(url, opts){ const r=await fetch(q(url), opts); const ct=r.headers.get('content-type')||''; return ct.includes('json') ? r.json() : r.text(); }
const I18N={
  zh:{title:'SyncPlayer 设备端','nav.files':'文件','nav.apps':'软件','nav.config':'配置','nav.logs':'日志',
    'common.refresh':'刷新','common.none':'无','common.failed':'操作失败',
    'files.material':'素材','files.lighting':'灯光','files.pathPlaceholder':'子目录，如 /lighting/2026','files.upload':'上传文件',
    'files.newFile':'新建文件','files.newDir':'新建文件夹','files.name':'名称','files.related':'关联素材',
    'files.duration':'时长','files.size':'大小','files.modified':'修改时间','files.actions':'操作',
    'files.download':'下载','files.delete':'删除','files.confirmDelete':'确定删除 {0} ？',
    'sync.label':'素材同步','sync.now':'立即同步','sync.connected':'已连接','sync.disconnected':'未连接',
    'sync.checking':'检查同步状态…','sync.counts':'素材 {0} · 灯光 {1} · 清单 v{2}',
    'apps.current':'当前客户端程序','apps.restartAfter':'升级后启动','apps.upgrade':'上传并升级',
    'apps.unconfigured':'未配置客户端程序','apps.role':'角色','apps.guid':'GUID','apps.version':'版本',
    'apps.modified':'最后修改','apps.running':'运行中','apps.stopped':'已停止','apps.start':'启动',
    'apps.stop':'停止','apps.restart':'重启',
    'config.reload':'重新加载','config.submit':'提交','config.hint':'只修改配置值，标题和键名不可编辑',
    'config.player':'主播/分播播放器配置','config.client':'客户端管理配置',
    'config.deviceRole':'设备角色',
    'config.playerHint':'播放器配置：写入主播/分播播放器的 ini（host.ini / replica.ini），提交后需重启播放端生效',
    'config.clientHint':'客户端配置：本机管理程序的连接、网页服务与受管程序配置，与播放器配置分开保存',
    'msg.playerSaved':'已写入播放器配置，重启播放端后生效',
    'logs.hint':'最近 100 条操作记录','logs.time':'时间','logs.action':'操作','logs.result':'结果',
    'logs.detail':'详情','logs.success':'成功','logs.fail':'失败',
    'role.host':'主播','role.replica':'分播','msg.global':'（全局）','msg.app':'程序：{0}','midi.default':'系统默认',
    'msg.readDirFailed':'读取目录失败','msg.updated':'已更新','msg.updateFailed':'更新失败',
    'msg.uploadFailed':'上传失败','msg.uploading':'正在上传 {0} {1}%','msg.enterFileName':'输入文件名',
    'msg.enterFolderName':'输入文件夹名称','msg.created':'创建成功','msg.createFailed':'创建失败',
    'msg.deleted':'已删除','msg.deleteFailed':'删除失败','msg.selectPackage':'请选择升级包',
    'msg.logsLoaded':'日志已加载','msg.logsFailed':'日志读取失败','msg.configLoaded':'配置已加载',
    'msg.configFailed':'读取配置失败','msg.submitted':'已提交','msg.ignored':'，忽略 {0} 项',
    'msg.invalidFormat':'配置值格式不正确：{0}','msg.invalidSample':'{0}（示例：{1}）',
    'msg.invalidName':'名称格式不正确：不能包含 / \\ : * ? " < > |',
    'files.pathInvalid':'目录格式不正确：不能包含 .. 或反斜杠',
    'msg.started':'已启动','msg.stopped':'已停止','msg.restarted':'已重启'},
  en:{title:'SyncPlayer Client','nav.files':'Files','nav.apps':'Software','nav.config':'Config','nav.logs':'Logs',
    'common.refresh':'Refresh','common.none':'None','common.failed':'Operation failed',
    'files.material':'Materials','files.lighting':'Lighting','files.pathPlaceholder':'Subdirectory, e.g. /lighting/2026','files.upload':'Upload',
    'files.newFile':'New file','files.newDir':'New folder','files.name':'Name','files.related':'Material',
    'files.duration':'Duration','files.size':'Size','files.modified':'Modified','files.actions':'Actions',
    'files.download':'Download','files.delete':'Delete','files.confirmDelete':'Delete {0}?',
    'sync.label':'Library sync','sync.now':'Sync now','sync.connected':'Connected','sync.disconnected':'Disconnected',
    'sync.checking':'Checking sync status…','sync.counts':'Materials {0} · Lighting {1} · Revision {2}',
    'apps.current':'Current client program','apps.restartAfter':'Start after upgrade','apps.upgrade':'Upload and upgrade',
    'apps.unconfigured':'No client program configured','apps.role':'Role','apps.guid':'GUID','apps.version':'Version',
    'apps.modified':'Last modified','apps.running':'Running','apps.stopped':'Stopped','apps.start':'Start',
    'apps.stop':'Stop','apps.restart':'Restart',
    'config.reload':'Reload','config.submit':'Submit','config.hint':'Only values are editable; section titles and keys are read-only',
    'config.player':'Host/Replica player config','config.client':'Client manager config',
    'config.deviceRole':'Device role',
    'config.playerHint':'Player config: writes the host/replica player ini; restart the player to apply',
    'config.clientHint':'Client config: manager connection, web service and managed program settings, stored separately from player config',
    'msg.playerSaved':'Player config saved; restart the player to apply',
    'logs.hint':'Latest 100 operations','logs.time':'Time','logs.action':'Action','logs.result':'Result',
    'logs.detail':'Detail','logs.success':'Success','logs.fail':'Failed',
    'role.host':'Host','role.replica':'Replica','msg.global':'(global)','msg.app':'Program: {0}','midi.default':'System default',
    'msg.readDirFailed':'Failed to read directory','msg.updated':'Updated','msg.updateFailed':'Update failed',
    'msg.uploadFailed':'Upload failed','msg.uploading':'Uploading {0} {1}%','msg.enterFileName':'Enter file name',
    'msg.enterFolderName':'Enter folder name','msg.created':'Created','msg.createFailed':'Create failed',
    'msg.deleted':'Deleted','msg.deleteFailed':'Delete failed','msg.selectPackage':'Select an upgrade package',
    'msg.logsLoaded':'Logs loaded','msg.logsFailed':'Failed to load logs','msg.configLoaded':'Config loaded',
    'msg.configFailed':'Failed to load config','msg.submitted':'Submitted','msg.ignored':', {0} ignored',
    'msg.invalidFormat':'Invalid value format: {0}','msg.invalidSample':'{0} (e.g. {1})',
    'msg.invalidName':'Invalid name: must not contain / \\ : * ? " < > |',
    'files.pathInvalid':'Invalid directory: must not contain .. or backslash',
    'msg.started':'Started','msg.stopped':'Stopped','msg.restarted':'Restarted'}
};
let lang=localStorage.getItem('sp_lang')||'zh';
function t(key, ...args){ let s=(I18N[lang]&&I18N[lang][key])||(I18N.zh[key])||key; args.forEach((v,i)=>{s=s.replace('{'+i+'}',v);}); return s; }
const SERVER_EN={'文件已存在':'File already exists','创建失败（父目录不存在或无权限）':'Create failed (missing parent or permission denied)','不能删除根目录':'Cannot delete the root directory','目录不存在':'Directory does not exist','路径越界':'Path is outside the allowed root','灯光文件不存在':'Lighting file does not exist','素材文件不存在':'Material file does not exist','灯光 index.json 不存在':'Lighting index.json not found','index.json 中未找到该灯光文件':'Lighting file not found in index.json','未知文件类型':'Unknown file type','文件不存在':'File not found','目标目录不存在':'Target directory does not exist','文件已在当前目录':'File is already in the current directory','目标文件已存在':'Target file already exists','复制文件失败':'Failed to copy file','已导出到当前目录':'Exported to the current directory'};
function localizedDetail(r, okKey){
  if(r && r.ok) return t(okKey);
  let d=(r&&r.detail)||t('common.failed');
  if(lang==='en'){ for(const k in SERVER_EN){ if(d.indexOf(k)===0) return d.replace(k,SERVER_EN[k]); } }
  return d;
}
const SECTION_ZH={manager:'管理端',client:'客户端',web:'网页服务',player:'播放器',snapshot:'快照',timecode:'时间码',lighting:'灯光',ui:'界面'};
const KEY_ZH={mode:'工作模式',managerHost:'管理端地址',managerPort:'管理端端口',deviceId:'设备ID',deviceName:'设备名称',role:'角色',heartbeatMs:'心跳间隔(ms)',downloadDir:'下载目录',materialDir:'素材目录',lightingDir:'灯光目录',name:'名称',guid:'身份GUID',path:'程序路径',args:'启动参数',workDir:'工作目录',autoStart:'自动启动',autoRestart:'自动重启',enabled:'启用',bindAddress:'监听地址',port:'端口',root:'根目录',token:'令牌',controlPipe:'控制管道',configPath:'配置文件',serverHost:'服务端地址',serverPort:'服务端端口',discover:'自动发现',roomId:'房间号',mac:'设备标识',cacheDir:'缓存目录',serverPort2:'备用端口',filePort:'文件通道端口',instance:'实例序号',autoReconnect:'断线重连',autoPlay:'自动播放',autoSelectPlaylist:'自动选中播放列表',manualSwitchEnabled:'允许手动切换',replicaControlEnabled:'分播控制开关',intervalMs:'周期(ms)',ip:'目标地址',outputs:'输出方式',midiDevice:'MIDI设备',source:'灯光来源',sourceDir:'灯光源目录',artnetTarget:'Art-Net目标',dmxPort:'DMX串口',dmxBaud:'DMX波特率',dmxUniverse:'DMX Universe',startFullscreen:'启动全屏',topmost:'窗口置顶',toolbarAutoHide:'自动隐藏工具栏',opaqueWindow:'不透明窗口',sessionId:'会话ID',epoch:'代次',lastControlRev:'最后控制版本'};
function sectionLabel(name){
  if(!name) return t('msg.global');
  if(lang==='zh'){
    if(SECTION_ZH[name]) return SECTION_ZH[name];
    if(name.indexOf('app-')===0){ const id=name.slice(4); return t('msg.app', (currentApp&&currentApp.id===id)?currentApp.name:id); }
  }
  return name;
}
const KEY_ZH_SCOPED={
  'player/name':'播放器名称','player/role':'播放器角色','player/materialDir':'播放器素材目录',
  'player/cacheDir':'播放器缓存目录',
  'snapshot/intervalMs':'快照周期(ms)',
  'timecode/port':'时间码UDP端口','timecode/ip':'时间码目标地址','timecode/intervalMs':'时间码周期(ms)',
  'timecode/enabled':'启用时间码',
  'lighting/cacheDir':'灯光缓存目录','lighting/enabled':'启用灯光',
  'client/role':'设备角色','client/materialDir':'素材列表根目录','client/lightingDir':'灯光列表根目录',
  'client/token':'连接令牌',
  'web/port':'网页端口','web/token':'网页令牌','web/root':'网页根目录','web/enabled':'启用网页服务'
};
const KEY_ZH_APP={name:'程序名称',guid:'程序GUID',path:'程序路径',args:'启动参数',workDir:'程序工作目录',autoStart:'程序自动启动',autoRestart:'程序自动重启'};
function keyLabel(key, section){
  if(lang!=='zh') return key;
  const scoped=(section||'')+'/'+key;
  if(KEY_ZH_SCOPED[scoped]) return KEY_ZH_SCOPED[scoped];
  if(section&&section.indexOf('app-')===0&&KEY_ZH_APP[key]) return KEY_ZH_APP[key];
  return KEY_ZH[key]||key;
}
const OPTION_ZH={host:'主播',replica:'分播',true:'是',false:'否',file:'文件',udp:'UDP',slot:'进程内',midi:'MIDI',manager:'管理端',client:'设备端'};
function optionLabel(value){ return lang==='zh' ? (OPTION_ZH[value]||value) : value; }
function applyLang(){
  document.documentElement.lang=lang==='zh'?'zh-CN':'en';
  document.title=t('title');
  document.querySelectorAll('[data-i18n]').forEach(el=>{ el.textContent=t(el.dataset.i18n); });
  document.querySelectorAll('[data-i18n-placeholder]').forEach(el=>{ el.placeholder=t(el.dataset.i18nPlaceholder); });
  document.querySelectorAll('.lang').forEach(b=>b.classList.toggle('active',b.dataset.lang===lang));
  if(document.getElementById('files').classList.contains('active')) loadFiles(currentPaths[fileKind]);
  if(document.getElementById('apps').classList.contains('active')) loadApps();
  if(document.getElementById('config').classList.contains('active')) loadConfig();
  if(document.getElementById('logs').classList.contains('active')) loadLogs();
}
document.querySelectorAll('.lang').forEach(b=>b.onclick=()=>{ lang=b.dataset.lang; localStorage.setItem('sp_lang',lang); applyLang(); });
let fileKind='material';
let configTarget='player';
const currentPaths={material:'',lighting:''};
let currentApp=null;
let materialOptions=[];
async function loadMaterialOptions(){
  const d=await api('/api/files/list?kind=material&path=');
  materialOptions=(d.ok?d.entries:[]).filter(e=>!e.isDir).map(e=>e.name);
}
async function loadSyncStatus(){
  try{
    const d=await api('/api/sync/status');
    const st=document.getElementById('syncState'); if(!st) return;
    if(!d.ok){ st.textContent=t('common.failed'); st.className='bad'; return; }
    st.textContent=d.connected?t('sync.connected'):t('sync.disconnected');
    st.className=d.connected?'ok':'bad';
    document.getElementById('syncCounts').textContent=t('sync.counts',d.materials||0,d.lighting||0,d.revision||0);
  }catch(e){}
}
function fmtDuration(us){
  if(!us||us<=0) return '-';
  let total=Math.round(us/1000000), h=Math.floor(total/3600), m=Math.floor((total%3600)/60), s=total%60;
  const mm=(h>0&&m<10?'0':'')+m, ss=(s<10?'0':'')+s;
  return (h>0?h+':':'')+mm+':'+ss;
}
async function exportToCurrent(path, name){
  const r=await api('/api/files/export',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({kind:fileKind,path:path,dir:currentPaths[fileKind],name:name||''})});
  let detail=(r&&r.detail)||t('common.failed');
  if(lang==='en') detail=SERVER_EN[detail]||detail;
  setStatus(detail,!r.ok);
  if(r.ok) loadFiles(currentPaths[fileKind]);
}
async function loadFiles(p){
  loadSyncStatus();
  const data=await api('/api/files/list?kind='+encodeURIComponent(fileKind)+'&path='+encodeURIComponent(p||''));
  if(!data.ok){ setStatus(localizedDetail(data,'msg.readDirFailed'),true); return; }
  if(fileKind==='lighting') await loadMaterialOptions();
  currentPaths[fileKind]=data.path||''; document.getElementById('path').value='/'+currentPaths[fileKind];
  const rows=document.getElementById('fileRows'); rows.innerHTML='';
  if(data.parent!==undefined && currentPaths[fileKind]!==''){ const tr=document.createElement('tr'); tr.innerHTML='<td colspan="6"><a href="#" data-dir="'+data.parent+'">..</a></td>'; rows.appendChild(tr); }
  for(const e of data.entries){
    const tr=document.createElement('tr');
    const nameTd=document.createElement('td');
    if(e.isDir){
      const a=document.createElement('a'); a.href='#'; a.textContent=e.name+'/';
      a.onclick=ev=>{ev.preventDefault();loadFiles(e.path);};
      nameTd.appendChild(a);
    }else{
      const a=document.createElement('a');
      a.href='#'; a.textContent=e.name;
      a.onclick=ev=>{ev.preventDefault();exportToCurrent(e.path,e.name);};
      nameTd.appendChild(a);
    }
    const sizeTd=document.createElement('td'); sizeTd.textContent=e.isDir?'-':(e.sizeBytes/1024).toFixed(1)+' KB';
    const materialTd=document.createElement('td');
    if(fileKind==='lighting' && !e.isDir){
      const sel=document.createElement('select');
      const none=document.createElement('option'); none.value=''; none.textContent=t('common.none'); sel.appendChild(none);
      const values=materialOptions.slice();
      if(e.material && !values.includes(e.material)) values.push(e.material);
      for(const m of values){ const o=document.createElement('option'); o.value=m; o.textContent=m; sel.appendChild(o); }
      sel.value=e.material||'';
      sel.onchange=async()=>{
        const r=await api('/api/lighting/associate',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({file:e.path,material:sel.value})});
        setStatus(localizedDetail(r,'msg.updated'),!r.ok);
        if(r.ok) loadFiles(currentPaths[fileKind]); else sel.value=e.material||'';
      };
      materialTd.appendChild(sel);
    }else{
      materialTd.textContent='-';
    }
    const timeTd=document.createElement('td'); timeTd.textContent=new Date(e.modifiedMs).toLocaleString();
    const durationTd=document.createElement('td'); durationTd.textContent=e.isDir?'-':fmtDuration(e.durationUs);
    const actTd=document.createElement('td');
    if(!e.isDir){
      const dl=document.createElement('button'); dl.className='act'; dl.textContent=t('files.download');
      dl.onclick=()=>exportToCurrent(e.path,e.name);
      actTd.appendChild(dl);
    }
    const del=document.createElement('button'); del.className='act danger'; del.textContent=t('files.delete');
    del.style.marginLeft='6px';
    del.onclick=async()=>{
      if(!confirm(t('files.confirmDelete',e.path))) return;
      const r=await api('/api/files/delete',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({kind:fileKind,path:e.path})});
      setStatus(localizedDetail(r,'msg.deleted'),!r.ok);
      if(r.ok) loadFiles(currentPaths[fileKind]);
    };
    actTd.appendChild(del);
    tr.appendChild(nameTd); tr.appendChild(materialTd); tr.appendChild(durationTd); tr.appendChild(sizeTd); tr.appendChild(timeTd); tr.appendChild(actTd);
    rows.appendChild(tr);
  }
}
async function uploadOne(file, dir, kind){
  const type=kind||fileKind;
  const chunk=512*1024;
  for(let off=0;off<file.size;off+=chunk){
    const body=file.slice(off,off+chunk);
    const r=await fetch(q('/api/files/upload?path='+encPath((dir?dir+'/':'')+file.name)+'&offset='+off+'&kind='+encodeURIComponent(type)),{method:'POST',body});
    if(!r.ok) throw new Error(t('msg.uploadFailed')+' HTTP '+r.status);
    setStatus(t('msg.uploading',file.name,(Math.min(off+chunk,file.size)*100/file.size).toFixed(0)));
  }
}
document.querySelectorAll('button.kind').forEach(b=>b.onclick=()=>{
  fileKind=b.dataset.kind;
  document.querySelectorAll('button.kind').forEach(x=>x.classList.toggle('active',x===b));
  loadFiles(currentPaths[fileKind]);
});
document.getElementById('pickUpload').onclick=()=>document.getElementById('uploads').click();
document.getElementById('uploads').onchange=async ev=>{
  for(const f of ev.target.files){ try{ await uploadOne(f,currentPaths[fileKind]); }catch(e){ setStatus(e.message,true); } }
  ev.target.value=''; loadFiles(currentPaths[fileKind]);
};
async function createEntry(isDir){
  const name=prompt(isDir?t('msg.enterFolderName'):t('msg.enterFileName'));
  if(!name) return;
  const clean=name.trim();
  if(!/^[^\\\/:*?"<>|]{1,128}$/.test(clean)||clean==='.'||clean==='..'){ setStatus(t('msg.invalidName'),true); return; }
  const rel=(currentPaths[fileKind]?currentPaths[fileKind]+'/':'')+clean;
  const r=await api('/api/files/create',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({kind:fileKind,path:rel,isDir})});
  setStatus(localizedDetail(r,'msg.created'),!r.ok);
  if(r.ok) loadFiles(currentPaths[fileKind]);
}
document.getElementById('newFile').onclick=()=>createEntry(false);
document.getElementById('newDir').onclick=()=>createEntry(true);
function pathInputOk(){
  const el=document.getElementById('path');
  const v=(el.value||'').trim();
  const ok=!/\\|(^|\/)\.\.(\/|$)/.test(v);
  el.classList.toggle('invalid',!ok);
  if(!ok) setStatus(t('files.pathInvalid'),true);
  return ok;
}
document.getElementById('refresh').onclick=()=>{ if(!pathInputOk()) return; loadFiles(document.getElementById('path').value.replace(/^\/+/,'')); };
document.getElementById('path').onkeydown=ev=>{ if(ev.key==='Enter'&&pathInputOk()) loadFiles(ev.target.value.replace(/^\/+/,'')); };
async function loadApps(){
  const data=await api('/api/apps');
  const card=document.getElementById('appCard'); card.innerHTML='';
  const a=(data.apps||[])[0];
  if(!a){ currentApp=null; card.textContent=t('apps.unconfigured'); return; }
  currentApp=a;
  const roleMap={host:t('role.host'),replica:t('role.replica')};
  const title=document.createElement('h3'); title.textContent=a.name; card.appendChild(title);
  const guid=document.createElement('div'); guid.className='muted';
  guid.textContent=t('apps.role')+'：'+(roleMap[data.role]||data.role||'-')+'　'+t('apps.guid')+'：'+(a.guid||'-')+'　'+t('apps.version')+'：'+(a.version||'-')+'　'+t('apps.modified')+'：'+(a.modifiedMs?new Date(a.modifiedMs).toLocaleString():'-');
  card.appendChild(guid);
  const path=document.createElement('div'); path.className='muted'; path.textContent=a.path; card.appendChild(path);
  const state=document.createElement('div'); state.className=a.running?'ok':'bad'; state.style.marginTop='8px';
  state.textContent=(a.running?t('apps.running'):t('apps.stopped'))+'　PID：'+a.pid;
  card.appendChild(state);
  const row=document.createElement('div'); row.className='row'; row.style.marginTop='10px';
  for(const act of [[t('apps.start'),'start','msg.started'],[t('apps.stop'),'stop','msg.stopped'],[t('apps.restart'),'restart','msg.restarted']]){
    const b=document.createElement('button'); b.className='act'; b.textContent=act[0];
    b.onclick=async()=>{ const r=await api('/api/apps/'+encodeURIComponent(a.id)+'/'+act[1],{method:'POST'}); setStatus(localizedDetail(r,act[2]),!r.ok); loadApps(); };
    row.appendChild(b);
  }
  card.appendChild(row);
}
document.getElementById('refreshApps').onclick=loadApps;
document.getElementById('doUpgrade').onclick=async()=>{
  const file=document.getElementById('upgradeFile').files[0];
  if(!currentApp||!file){ setStatus(t('msg.selectPackage'),true); return; }
  try{
    const rel='.updates/'+file.name; await uploadOne(file,'.updates','web');
    const r=await api('/api/apps/'+encodeURIComponent(currentApp.id)+'/upgrade',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({source:rel,restart:document.getElementById('restartAfter').checked})});
    setStatus(localizedDetail(r,'msg.updated'), !r.ok); loadApps();
  }catch(e){ setStatus(e.message,true); }
};
async function loadLogs(){
  const data=await api('/api/logs?limit=100');
  const rows=document.getElementById('logRows'); rows.innerHTML='';
  if(!data.ok){ setStatus(t('msg.logsFailed'),true); return; }
  for(const e of data.entries.slice().reverse()){
    const tr=document.createElement('tr');
    const time=document.createElement('td'); time.textContent=new Date(e.time).toLocaleString();
    const action=document.createElement('td'); action.textContent=e.action||'';
    const result=document.createElement('td');
    result.innerHTML=e.ok?'<span class="ok">'+t('logs.success')+'</span>':'<span class="bad">'+t('logs.fail')+'</span>';
    const detail=document.createElement('td'); detail.textContent=e.detail||'';
    tr.appendChild(time); tr.appendChild(action); tr.appendChild(result); tr.appendChild(detail);
    rows.appendChild(tr);
  }
  setStatus(t('msg.logsLoaded'));
}
document.getElementById('refreshLogs').onclick=loadLogs;
// 校验单个文本输入：空值不校验，非空按服务端下发的正则检查格式。
function validateControl(el){
  if(!el||el.tagName!=='INPUT') return true;
  const v=(el.value||'').trim();
  const p=el.dataset.pattern||'';
  let ok=true;
  if(v&&p){ try{ ok=new RegExp(p).test(v); }catch(e){ ok=true; } }
  el.classList.toggle('invalid',!ok);
  return ok;
}
function updateConfigHint(){
  const el=document.getElementById('configTargetHint');
  if(el) el.textContent=t(configTarget==='player'?'config.playerHint':'config.clientHint');
}
async function loadConfig(){
  updateConfigHint();
  const data=await api('/api/config?target='+encodeURIComponent(configTarget));
  const pathEl=document.getElementById('configPath');
  if(!data.ok){
    document.getElementById('configSections').innerHTML='';
    pathEl.textContent='';
    setStatus(localizedDetail(data,'msg.configFailed'),true);
    return;
  }
  pathEl.textContent=data.path||'';
  const box=document.getElementById('configSections'); box.innerHTML='';
  if(data.target==='player'){
    const roleCard=document.createElement('div'); roleCard.className='section';
    const roleTitle=document.createElement('h3'); roleTitle.textContent=t('config.deviceRole');
    const roleRow=document.createElement('label'); roleRow.className='item';
    const roleKey=document.createElement('span'); roleKey.textContent=t('config.deviceRole');
    const roleSel=document.createElement('select'); roleSel.id='roleSelect';
    for(const value of ['host','replica']){
      const option=document.createElement('option'); option.value=value; option.textContent=t('role.'+value);
      roleSel.appendChild(option);
    }
    roleSel.value=data.role||'host';
    roleRow.appendChild(roleKey); roleRow.appendChild(roleSel);
    roleCard.appendChild(roleTitle); roleCard.appendChild(roleRow);
    box.appendChild(roleCard);
  }
  for(const sec of data.sections){
    const card=document.createElement('div'); card.className='section';
    const title=document.createElement('h3'); title.textContent=sectionLabel(sec.name); card.appendChild(title);
    for(const it of sec.items){
      // 设备角色已单独放在播放器配置顶部，不再重复显示 [player] role。
      if(configTarget==='player' && sec.name==='player' && it.key==='role') continue;
      const row=document.createElement('label'); row.className='item';
      const key=document.createElement('span'); key.textContent=keyLabel(it.key,sec.name); key.title=it.key;
      let control;
      if(it.options && it.options.length){
        control=document.createElement('select');
        const values=it.options.slice();
        if(!values.includes(it.value)) values.push(it.value);
        const optionLabels=it.optionLabels||{};
        for(const v of values){
          let label;
          if(v==='-1') label=(values.length<=1?t('common.none'):t('midi.default'));
          else label=optionLabels[v]||optionLabel(v);
          const option=document.createElement('option'); option.value=v; option.textContent=label;
          if(v===it.value) option.selected=true;
          control.appendChild(option);
        }
        control.value=it.value;
      }else{
        control=document.createElement('input'); control.type='text'; control.value=it.value;
        if(it.placeholder) control.placeholder=it.placeholder;
        control.title=it.placeholder||'';
        control.dataset.pattern=it.pattern||'';
        control.dataset.sample=it.placeholder||'';
        control.onblur=()=>validateControl(control);
        control.oninput=()=>{ if(control.classList.contains('invalid')) validateControl(control); };
      }
      control.dataset.section=sec.name; control.dataset.key=it.key;
      row.appendChild(key); row.appendChild(control); card.appendChild(row);
    }
    box.appendChild(card);
  }
  setStatus(t('msg.configLoaded'));
}
document.querySelectorAll('.cfg-target').forEach(b=>b.onclick=()=>{
  configTarget=b.dataset.target;
  document.querySelectorAll('.cfg-target').forEach(x=>x.classList.toggle('active',x===b));
  loadConfig();
});
document.getElementById('loadConfig').onclick=loadConfig;
document.getElementById('saveConfig').onclick=async()=>{
  const controls=[...document.querySelectorAll('#configSections input, #configSections select')].filter(c=>c.dataset.section&&c.dataset.key);
  const bad=controls.filter(c=>!validateControl(c));
  if(bad.length){
    const detail=bad.map(c=>t('msg.invalidSample', sectionLabel(c.dataset.section)+'/'+keyLabel(c.dataset.key,c.dataset.section), c.dataset.sample||'-')).join('；');
    setStatus(t('msg.invalidFormat',detail),true);
    bad[0].focus();
    return;
  }
  const items=controls.map(i=>({section:i.dataset.section,key:i.dataset.key,value:i.value}));
  const payload={items,target:configTarget};
  if(configTarget==='player'){
    const roleSel=document.getElementById('roleSelect');
    if(roleSel) payload.role=roleSel.value;
  }
  const r=await api('/api/config',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify(payload)});
  let text=localizedDetail(r, configTarget==='player'?'msg.playerSaved':'msg.submitted');
  if(r.ignored) text+=t('msg.ignored',r.ignored);
  setStatus(text,!r.ok);
};
document.querySelectorAll('nav button').forEach(b=>b.onclick=()=>{
  document.querySelectorAll('nav button').forEach(x=>x.classList.remove('active')); b.classList.add('active');
  document.querySelectorAll('.page').forEach(p=>p.classList.remove('active'));
  document.getElementById(b.dataset.page).classList.add('active');
  if(b.dataset.page==='files') loadFiles(currentPaths[fileKind]);
  if(b.dataset.page==='apps') loadApps();
  if(b.dataset.page==='config') loadConfig();
  if(b.dataset.page==='logs') loadLogs();
});
document.getElementById('syncNow').onclick=async()=>{
  const btn=document.getElementById('syncNow'); btn.disabled=true;
  try{
    await api('/api/sync/refresh',{method:'POST'});
    await loadSyncStatus();
    await loadFiles(currentPaths[fileKind]);
  } finally { btn.disabled=false; }
};
setInterval(()=>{ if(document.getElementById('files').classList.contains('active')) loadSyncStatus(); },5000);
loadFiles(''); loadApps(); loadConfig(); applyLang();
</script></body></html>)HTML";
    http::HttpResponse response;
    response.status = 200;
    response.contentType = "text/html; charset=utf-8";
    response.body = kHtml;
    return response;
}

} // namespace syncplayer::manager
