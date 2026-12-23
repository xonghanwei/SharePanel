#include "spoolapi.h"

#include <QDateTime>
#include <QFile>
#include <QHostAddress>
#include <QJsonArray>
#include <QJsonDocument>
#include <QList>
#include <QSslCertificate>
#include <QSslError>
#include <QSslKey>
#include <QSslSocket>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>
#include <QUrl>

#include <functional>

#include "log.h"
#include "protocol.h"
#include "relayserver.h"
#include "spoolstore.h"

namespace {

constexpr int kMaxHeaderBytes = 32 * 1024;
constexpr int kMaxBodyBytes = 8 * 1024 * 1024;
constexpr qint64 kRestTsWindowMs = 300 * 1000;
constexpr char kRestMacPrefix[] = "fsrest1:";

qint64 nowMs()
{
    return QDateTime::currentMSecsSinceEpoch();
}

QString reasonPhrase(int status)
{
    switch (status) {
    case 200:
        return QStringLiteral("OK");
    case 201:
        return QStringLiteral("Created");
    case 204:
        return QStringLiteral("No Content");
    case 400:
        return QStringLiteral("Bad Request");
    case 401:
        return QStringLiteral("Unauthorized");
    case 403:
        return QStringLiteral("Forbidden");
    case 404:
        return QStringLiteral("Not Found");
    case 409:
        return QStringLiteral("Conflict");
    case 413:
        return QStringLiteral("Payload Too Large");
    case 500:
        return QStringLiteral("Internal Server Error");
    case 503:
        return QStringLiteral("Service Unavailable");
    default:
        return QStringLiteral("Error");
    }
}

QString percentDecode(const QString &text)
{
    return QUrl::fromPercentEncoding(text.toUtf8());
}

QSslKey loadPrivateKey(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return QSslKey();
    const QByteArray data = file.readAll();
    QSslKey key(data, QSsl::Rsa, QSsl::Pem, QSsl::PrivateKey);
    if (key.isNull())
        key = QSslKey(data, QSsl::Ec, QSsl::Pem, QSsl::PrivateKey);
    return key;
}

QHash<QString, QString> parseQuery(const QString &query)
{
    QHash<QString, QString> result;
    const QStringList pairs = query.split(QLatin1Char('&'), Qt::SkipEmptyParts);
    for (const QString &pair : pairs) {
        const int equal = pair.indexOf(QLatin1Char('='));
        if (equal < 0)
            result.insert(percentDecode(pair), QString());
        else
            result.insert(percentDecode(pair.left(equal)), percentDecode(pair.mid(equal + 1)));
    }
    return result;
}

QJsonObject parseJsonObject(const QByteArray &body, bool *ok)
{
    QJsonParseError error{};
    const QJsonDocument document = QJsonDocument::fromJson(body, &error);
    if (ok)
        *ok = error.error == QJsonParseError::NoError && document.isObject();
    return document.object();
}

class DescriptorServer : public QTcpServer
{
public:
    explicit DescriptorServer(std::function<void(qintptr)> handler, QObject *parent = nullptr)
        : QTcpServer(parent)
        , m_handler(std::move(handler))
    {
    }

protected:
    void incomingConnection(qintptr descriptor) override { m_handler(descriptor); }

private:
    std::function<void(qintptr)> m_handler;
};

} // namespace

struct SpoolApi::Conn : public QObject {
    QAbstractSocket *socket = nullptr;
    QByteArray in;
    QString method;
    QString target;
    QHash<QString, QString> headers;
    qint64 contentLength = 0;
    QByteArray body;
    bool headersDone = false;
    bool handled = false;
    bool finished = false;

    explicit Conn(QObject *parent)
        : QObject(parent)
    {
    }
};

SpoolApi::SpoolApi(const CloudConfig &config, MetaDb *db, SpoolStore *store, RelayServer *relay,
                   bool admin, QObject *parent)
    : QObject(parent)
    , m_config(config)
    , m_db(db)
    , m_store(store)
    , m_relay(relay)
    , m_admin(admin)
{
}

SpoolApi::~SpoolApi()
{
    stop();
}

bool SpoolApi::start(quint16 port, const QString &bindAddress, QString *error)
{
    m_port = port;

    if (m_config.hasTls()) {
        const QList<QSslCertificate> chain = QSslCertificate::fromPath(m_config.certFile);
        QSslKey key = loadPrivateKey(m_config.keyFile);
        if (chain.isEmpty() || key.isNull()) {
            if (error)
                *error = QStringLiteral("证书或私钥加载失败");
            return false;
        }
        m_sslConfig = QSslConfiguration::defaultConfiguration();
        m_sslConfig.setLocalCertificate(chain.first());
        m_sslConfig.setLocalCertificateChain(chain);
        m_sslConfig.setPrivateKey(key);
        m_sslConfig.setPeerVerifyMode(QSslSocket::VerifyNone);
        m_sslConfig.setProtocol(QSsl::TlsV1_2OrLater);
        m_tls = true;
    }

    m_server = new DescriptorServer([this](qintptr descriptor) { acceptDescriptor(descriptor); },
                                    this);
    if (!m_server->listen(QHostAddress(bindAddress), port)) {
        if (error)
            *error = QStringLiteral("%1:%2 监听失败：%3")
                         .arg(bindAddress)
                         .arg(port)
                         .arg(m_server->errorString());
        delete m_server;
        m_server = nullptr;
        return false;
    }
    Log::info(Log::listenerScope(),
              QStringLiteral("[CLOUD_HTTP] %1%2:%3 已监听")
                  .arg(m_admin ? QStringLiteral("管理接口 ") : QStringLiteral("暂存接口 "))
                  .arg(bindAddress)
                  .arg(port));
    return true;
}

void SpoolApi::stop()
{
    if (m_server) {
        m_server->close();
        m_server->deleteLater();
        m_server = nullptr;
    }
    const QVector<Conn *> conns = m_conns;
    for (Conn *conn : conns) {
        if (!conn)
            continue;
        if (conn->socket) {
            conn->socket->abort();
            conn->socket->deleteLater();
            conn->socket = nullptr;
        }
        conn->deleteLater();
    }
    m_conns.clear();
}

void SpoolApi::acceptDescriptor(qintptr descriptor)
{
    auto *conn = new Conn(this);
    if (m_tls) {
        auto *ssl = new QSslSocket(conn);
        ssl->setSslConfiguration(m_sslConfig);
        if (!ssl->setSocketDescriptor(descriptor)) {
            conn->deleteLater();
            return;
        }
        conn->socket = ssl;
        connect(ssl, QOverload<const QList<QSslError> &>::of(&QSslSocket::sslErrors), conn,
                [ssl](const QList<QSslError> &errors) { ssl->ignoreSslErrors(errors); });
        ssl->startServerEncryption();
    } else {
        auto *socket = new QTcpSocket(conn);
        if (!socket->setSocketDescriptor(descriptor)) {
            conn->deleteLater();
            return;
        }
        conn->socket = socket;
    }

    m_conns.append(conn);
    connect(conn->socket, &QAbstractSocket::readyRead, conn, [this, conn]() { onReadyRead(conn); });
    connect(conn->socket, &QAbstractSocket::disconnected, conn, [this, conn]() {
        m_conns.removeOne(conn);
        if (conn->socket) {
            conn->socket->deleteLater();
            conn->socket = nullptr;
        }
        conn->deleteLater();
    });
}

void SpoolApi::onReadyRead(Conn *conn)
{
    if (!conn || !conn->socket || conn->handled)
        return;
    conn->in.append(conn->socket->readAll());

    if (!conn->headersDone) {
        const int split = conn->in.indexOf("\r\n\r\n");
        if (split < 0) {
            if (conn->in.size() > kMaxHeaderBytes) {
                respondError(conn, 400, QStringLiteral("bad_request"),
                             QStringLiteral("请求头过大"));
            }
            return;
        }
        if (split > kMaxHeaderBytes) {
            respondError(conn, 400, QStringLiteral("bad_request"), QStringLiteral("请求头过大"));
            return;
        }

        const QByteArray head = conn->in.left(split);
        conn->in.remove(0, split + 4);
        const QList<QByteArray> lines = head.split('\n');
        if (lines.isEmpty()) {
            respondError(conn, 400, QStringLiteral("bad_request"), QStringLiteral("空请求"));
            return;
        }
        const QList<QByteArray> requestLine =
            lines.first().trimmed().split(' ');
        if (requestLine.size() < 3) {
            respondError(conn, 400, QStringLiteral("bad_request"),
                         QStringLiteral("请求行非法"));
            return;
        }
        conn->method = QString::fromLatin1(requestLine.at(0)).toUpper();
        conn->target = QString::fromUtf8(requestLine.at(1));
        for (int i = 1; i < lines.size(); ++i) {
            const QByteArray line = lines.at(i).trimmed();
            if (line.isEmpty())
                continue;
            const int colon = line.indexOf(':');
            if (colon <= 0)
                continue;
            const QString name = QString::fromLatin1(line.left(colon)).trimmed().toLower();
            conn->headers.insert(name, QString::fromLatin1(line.mid(colon + 1)).trimmed());
        }
        bool ok = false;
        conn->contentLength =
            conn->headers.value(QStringLiteral("content-length")).toLongLong(&ok);
        if (!ok)
            conn->contentLength = 0;
        if (conn->contentLength < 0 || conn->contentLength > kMaxBodyBytes) {
            respondError(conn, 413, QStringLiteral("no_space"), QStringLiteral("请求体过大"));
            return;
        }
        conn->headersDone = true;
    }

    if (conn->in.size() < conn->contentLength)
        return;

    conn->body = conn->in.left(static_cast<int>(conn->contentLength));
    conn->handled = true;

    QString path = conn->target;
    QString query;
    const int question = path.indexOf(QLatin1Char('?'));
    if (question >= 0) {
        query = path.mid(question + 1);
        path = path.left(question);
    }
    dispatch(conn, conn->method, percentDecode(path), parseQuery(query), conn->body);
}

void SpoolApi::dispatch(Conn *conn, const QString &method, const QString &path,
                        const QHash<QString, QString> &query, const QByteArray &body)
{
    if (path == QLatin1String("/healthz")) {
        QJsonObject object;
        object.insert(QStringLiteral("ok"), true);
        object.insert(QStringLiteral("service"), QStringLiteral("FileServerCloud"));
        object.insert(QStringLiteral("tls"), m_tls);
        object.insert(QStringLiteral("ts"), static_cast<double>(nowMs()));
        if (m_relay) {
            const QJsonObject state = m_relay->stateJson();
            object.insert(QStringLiteral("sessionsOnline"),
                          state.value(QStringLiteral("online")).toArray().size());
        }
        respondJson(conn, 200, object);
        return;
    }
    if (path == QLatin1String("/metrics")) {
        QString text = m_relay ? m_relay->metricsText() : QString();
        respond(conn, 200, text.toUtf8(), QStringLiteral("text/plain; version=0.0.4"));
        return;
    }
    if (m_admin) {
        if (!path.startsWith(QLatin1String("/admin"))) {
            respondError(conn, 404, QStringLiteral("not_found"), QStringLiteral("未知路径"));
            return;
        }
        handleAdmin(conn, method, path, query, body);
        return;
    }
    handleSpool(conn, method, path, query, body);
}

bool SpoolApi::authenticate(Conn *conn, const QString &method, const QString &path, QString *sn,
                            QString *error) const
{
    const QString header = conn->headers.value(QStringLiteral("authorization"));
    if (!header.startsWith(QLatin1String("FSSN"))) {
        if (error)
            *error = QStringLiteral("缺少 Authorization: FSSN 头");
        return false;
    }
    QHash<QString, QString> fields;
    const QStringList parts = header.mid(4).split(QLatin1Char(','), Qt::SkipEmptyParts);
    for (const QString &part : parts) {
        const QString trimmed = part.trimmed();
        const int equal = trimmed.indexOf(QLatin1Char('='));
        if (equal <= 0)
            continue;
        fields.insert(trimmed.left(equal).trimmed(), trimmed.mid(equal + 1).trimmed());
    }
    const QString nodeSn = fields.value(QStringLiteral("sn"));
    const QString tsText = fields.value(QStringLiteral("ts"));
    const QString mac = fields.value(QStringLiteral("mac"));
    if (nodeSn.isEmpty() || tsText.isEmpty() || mac.isEmpty()) {
        if (error)
            *error = QStringLiteral("Authorization 头缺少 sn/ts/mac");
        return false;
    }
    bool ok = false;
    const qint64 ts = tsText.toLongLong(&ok);
    if (!ok || qAbs(nowMs() - ts) > kRestTsWindowMs) {
        if (error)
            *error = QStringLiteral("时间戳超出允许窗口");
        return false;
    }
    const CloudNode node = m_db->node(nodeSn);
    if (node.sn.isEmpty() || !node.enabled) {
        if (error)
            *error = QStringLiteral("节点未登记或已停用");
        return false;
    }
    const QByteArray input = QByteArray(kRestMacPrefix) + nodeSn.toUtf8() + ':'
                             + method.toUtf8() + ':' + path.toUtf8() + ':' + tsText.toUtf8();
    const QString expected = Protocol::hmacSha256Hex(node.token.toUtf8(), input);
    if (!Protocol::constantTimeEquals(expected.toUtf8(), mac.toUtf8())) {
        if (error)
            *error = QStringLiteral("签名不匹配");
        return false;
    }
    if (sn)
        *sn = nodeSn;
    return true;
}

void SpoolApi::handleSpool(Conn *conn, const QString &method, const QString &path,
                           const QHash<QString, QString> &query, const QByteArray &body)
{
    QString sn;
    QString authError;
    if (!authenticate(conn, method, path, &sn, &authError)) {
        respondError(conn, 401, QStringLiteral("unauthorized"), authError);
        return;
    }

    const QStringList parts = path.split(QLatin1Char('/'), Qt::SkipEmptyParts);
    if (parts.size() < 3 || parts.at(0) != QLatin1String("v1")
        || parts.at(1) != QLatin1String("spool")) {
        respondError(conn, 404, QStringLiteral("not_found"), QStringLiteral("未知路径"));
        return;
    }

    const QString resource = parts.at(2);

    if (resource == QLatin1String("uploads")) {
        if (parts.size() == 3) {
            if (method != QLatin1String("POST")) {
                respondError(conn, 400, QStringLiteral("bad_request"),
                             QStringLiteral("仅支持 POST"));
                return;
            }
            bool ok = false;
            const QJsonObject request = parseJsonObject(body, &ok);
            if (!ok) {
                respondError(conn, 400, QStringLiteral("bad_request"),
                             QStringLiteral("请求体不是合法 JSON"));
                return;
            }
            const QString targetSn = request.value(QStringLiteral("target")).toString();
            const QString filePath = request.value(QStringLiteral("path")).toString();
            const qint64 size = static_cast<qint64>(
                request.value(QStringLiteral("size")).toDouble(-1));
            const QString sha256 = request.value(QStringLiteral("sha256")).toString();
            const qint64 blockSize = static_cast<qint64>(
                request.value(QStringLiteral("blockSize")).toDouble(0));

            if (!m_db->hasNode(targetSn)) {
                respondError(conn, 404, QStringLiteral("not_found"),
                             QStringLiteral("目标节点不存在"));
                return;
            }
            if (!m_db->aclAllows(sn, targetSn, QStringLiteral("push"))) {
                respondError(conn, 403, QStringLiteral("forbidden"),
                             QStringLiteral("ACL 不允许向该节点推送"));
                return;
            }
            bool resumable = false;
            QString error;
            const SpoolObject object = m_store->beginUpload(sn, targetSn, filePath, size, sha256,
                                                            blockSize, &resumable, &error);
            if (object.objectId.isEmpty()) {
                const int status = error.contains(QLatin1String("配额")) ? 409 : 400;
                respondError(conn, status,
                             status == 409 ? QStringLiteral("no_space")
                                           : QStringLiteral("bad_request"),
                             error);
                return;
            }
            QJsonObject reply;
            reply.insert(QStringLiteral("objectId"), object.objectId);
            reply.insert(QStringLiteral("blockSize"), static_cast<double>(object.blockSize));
            reply.insert(QStringLiteral("size"), static_cast<double>(object.size));
            reply.insert(QStringLiteral("blocks"), object.blocks);
            reply.insert(QStringLiteral("committed"), object.committed);
            reply.insert(QStringLiteral("expiresAt"), static_cast<double>(object.expiresAt));
            reply.insert(QStringLiteral("resumable"), resumable);
            respondJson(conn, 200, reply);
            return;
        }

        if (parts.size() == 4) {
            const QString objectId = parts.at(3);
            if (method == QLatin1String("PATCH")) {
                const SpoolObject object = m_db->object(objectId);
                if (object.objectId.isEmpty()) {
                    respondError(conn, 404, QStringLiteral("not_found"),
                                 QStringLiteral("暂存对象不存在"));
                    return;
                }
                bool okIndex = false;
                const int block = query.value(QStringLiteral("block")).toInt(&okIndex);
                if (!okIndex || block < 0) {
                    respondError(conn, 400, QStringLiteral("bad_request"),
                                 QStringLiteral("缺少 block 参数"));
                    return;
                }
                qint64 offset = static_cast<qint64>(block) * object.blockSize;
                if (query.contains(QStringLiteral("offset"))) {
                    bool okOffset = false;
                    offset = query.value(QStringLiteral("offset")).toLongLong(&okOffset);
                    if (!okOffset) {
                        respondError(conn, 400, QStringLiteral("bad_request"),
                                     QStringLiteral("offset 非法"));
                        return;
                    }
                }
                QString error;
                if (!m_store->writeBlock(objectId, block, offset, body,
                                         query.value(QStringLiteral("crc32")), &error)) {
                    respondError(conn, 400, QStringLiteral("bad_request"), error);
                    return;
                }
                QJsonObject reply;
                reply.insert(QStringLiteral("objectId"), objectId);
                reply.insert(QStringLiteral("block"), block);
                reply.insert(QStringLiteral("received"), body.size());
                respondJson(conn, 200, reply);
                return;
            }
            if (method == QLatin1String("DELETE")) {
                const SpoolObject object = m_db->object(objectId);
                if (object.objectId.isEmpty()
                    || (object.fromSn != sn && object.targetSn != sn)) {
                    respondError(conn, 404, QStringLiteral("not_found"),
                                 QStringLiteral("暂存对象不存在"));
                    return;
                }
                QString error;
                if (!m_store->remove(objectId, &error)) {
                    respondError(conn, 500, QStringLiteral("internal"), error);
                    return;
                }
                respondJson(conn, 200, QJsonObject{{QStringLiteral("deleted"), objectId}});
                return;
            }
            if (method == QLatin1String("GET")) {
                const SpoolObject object = m_db->object(objectId);
                if (object.objectId.isEmpty()
                    || (object.targetSn != sn && object.fromSn != sn)) {
                    respondError(conn, 404, QStringLiteral("not_found"),
                                 QStringLiteral("暂存对象不存在"));
                    return;
                }
                QJsonObject reply = object.toJson();
                reply.insert(QStringLiteral("blockCount"), object.blockCount());
                respondJson(conn, 200, reply);
                return;
            }
            respondError(conn, 400, QStringLiteral("bad_request"), QStringLiteral("方法不支持"));
            return;
        }

        if (parts.size() == 5 && parts.at(4) == QLatin1String("commit")) {
            if (method != QLatin1String("POST")) {
                respondError(conn, 400, QStringLiteral("bad_request"),
                             QStringLiteral("仅支持 POST"));
                return;
            }
            const QString objectId = parts.at(3);
            const SpoolObject object = m_db->object(objectId);
            if (object.objectId.isEmpty() || object.fromSn != sn) {
                respondError(conn, 404, QStringLiteral("not_found"),
                             QStringLiteral("暂存对象不存在"));
                return;
            }
            QString error;
            if (!m_store->commit(objectId, &error)) {
                respondError(conn, 400, QStringLiteral("hash_mismatch"), error);
                return;
            }
            QJsonObject reply;
            reply.insert(QStringLiteral("objectId"), objectId);
            reply.insert(QStringLiteral("committed"), true);
            reply.insert(QStringLiteral("size"), static_cast<double>(object.size));
            reply.insert(QStringLiteral("sha256"), object.sha256);
            respondJson(conn, 200, reply);
            return;
        }

        respondError(conn, 404, QStringLiteral("not_found"), QStringLiteral("未知路径"));
        return;
    }

    if (resource == QLatin1String("objects")) {
        if (parts.size() == 3) {
            if (method != QLatin1String("GET")) {
                respondError(conn, 400, QStringLiteral("bad_request"),
                             QStringLiteral("仅支持 GET"));
                return;
            }
            QString targetSn = query.value(QStringLiteral("target"), sn);
            if (targetSn != sn) {
                respondError(conn, 403, QStringLiteral("forbidden"),
                             QStringLiteral("只能查询自己的暂存对象"));
                return;
            }
            QJsonArray array;
            for (const SpoolObject &object : m_db->objectsFor(targetSn)) {
                if (!object.committed)
                    continue;
                QJsonObject item;
                item.insert(QStringLiteral("objectId"), object.objectId);
                item.insert(QStringLiteral("path"), object.path);
                item.insert(QStringLiteral("size"), static_cast<double>(object.size));
                item.insert(QStringLiteral("sha256"), object.sha256);
                item.insert(QStringLiteral("blockSize"), static_cast<double>(object.blockSize));
                item.insert(QStringLiteral("blocks"), object.blocks);
                item.insert(QStringLiteral("fromSn"), object.fromSn);
                item.insert(QStringLiteral("expiresAt"), static_cast<double>(object.expiresAt));
                array.append(item);
            }
            respondJson(conn, 200, QJsonObject{{QStringLiteral("objects"), array}});
            return;
        }

        if (parts.size() == 4) {
            const QString objectId = parts.at(3);
            const SpoolObject object = m_db->object(objectId);
            if (object.objectId.isEmpty()
                || (object.targetSn != sn && object.fromSn != sn)) {
                respondError(conn, 404, QStringLiteral("not_found"),
                             QStringLiteral("暂存对象不存在"));
                return;
            }
            if (method == QLatin1String("DELETE")) {
                QString error;
                if (!m_store->remove(objectId, &error)) {
                    respondError(conn, 500, QStringLiteral("internal"), error);
                    return;
                }
                respondJson(conn, 200, QJsonObject{{QStringLiteral("deleted"), objectId}});
                return;
            }
            if (method != QLatin1String("GET")) {
                respondError(conn, 400, QStringLiteral("bad_request"),
                             QStringLiteral("方法不支持"));
                return;
            }
            if (query.contains(QStringLiteral("block"))) {
                if (object.targetSn != sn) {
                    respondError(conn, 403, QStringLiteral("forbidden"),
                                 QStringLiteral("只能下载发给自己的对象"));
                    return;
                }
                bool okBlock = false;
                const int block = query.value(QStringLiteral("block")).toInt(&okBlock);
                QString error;
                const QByteArray data = m_store->readBlock(objectId, block, &error);
                if (data.isEmpty() && !error.isEmpty()) {
                    respondError(conn, 404, QStringLiteral("not_found"), error);
                    return;
                }
                respond(conn, 200, data, QStringLiteral("application/octet-stream"));
                return;
            }
            QJsonObject reply = object.toJson();
            reply.insert(QStringLiteral("blockCount"), object.blockCount());
            respondJson(conn, 200, reply);
            return;
        }

        if (parts.size() == 5 && parts.at(4) == QLatin1String("blocks")) {
            if (method != QLatin1String("GET")) {
                respondError(conn, 400, QStringLiteral("bad_request"),
                             QStringLiteral("仅支持 GET"));
                return;
            }
            const SpoolObject object = m_db->object(parts.at(3));
            if (object.objectId.isEmpty()
                || (object.targetSn != sn && object.fromSn != sn)) {
                respondError(conn, 404, QStringLiteral("not_found"),
                             QStringLiteral("暂存对象不存在"));
                return;
            }
            QJsonObject reply;
            reply.insert(QStringLiteral("objectId"), object.objectId);
            reply.insert(QStringLiteral("size"), static_cast<double>(object.size));
            reply.insert(QStringLiteral("sha256"), object.sha256);
            reply.insert(QStringLiteral("blockSize"), static_cast<double>(object.blockSize));
            reply.insert(QStringLiteral("blocks"), object.blocks);
            reply.insert(QStringLiteral("blockCount"), object.blockCount());
            respondJson(conn, 200, reply);
            return;
        }
    }

    respondError(conn, 404, QStringLiteral("not_found"), QStringLiteral("未知路径"));
}

void SpoolApi::handleAdmin(Conn *conn, const QString &method, const QString &path,
                           const QHash<QString, QString> &query, const QByteArray &body)
{
    Q_UNUSED(query);
    const QStringList parts = path.split(QLatin1Char('/'), Qt::SkipEmptyParts);
    // ["admin", ...]
    if (parts.size() == 2 && parts.at(1) == QLatin1String("nodes")) {
        if (method == QLatin1String("GET")) {
            respondJson(conn, 200, QJsonObject{{QStringLiteral("nodes"), m_db->nodeList()}});
            return;
        }
        if (method == QLatin1String("POST")) {
            bool ok = false;
            const QJsonObject request = parseJsonObject(body, &ok);
            if (!ok) {
                respondError(conn, 400, QStringLiteral("bad_request"),
                             QStringLiteral("请求体不是合法 JSON"));
                return;
            }
            const QString sn = request.value(QStringLiteral("sn")).toString();
            const QString name = request.value(QStringLiteral("name")).toString();
            if (!CloudProtocol::looksLikeSn(sn)) {
                respondError(conn, 400, QStringLiteral("bad_request"),
                             QStringLiteral("SN 形态非法"));
                return;
            }
            QString token;
            QString tokenId;
            QString error;
            if (!m_db->addNode(sn, name, &token, &tokenId, &error)) {
                respondError(conn, 409, QStringLiteral("exists"), error);
                return;
            }
            QJsonObject reply;
            reply.insert(QStringLiteral("sn"), sn);
            reply.insert(QStringLiteral("token"), token);
            reply.insert(QStringLiteral("tokenId"), tokenId);
            respondJson(conn, 200, reply);
            return;
        }
    }
    if (parts.size() >= 3 && parts.at(1) == QLatin1String("nodes")) {
        const QString sn = parts.at(2);
        if (method == QLatin1String("DELETE")) {
            if (!m_db->removeNode(sn)) {
                respondError(conn, 404, QStringLiteral("not_found"),
                             QStringLiteral("节点不存在"));
                return;
            }
            respondJson(conn, 200, QJsonObject{{QStringLiteral("removed"), sn}});
            return;
        }
        if (parts.size() == 4 && parts.at(3) == QLatin1String("rotate")
            && method == QLatin1String("POST")) {
            QString token;
            QString tokenId;
            QString error;
            if (!m_db->rotateToken(sn, &token, &tokenId, &error)) {
                respondError(conn, 404, QStringLiteral("not_found"), error);
                return;
            }
            QJsonObject reply;
            reply.insert(QStringLiteral("sn"), sn);
            reply.insert(QStringLiteral("token"), token);
            reply.insert(QStringLiteral("tokenId"), tokenId);
            respondJson(conn, 200, reply);
            return;
        }
        if (parts.size() == 4 && parts.at(3) == QLatin1String("enabled")
            && method == QLatin1String("POST")) {
            bool ok = false;
            const QJsonObject request = parseJsonObject(body, &ok);
            const bool enabled = request.value(QStringLiteral("enabled")).toBool(true);
            if (!m_db->setEnabled(sn, enabled)) {
                respondError(conn, 404, QStringLiteral("not_found"),
                             QStringLiteral("节点不存在"));
                return;
            }
            respondJson(conn, 200,
                        QJsonObject{{QStringLiteral("sn"), sn},
                                    {QStringLiteral("enabled"), enabled}});
            return;
        }
    }
    if (parts.size() == 2 && parts.at(1) == QLatin1String("acl")) {
        if (method == QLatin1String("GET")) {
            QJsonObject reply;
            reply.insert(QStringLiteral("allowAll"), m_db->allowAll());
            reply.insert(QStringLiteral("rules"), m_db->aclList());
            respondJson(conn, 200, reply);
            return;
        }
        if (method == QLatin1String("POST")) {
            bool ok = false;
            const QJsonObject request = parseJsonObject(body, &ok);
            if (!ok) {
                respondError(conn, 400, QStringLiteral("bad_request"),
                             QStringLiteral("请求体不是合法 JSON"));
                return;
            }
            const QString from = request.value(QStringLiteral("from")).toString();
            const QString to = request.value(QStringLiteral("to")).toString();
            QStringList ops;
            for (const QJsonValue &value : request.value(QStringLiteral("ops")).toArray())
                ops.append(value.toString());
            if (from.isEmpty() || to.isEmpty()) {
                respondError(conn, 400, QStringLiteral("bad_request"),
                             QStringLiteral("from/to 不能为空"));
                return;
            }
            m_db->setAcl(from, to, ops);
            respondJson(conn, 200, QJsonObject{{QStringLiteral("ok"), true}});
            return;
        }
    }
    if (parts.size() == 2 && parts.at(1) == QLatin1String("state")) {
        respondJson(conn, 200, m_relay ? m_relay->stateJson() : QJsonObject());
        return;
    }
    if (parts.size() == 3 && parts.at(1) == QLatin1String("spool")
        && parts.at(2) == QLatin1String("purge") && method == QLatin1String("POST")) {
        const int removed = m_store ? m_store->purgeExpired() : 0;
        respondJson(conn, 200, QJsonObject{{QStringLiteral("removed"), removed}});
        return;
    }
    respondError(conn, 404, QStringLiteral("not_found"), QStringLiteral("未知管理路径"));
}

void SpoolApi::respond(Conn *conn, int status, const QByteArray &body,
                       const QString &contentType)
{
    if (!conn || !conn->socket || conn->finished)
        return;
    QByteArray head;
    head += QByteArrayLiteral("HTTP/1.1 ");
    head += QByteArray::number(status);
    head += ' ';
    head += reasonPhrase(status).toLatin1();
    head += QByteArrayLiteral("\r\nContent-Type: ");
    head += contentType.toLatin1();
    head += QByteArrayLiteral("\r\nContent-Length: ");
    head += QByteArray::number(body.size());
    head += QByteArrayLiteral("\r\nConnection: close\r\n\r\n");
    conn->socket->write(head);
    if (!body.isEmpty())
        conn->socket->write(body);
    conn->socket->flush();
    finish(conn);
}

void SpoolApi::respondJson(Conn *conn, int status, const QJsonObject &object)
{
    respond(conn, status, QJsonDocument(object).toJson(QJsonDocument::Compact),
            QStringLiteral("application/json; charset=utf-8"));
}

void SpoolApi::respondError(Conn *conn, int status, const QString &code, const QString &message)
{
    QJsonObject object;
    object.insert(QStringLiteral("code"), code);
    object.insert(QStringLiteral("message"), message);
    respondJson(conn, status, object);
}

void SpoolApi::finish(Conn *conn)
{
    if (!conn || conn->finished)
        return;
    conn->finished = true;
    if (conn->socket) {
        QAbstractSocket *socket = conn->socket;
        socket->disconnectFromHost();
        QTimer::singleShot(3000, conn, [socket]() { socket->abort(); });
    }
}
