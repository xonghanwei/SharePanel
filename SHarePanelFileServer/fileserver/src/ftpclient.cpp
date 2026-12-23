#include "ftpclient.h"

#include <QAbstractSocket>
#include <QDateTime>
#include <QElapsedTimer>
#include <QFile>
#include <QHostAddress>
#include <QRegularExpression>
#include <QSslCertificate>
#include <QSslConfiguration>
#include <QSslSocket>
#include <QTcpServer>
#include <QTcpSocket>
#include <QThread>

namespace {

constexpr int kSliceMs = 250;
constexpr int kChunkSize = 65536;
constexpr qint64 kMaxListingBytes = 64LL * 1024 * 1024;

void setError(QString *code, QString *message, const QString &c, const QString &m)
{
    if (code)
        *code = c;
    if (message)
        *message = m;
}

/** MLSD modify 事实（yyyyMMddhhmmss，UTC）→ 毫秒时间戳；非法返回 -1 */
qint64 parseMlsdModify(const QString &value)
{
    QDateTime parsed = QDateTime::fromString(value, QStringLiteral("yyyyMMddhhmmss"));
    if (!parsed.isValid())
        return -1;
    parsed.setTimeSpec(Qt::UTC);
    return parsed.toMSecsSinceEpoch();
}

/** UNIX LIST 的月份缩写 */
int monthIndex(const QString &name)
{
    static const char *kMonths[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                    "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    for (int i = 0; i < 12; ++i) {
        if (name.compare(QLatin1String(kMonths[i]), Qt::CaseInsensitive) == 0)
            return i + 1;
    }
    return 0;
}

/** UNIX LIST 的时间列（"12:34" 或 "2025"）→ 毫秒时间戳；无法解析返回 -1 */
qint64 parseUnixMtime(int month, int day, const QString &timeOrYear)
{
    if (month <= 0 || day <= 0)
        return -1;
    QDate date;
    if (timeOrYear.contains(QLatin1Char(':'))) {
        const QStringList hhmm = timeOrYear.split(QLatin1Char(':'));
        if (hhmm.size() != 2)
            return -1;
        date = QDate(QDate::currentDate().year(), month, day);
        if (!date.isValid())
            return -1;
        return QDateTime(date, QTime(hhmm.at(0).toInt(), hhmm.at(1).toInt())).toMSecsSinceEpoch();
    }
    date = QDate(timeOrYear.toInt(), month, day);
    if (!date.isValid())
        return -1;
    return QDateTime(date, QTime(0, 0)).toMSecsSinceEpoch();
}

/** MLSD：type=file;size=123;modify=20260101120000; name */
void parseMlsdListing(const QByteArray &text, QVector<FtpEntry> *entries)
{
    const QList<QByteArray> lines = text.split('\n');
    for (QByteArray line : lines) {
        while (line.endsWith('\r'))
            line.chop(1);
        if (line.isEmpty())
            continue;
        const int space = line.indexOf(' ');
        if (space <= 0)
            continue;
        const QByteArray facts = line.left(space);
        const QString name = QString::fromUtf8(line.mid(space + 1));
        if (name.isEmpty() || name == QLatin1String(".") || name == QLatin1String(".."))
            continue;

        FtpEntry entry;
        entry.name = name;
        QString type;
        for (const QByteArray &fact : facts.split(';')) {
            const int eq = fact.indexOf('=');
            if (eq <= 0)
                continue;
            const QByteArray key = fact.left(eq).toLower();
            const QByteArray value = fact.mid(eq + 1);
            if (key == "type") {
                type = QString::fromLatin1(value).toLower();
            } else if (key == "size") {
                bool ok = false;
                const qint64 size = value.toLongLong(&ok);
                if (ok && size >= 0)
                    entry.size = size;
            } else if (key == "modify") {
                entry.mtimeMs = parseMlsdModify(QString::fromLatin1(value));
            }
        }
        if (type == QLatin1String("cdir") || type == QLatin1String("pdir"))
            continue;
        entry.isDir = (type == QLatin1String("dir"));
        entries->append(entry);
    }
}

/** LIST：同时兼容 UNIX（-rw-r--r--）与 DOS（01-02-26 <DIR>）两种格式 */
void parseListListing(const QByteArray &text, QVector<FtpEntry> *entries)
{
    static const QRegularExpression unixRe(
        QStringLiteral("^([-dlbcps])[-rwxstST]{9}[+@.]?\\s+\\d+\\s+\\S+\\s+\\S+\\s+(\\d+)\\s+"
                       "(\\w{3})\\s+(\\d{1,2})\\s+(\\d{1,2}:\\d{2}|\\d{4})\\s+(.+)$"));
    static const QRegularExpression dosRe(
        QStringLiteral("^(\\d{2})-(\\d{2})-(\\d{2,4})\\s+(\\d{1,2}:\\d{2}(?:AM|PM)?)\\s+"
                       "(<DIR>|[\\d,]+)\\s+(.+)$"),
        QRegularExpression::CaseInsensitiveOption);

    const QList<QByteArray> lines = text.split('\n');
    for (QByteArray line : lines) {
        while (line.endsWith('\r'))
            line.chop(1);
        if (line.isEmpty())
            continue;
        const QString row = QString::fromUtf8(line);
        if (row.startsWith(QLatin1String("total ")))
            continue;

        FtpEntry entry;
        const QRegularExpressionMatch unixMatch = unixRe.match(row);
        if (unixMatch.hasMatch()) {
            const QString type = unixMatch.captured(1);
            if (type != QLatin1String("-") && type != QLatin1String("d")
                && type != QLatin1String("l"))
                continue;
            entry.name = unixMatch.captured(6);
            if (entry.name.isEmpty() || entry.name == QLatin1String(".")
                || entry.name == QLatin1String(".."))
                continue;
            entry.isDir = (type == QLatin1String("d"));
            if (!entry.isDir) {
                bool ok = false;
                const qint64 size = unixMatch.captured(2).toLongLong(&ok);
                if (ok && size >= 0)
                    entry.size = size;
            }
            entry.mtimeMs = parseUnixMtime(monthIndex(unixMatch.captured(3)),
                                           unixMatch.captured(4).toInt(),
                                           unixMatch.captured(5));
            entries->append(entry);
            continue;
        }

        const QRegularExpressionMatch dosMatch = dosRe.match(row);
        if (dosMatch.hasMatch()) {
            entry.name = dosMatch.captured(6).trimmed();
            if (entry.name.isEmpty() || entry.name == QLatin1String(".")
                || entry.name == QLatin1String(".."))
                continue;
            const QString sizeField = dosMatch.captured(5);
            entry.isDir = sizeField.compare(QLatin1String("<DIR>"), Qt::CaseInsensitive) == 0;
            if (!entry.isDir) {
                QString digits = sizeField;
                digits.remove(QLatin1Char(','));
                bool ok = false;
                const qint64 size = digits.toLongLong(&ok);
                if (ok && size >= 0)
                    entry.size = size;
            }
            entries->append(entry);
        }
    }
}

} // namespace

FtpClient::FtpClient(const FtpConfig &config, ThrottleFn throttle, ProgressFn progress,
                     CancelFn cancelled)
    : m_config(config), m_throttle(std::move(throttle)), m_progress(std::move(progress)),
      m_cancelled(std::move(cancelled))
{
}

FtpClient::~FtpClient()
{
    close();
}

bool FtpClient::isCancelled() const
{
    return m_cancelled && m_cancelled();
}

void FtpClient::configureSsl(QSslSocket *socket) const
{
    if (!socket || m_config.tls == FtpConfig::Tls::None)
        return;

    if (m_config.tlsInsecure) {
        socket->setPeerVerifyMode(QSslSocket::VerifyNone);
    } else {
        socket->setPeerVerifyMode(QSslSocket::VerifyPeer);
        socket->setPeerVerifyName(m_config.host);
    }
    if (!m_config.tlsCaFile.isEmpty()) {
        const QList<QSslCertificate> certs = QSslCertificate::fromPath(m_config.tlsCaFile);
        if (!certs.isEmpty()) {
            QSslConfiguration ssl = socket->sslConfiguration();
            ssl.addCaCertificates(certs);
            socket->setSslConfiguration(ssl);
        }
    }
}

void FtpClient::cleanupData()
{
    if (m_data) {
        m_data->abort();
        delete m_data;
        m_data = nullptr;
    }
    if (m_listener) {
        delete m_listener;
        m_listener = nullptr;
    }
}

void FtpClient::close()
{
    cleanupData();
    if (!m_control)
        return;

    if (m_control->state() == QAbstractSocket::ConnectedState) {
        m_control->write(QByteArrayLiteral("QUIT\r\n"));
        m_control->waitForBytesWritten(200);
        m_control->disconnectFromHost();
        if (m_control->state() != QAbstractSocket::UnconnectedState)
            m_control->waitForDisconnected(500);
    }
    delete m_control;
    m_control = nullptr;
    m_rx.clear();
}

bool FtpClient::waitConnected(QTcpSocket *socket, const QString &what, QString *code,
                              QString *message)
{
    QElapsedTimer timer;
    timer.start();
    while (socket->state() != QAbstractSocket::ConnectedState) {
        if (isCancelled()) {
            setError(code, message, QStringLiteral("aborted"), QStringLiteral("已取消"));
            socket->abort();
            return false;
        }
        if (timer.elapsed() >= qint64(m_config.timeoutSecs) * 1000) {
            setError(code, message, QStringLiteral("timeout"),
                     QStringLiteral("%1连接超时").arg(what));
            socket->abort();
            return false;
        }
        if (!socket->waitForConnected(kSliceMs)
            && socket->state() == QAbstractSocket::UnconnectedState) {
            setError(code, message, QStringLiteral("network"),
                     QStringLiteral("%1连接失败：%2").arg(what, socket->errorString()));
            return false;
        }
    }
    return true;
}

bool FtpClient::startTls(QSslSocket *socket, const QString &what, QString *code, QString *message)
{
    if (!socket) {
        setError(code, message, QStringLiteral("tls_error"), QStringLiteral("TLS 套接字无效"));
        return false;
    }

    socket->startClientEncryption();
    QElapsedTimer timer;
    timer.start();
    while (!socket->isEncrypted()) {
        if (isCancelled()) {
            setError(code, message, QStringLiteral("aborted"), QStringLiteral("已取消"));
            socket->abort();
            return false;
        }
        if (socket->state() == QAbstractSocket::UnconnectedState) {
            setError(code, message, QStringLiteral("tls_error"),
                     QStringLiteral("%1 TLS 握手失败：%2").arg(what, socket->errorString()));
            return false;
        }
        if (timer.elapsed() >= qint64(m_config.timeoutSecs) * 1000) {
            setError(code, message, QStringLiteral("timeout"),
                     QStringLiteral("%1 TLS 握手超时").arg(what));
            socket->abort();
            return false;
        }
        socket->waitForEncrypted(kSliceMs);
    }
    return true;
}

bool FtpClient::connectControl(QString *code, QString *message)
{
    auto *socket = new QSslSocket;
    configureSsl(socket);
    m_control = socket;
    socket->connectToHost(m_config.host, m_config.port);
    if (!waitConnected(socket, QStringLiteral("控制"), code, message))
        return false;
    if (m_config.tls == FtpConfig::Tls::Implicit)
        return startTls(socket, QStringLiteral("控制"), code, message);
    return true;
}

bool FtpClient::readLine(QString *line, QString *code, QString *message)
{
    QElapsedTimer timer;
    timer.start();
    while (true) {
        const int nl = m_rx.indexOf('\n');
        if (nl >= 0) {
            QByteArray raw = m_rx.left(nl);
            m_rx.remove(0, nl + 1);
            if (raw.endsWith('\r'))
                raw.chop(1);
            *line = QString::fromUtf8(raw);
            return true;
        }
        if (isCancelled()) {
            setError(code, message, QStringLiteral("aborted"), QStringLiteral("已取消"));
            return false;
        }
        if (!m_control || m_control->state() != QAbstractSocket::ConnectedState) {
            setError(code, message, QStringLiteral("network"),
                     QStringLiteral("控制连接已关闭"));
            return false;
        }
        m_control->waitForReadyRead(kSliceMs);
        m_rx += m_control->readAll();
        if (m_rx.indexOf('\n') >= 0)
            continue;
        if (timer.elapsed() >= qint64(m_config.timeoutSecs) * 1000) {
            setError(code, message, QStringLiteral("timeout"),
                     QStringLiteral("等待 FTP 应答超时"));
            return false;
        }
    }
}

bool FtpClient::readReply(Reply *reply, QString *code, QString *message)
{
    QString line;
    if (!readLine(&line, code, message))
        return false;

    bool ok = false;
    const int replyCode = line.left(3).toInt(&ok);
    if (!ok || line.size() < 3) {
        setError(code, message, QStringLiteral("ftp_error"),
                 QStringLiteral("非法 FTP 应答：%1").arg(line));
        return false;
    }

    QString text = line;
    if (line.size() > 3 && line.at(3) == QLatin1Char('-')) {
        const QString endPrefix = line.left(3) + QLatin1Char(' ');
        while (true) {
            QString next;
            if (!readLine(&next, code, message))
                return false;
            text += QLatin1Char('\n') + next;
            if (next.startsWith(endPrefix))
                break;
        }
    }

    reply->code = replyCode;
    reply->text = text;
    return true;
}

bool FtpClient::sendCommand(const QString &command, Reply *reply, QString *code,
                            QString *message)
{
    if (!m_control || m_control->state() != QAbstractSocket::ConnectedState) {
        setError(code, message, QStringLiteral("network"), QStringLiteral("控制连接已关闭"));
        return false;
    }

    const QByteArray bytes = command.toUtf8() + "\r\n";
    if (m_control->write(bytes) != bytes.size()) {
        setError(code, message, QStringLiteral("network"),
                 QStringLiteral("发送 FTP 命令失败：%1").arg(m_control->errorString()));
        return false;
    }

    QElapsedTimer timer;
    timer.start();
    while (m_control->bytesToWrite() > 0) {
        if (isCancelled()) {
            setError(code, message, QStringLiteral("aborted"), QStringLiteral("已取消"));
            return false;
        }
        if (!m_control->waitForBytesWritten(kSliceMs)) {
            if (m_control->state() != QAbstractSocket::ConnectedState) {
                setError(code, message, QStringLiteral("network"),
                         QStringLiteral("控制连接已断开"));
                return false;
            }
            if (timer.elapsed() >= qint64(m_config.timeoutSecs) * 1000) {
                setError(code, message, QStringLiteral("timeout"),
                         QStringLiteral("发送 FTP 命令超时"));
                return false;
            }
        }
    }
    return readReply(reply, code, message);
}

bool FtpClient::login(QString *code, QString *message)
{
    Reply reply;
    if (!sendCommand(QStringLiteral("USER ") + m_config.user, &reply, code, message))
        return false;
    if (reply.code == 230)
        return true;
    if (reply.code != 331) {
        setError(code, message, QStringLiteral("unauthorized"),
                 QStringLiteral("登录失败：%1").arg(reply.text));
        return false;
    }

    if (!sendCommand(QStringLiteral("PASS ") + m_config.password, &reply, code, message))
        return false;
    if (reply.code == 230 || reply.code == 202)
        return true;

    setError(code, message, QStringLiteral("unauthorized"),
             QStringLiteral("登录失败：%1").arg(reply.text));
    return false;
}

bool FtpClient::open(QString *code, QString *message)
{
    m_rx.clear();
    if (m_config.tls != FtpConfig::Tls::None && !QSslSocket::supportsSsl()) {
        // Qt 5.15 依赖 OpenSSL 1.1；运行时缺失时直接失败，避免握手阶段干等超时。
        setError(code, message, QStringLiteral("tls_unavailable"),
                 QStringLiteral("当前 Qt 运行时不支持 TLS（缺少 OpenSSL 1.1，如 "
                                "libssl-1_1-x64.dll / libcrypto-1_1-x64.dll）"));
        return false;
    }
    if (!connectControl(code, message)) {
        close();
        return false;
    }

    Reply greeting;
    if (!readReply(&greeting, code, message)) {
        close();
        return false;
    }
    if (greeting.code != 220) {
        setError(code, message, QStringLiteral("ftp_error"),
                 QStringLiteral("FTP 服务器拒绝连接：%1").arg(greeting.text));
        close();
        return false;
    }

    // 显式 FTPS：明文读到 220 后 AUTH TLS 升级控制连接，再登录。
    if (m_config.tls == FtpConfig::Tls::Explicit) {
        Reply auth;
        if (!sendCommand(QStringLiteral("AUTH TLS"), &auth, code, message)) {
            close();
            return false;
        }
        if (auth.code != 234 && auth.code != 334) {
            setError(code, message, QStringLiteral("ftp_error"),
                     QStringLiteral("服务器不支持 AUTH TLS：%1").arg(auth.text));
            close();
            return false;
        }
        if (!startTls(m_control, QStringLiteral("控制"), code, message)) {
            close();
            return false;
        }
    }

    if (!login(code, message)) {
        close();
        return false;
    }

    if (m_config.tls != FtpConfig::Tls::None) {
        Reply pbsz;
        if (!sendCommand(QStringLiteral("PBSZ 0"), &pbsz, code, message)) {
            close();
            return false;
        }
        if (pbsz.code != 200) {
            setError(code, message, QStringLiteral("tls_error"),
                     QStringLiteral("PBSZ 被拒绝：%1").arg(pbsz.text));
            close();
            return false;
        }
        Reply prot;
        if (!sendCommand(QStringLiteral("PROT P"), &prot, code, message)) {
            close();
            return false;
        }
        if (prot.code != 200) {
            setError(code, message, QStringLiteral("tls_error"),
                     QStringLiteral("服务器不支持加密数据连接（PROT P）：%1").arg(prot.text));
            close();
            return false;
        }
    }

    Reply type;
    if (!sendCommand(QStringLiteral("TYPE I"), &type, code, message)) {
        close();
        return false;
    }
    if (type.code != 200) {
        setError(code, message, QStringLiteral("ftp_error"),
                 QStringLiteral("切换二进制模式失败：%1").arg(type.text));
        close();
        return false;
    }
    return true;
}

bool FtpClient::remoteSize(const QString &path, qint64 *size, bool *exists, QString *code,
                           QString *message)
{
    Reply reply;
    if (!sendCommand(QStringLiteral("SIZE ") + path, &reply, code, message))
        return false;

    *exists = false;
    *size = -1;
    if (reply.code == 550 || reply.code == 450)
        return true;

    if (reply.code != 213) {
        setError(code, message, QStringLiteral("ftp_error"),
                 QStringLiteral("SIZE 失败：%1").arg(reply.text));
        return false;
    }

    const QString value = reply.text.mid(3).trimmed().section(QLatin1Char(' '), 0, 0);
    bool ok = false;
    const qint64 parsed = value.toLongLong(&ok);
    if (!ok || parsed < 0) {
        setError(code, message, QStringLiteral("ftp_error"),
                 QStringLiteral("SIZE 应答非法：%1").arg(reply.text));
        return false;
    }

    *size = parsed;
    *exists = true;
    return true;
}

bool FtpClient::remoteMtime(const QString &path, qint64 *mtimeMs, QString *message)
{
    QString code;
    Reply reply;
    if (!sendCommand(QStringLiteral("MDTM ") + path, &reply, &code, message))
        return false;
    if (reply.code != 213) {
        if (message)
            *message = reply.text;
        return false;
    }

    const QString stamp = reply.text.mid(3).trimmed();
    const qint64 parsed = parseMlsdModify(stamp);
    if (parsed < 0) {
        if (message)
            *message = QStringLiteral("MDTM 应答非法：%1").arg(reply.text);
        return false;
    }
    *mtimeMs = parsed;
    return true;
}

bool FtpClient::beginData(QString *code, QString *message)
{
    cleanupData();
    m_passiveMode.clear();

    if (m_config.active) {
        if (m_config.tls != FtpConfig::Tls::None) {
            setError(code, message, QStringLiteral("ftp_error"),
                     QStringLiteral("主动模式不支持 FTPS"));
            return false;
        }

        const QHostAddress local = m_control ? m_control->localAddress() : QHostAddress();
        const bool ipv6 = local.protocol() == QAbstractSocket::IPv6Protocol;
        if (!ipv6 && local.protocol() != QAbstractSocket::IPv4Protocol) {
            setError(code, message, QStringLiteral("network"),
                     QStringLiteral("无法确定主动模式的本机地址"));
            return false;
        }

        auto *listener = new QTcpServer;
        if (!listener->listen(ipv6 ? QHostAddress::AnyIPv6 : QHostAddress::AnyIPv4, 0)) {
            const QString detail = listener->errorString();
            delete listener;
            setError(code, message, QStringLiteral("network"),
                     QStringLiteral("无法监听主动模式数据端口：%1").arg(detail));
            return false;
        }
        m_listener = listener;
        const quint16 port = listener->serverPort();

        QString command;
        if (ipv6) {
            command = QStringLiteral("EPRT |2|%1|%2|").arg(local.toString()).arg(port);
            m_passiveMode = QStringLiteral("EPRT");
        } else {
            const quint32 ip = local.toIPv4Address();
            command = QStringLiteral("PORT %1,%2,%3,%4,%5,%6")
                          .arg((ip >> 24) & 0xFF)
                          .arg((ip >> 16) & 0xFF)
                          .arg((ip >> 8) & 0xFF)
                          .arg(ip & 0xFF)
                          .arg(port / 256)
                          .arg(port % 256);
            m_passiveMode = QStringLiteral("PORT");
        }

        Reply reply;
        if (!sendCommand(command, &reply, code, message)) {
            cleanupData();
            return false;
        }
        if (reply.code != 200) {
            setError(code, message, QStringLiteral("ftp_error"),
                     QStringLiteral("服务器拒绝主动模式：%1").arg(reply.text));
            cleanupData();
            return false;
        }
        return true;
    }

    // 被动模式：先 EPSV（扩展被动，服务器不回 IP，NAT 友好），失败回退 PASV。
    // 整个协商链 + 数据连接最多重试 2 次（服务器可能只给瞬时端口）；
    // 失败时把完整过程拼进 message，方便调用方在日志里看到经历了什么。
    QList<QString> trail; // 协商链的简短描述，失败时拼进 message
    for (int dataAttempt = 1; dataAttempt <= 2; ++dataAttempt) {
        cleanupData();
        Reply reply;
        quint16 port = 0;
        QString mode;

        // --- EPSV 尝试（短链：429 重试 1 次，500/502 等直接回退 PASV） ---
        bool epsvOk = false;
        for (int epsvAttempt = 1; epsvAttempt <= 2 && !epsvOk; ++epsvAttempt) {
            if (!sendCommand(QStringLiteral("EPSV"), &reply, code, message)) {
                // 控制连接断了，不是被动模式的锅
                return false;
            }
            if (reply.code == 229) {
                const QRegularExpression re(QStringLiteral("\\(\\|\\|\\|(\\d+)\\|"));
                const QRegularExpressionMatch match = re.match(reply.text);
                if (match.hasMatch()) {
                    port = static_cast<quint16>(match.captured(1).toUInt());
                    if (port != 0) {
                        mode = QStringLiteral("EPSV");
                        epsvOk = true;
                        trail << QStringLiteral("EPSV→229");
                    }
                }
                if (!epsvOk)
                    trail << QStringLiteral("EPSV→229(端口非法)");
            } else if (reply.code == 429) {
                // 太多被动连接，短等后重试一次
                trail << QStringLiteral("EPSV→429(等待 200ms)");
                QThread::msleep(200);
                continue;
            } else if (reply.code == 425) {
                trail << QStringLiteral("EPSV→425(服务器数据端口不可用)");
                break; // 不再重试 EPSV，直接 PASV
            } else if (reply.code == 500 || reply.code == 502 || reply.code == 504
                       || reply.code == 501 || reply.code == 555) {
                trail << QStringLiteral("EPSV→%1(服务器不支持)").arg(reply.code);
                break; // 回退 PASV
            } else {
                trail << QStringLiteral("EPSV→%1").arg(reply.code);
                break; // 回退 PASV
            }
        }

        // --- EPSV 没给出有效端口 → PASV ---
        if (!epsvOk) {
            if (!sendCommand(QStringLiteral("PASV"), &reply, code, message))
                return false;
            if (reply.code != 227) {
                trail << QStringLiteral("PASV→%1").arg(reply.code);
                if (dataAttempt < 2) {
                    trail << QStringLiteral("数据端口协商失败，重试");
                    continue;
                }
                setError(code, message, QStringLiteral("ftp_error"),
                         QStringLiteral("无法进入被动模式：%1").arg(reply.text));
                return false;
            }
            const QRegularExpression re(
                QStringLiteral("\\((\\d+),(\\d+),(\\d+),(\\d+),(\\d+),(\\d+)\\)"));
            const QRegularExpressionMatch match = re.match(reply.text);
            if (!match.hasMatch()) {
                trail << QStringLiteral("PASV→227(应答非法)");
                if (dataAttempt < 2) {
                    trail << QStringLiteral("数据端口协商失败，重试");
                    continue;
                }
                setError(code, message, QStringLiteral("ftp_error"),
                         QStringLiteral("PASV 应答非法：%1").arg(reply.text));
                return false;
            }
            const quint16 high = static_cast<quint16>(match.captured(5).toUInt());
            const quint16 low = static_cast<quint16>(match.captured(6).toUInt());
            port = static_cast<quint16>(high * 256 + low);
            if (port == 0) {
                trail << QStringLiteral("PASV→227(端口为 0)");
                if (dataAttempt < 2) {
                    trail << QStringLiteral("数据端口协商失败，重试");
                    continue;
                }
                setError(code, message, QStringLiteral("ftp_error"),
                         QStringLiteral("被动模式端口无效"));
                return false;
            }
            mode = QStringLiteral("PASV");
            trail << QStringLiteral("PASV→227");
        }

        // --- 连接数据端口（地址取控制连接对端，避免服务器 NAT 后返回私网 IP） ---
        auto *data = new QSslSocket;
        configureSsl(data);
        m_data = data;
        m_passiveMode = mode;

        const QHostAddress peer = m_control ? m_control->peerAddress() : QHostAddress();
        data->connectToHost(peer.isNull() ? m_config.host : peer.toString(), port);
        if (waitConnected(data, QStringLiteral("数据"), code, message))
            return true;

        // 数据连接失败：cleanup 后换一个被动端口再试
        trail << QStringLiteral("%1→连接失败(%2/2)：%3")
                     .arg(mode)
                     .arg(dataAttempt)
                     .arg(message ? *message : QStringLiteral("未知"));
        cleanupData();
        if (dataAttempt < 2) {
            trail << QStringLiteral("换端口重试");
        }
    }

    setError(code, message, QStringLiteral("network"),
             QStringLiteral("被动模式失败：%1").arg(trail.join(QStringLiteral(" → "))));
    return false;
}

bool FtpClient::finishData(QTcpSocket **data, QString *code, QString *message)
{
    if (!m_config.active) {
        // 显式 FTPS 的数据连接在传输命令被接受（150）后才开始握手：
        // 服务器通常要等命令才 accept，提前等待握手会与服务器互相阻塞。
        if (m_data && m_config.tls != FtpConfig::Tls::None
            && !startTls(static_cast<QSslSocket *>(m_data), QStringLiteral("数据"), code,
                         message)) {
            cleanupData();
            return false;
        }
        *data = m_data;
        return true;
    }

    QElapsedTimer timer;
    timer.start();
    while (m_listener && !m_listener->hasPendingConnections()) {
        if (isCancelled()) {
            setError(code, message, QStringLiteral("aborted"), QStringLiteral("已取消"));
            return false;
        }
        if (timer.elapsed() >= qint64(m_config.timeoutSecs) * 1000) {
            setError(code, message, QStringLiteral("timeout"),
                     QStringLiteral("等待主动模式数据连接超时"));
            return false;
        }
        m_listener->waitForNewConnection(kSliceMs);
    }

    if (!m_listener) {
        setError(code, message, QStringLiteral("network"),
                 QStringLiteral("主动模式监听已关闭"));
        return false;
    }

    QTcpSocket *pending = m_listener->nextPendingConnection();
    if (!pending) {
        setError(code, message, QStringLiteral("network"),
                 QStringLiteral("主动模式未收到数据连接"));
        return false;
    }
    pending->setParent(nullptr);
    m_data = pending;
    *data = m_data;
    return true;
}

bool FtpClient::retrieveListing(const QString &command, const QString &path, QByteArray *text,
                                int *listingReply, QString *replyText, QString *code,
                                QString *message)
{
    QTcpSocket *data = nullptr;
    if (!beginData(code, message))
        return false;

    const QString full = path.isEmpty() ? command : command + QLatin1Char(' ') + path;
    Reply reply;
    if (!sendCommand(full, &reply, code, message)) {
        cleanupData();
        return false;
    }
    *listingReply = reply.code;
    *replyText = reply.text;
    if (reply.code != 125 && reply.code != 150) {
        cleanupData();
        return true;
    }

    if (!finishData(&data, code, message) || !data) {
        cleanupData();
        return false;
    }

    text->clear();
    QElapsedTimer idle;
    idle.start();
    while (true) {
        if (isCancelled()) {
            setError(code, message, QStringLiteral("aborted"), QStringLiteral("已取消"));
            cleanupData();
            return false;
        }
        if (data->bytesAvailable() == 0) {
            if (data->state() != QAbstractSocket::ConnectedState)
                break;
            if (!data->waitForReadyRead(kSliceMs)) {
                if (data->bytesAvailable() == 0
                    && data->state() != QAbstractSocket::ConnectedState)
                    break;
                if (idle.elapsed() >= qint64(m_config.timeoutSecs) * 1000) {
                    setError(code, message, QStringLiteral("timeout"),
                             QStringLiteral("等待目录清单超时"));
                    cleanupData();
                    return false;
                }
                continue;
            }
        }
        const QByteArray chunk = data->read(kChunkSize);
        if (chunk.isEmpty()) {
            if (data->state() != QAbstractSocket::ConnectedState)
                break;
            continue;
        }
        text->append(chunk);
        if (text->size() > kMaxListingBytes) {
            setError(code, message, QStringLiteral("ftp_error"),
                     QStringLiteral("目录清单超过 %1 字节上限").arg(kMaxListingBytes));
            cleanupData();
            return false;
        }
        idle.restart();
    }
    cleanupData();

    Reply finalReply;
    if (!readReply(&finalReply, code, message))
        return false;
    if (finalReply.code != 226 && finalReply.code != 250) {
        setError(code, message, QStringLiteral("ftp_error"),
                 QStringLiteral("目录清单未被确认：%1").arg(finalReply.text));
        return false;
    }
    return true;
}

bool FtpClient::listDir(const QString &path, QVector<FtpEntry> *entries, QString *code,
                        QString *message)
{
    entries->clear();

    QByteArray text;
    int listingReply = 0;
    QString replyText;
    m_listingMlsd = true;
    if (!retrieveListing(QStringLiteral("MLSD"), path, &text, &listingReply, &replyText, code,
                         message))
        return false;

    if (listingReply != 125 && listingReply != 150) {
        // 服务器不支持 MLSD：回退 LIST，兼容老服务器。
        m_listingMlsd = false;
        if (!retrieveListing(QStringLiteral("LIST"), path, &text, &listingReply, &replyText, code,
                             message))
            return false;
        if (listingReply != 125 && listingReply != 150) {
            setError(code, message, QStringLiteral("ftp_error"),
                     QStringLiteral("列目录失败：%1").arg(replyText));
            return false;
        }
        parseListListing(text, entries);
        return true;
    }

    parseMlsdListing(text, entries);
    return true;
}

bool FtpClient::makeDir(const QString &path, bool *created, QString *code, QString *message)
{
    *created = false;
    Reply reply;
    if (!sendCommand(QStringLiteral("MKD ") + path, &reply, code, message))
        return false;
    if (reply.code == 257) {
        *created = true;
        return true;
    }
    if (reply.code == 550 || reply.code == 521) {
        // 已有同名目录（或权限不足）：视为已存在，后续 STOR/MKD 会暴露真正的问题。
        *created = false;
        return true;
    }

    setError(code, message, QStringLiteral("ftp_error"),
             QStringLiteral("MKD 失败：%1").arg(reply.text));
    return false;
}

bool FtpClient::ensureDir(const QString &path, QString *code, QString *message)
{
    QString trimmed = path;
    while (trimmed.endsWith(QLatin1Char('/')) && trimmed.size() > 1)
        trimmed.chop(1);
    if (trimmed.isEmpty() || trimmed == QLatin1String("/") || trimmed == QLatin1String("."))
        return true;

    const bool absolute = trimmed.startsWith(QLatin1Char('/'));
    const QStringList parts = trimmed.split(QLatin1Char('/'), Qt::SkipEmptyParts);
    QString current = absolute ? QStringLiteral("/") : QString();
    for (const QString &part : parts) {
        if (current.isEmpty())
            current = part;
        else if (current.endsWith(QLatin1Char('/')))
            current += part;
        else
            current += QLatin1Char('/') + part;

        bool created = false;
        if (!makeDir(current, &created, code, message))
            return false;
    }
    return true;
}

bool FtpClient::removeFile(const QString &path, bool *removed, QString *code, QString *message)
{
    *removed = false;
    Reply reply;
    if (!sendCommand(QStringLiteral("DELE ") + path, &reply, code, message))
        return false;
    if (reply.code == 250)
        *removed = true;
    else if (reply.code != 550)
        setError(code, message, QStringLiteral("ftp_error"),
                 QStringLiteral("DELE 失败：%1").arg(reply.text));
    return true;
}

bool FtpClient::removeDir(const QString &path, bool *removed, QString *code, QString *message)
{
    *removed = false;
    Reply reply;
    if (!sendCommand(QStringLiteral("RMD ") + path, &reply, code, message))
        return false;
    if (reply.code == 250)
        *removed = true;
    else if (reply.code != 550)
        setError(code, message, QStringLiteral("ftp_error"),
                 QStringLiteral("RMD 失败：%1").arg(reply.text));
    return true;
}

bool FtpClient::waitWritable(QTcpSocket *socket, QString *code, QString *message)
{
    QElapsedTimer timer;
    timer.start();
    while (socket->bytesToWrite() > 0) {
        if (isCancelled()) {
            setError(code, message, QStringLiteral("aborted"), QStringLiteral("已取消"));
            return false;
        }
        if (socket->state() != QAbstractSocket::ConnectedState) {
            setError(code, message, QStringLiteral("network"),
                     QStringLiteral("数据连接已断开"));
            return false;
        }
        if (!socket->waitForBytesWritten(kSliceMs)
            && timer.elapsed() >= qint64(m_config.timeoutSecs) * 1000) {
            setError(code, message, QStringLiteral("timeout"),
                     QStringLiteral("发送数据超时"));
            return false;
        }
    }
    return true;
}

bool FtpClient::upload(const QString &localPath, const QString &remotePath, qint64 resumeOffset,
                       QString *code, QString *message, qint64 *sentBytes)
{
    QFile local(localPath);
    if (!local.open(QIODevice::ReadOnly)) {
        setError(code, message, QStringLiteral("local_error"),
                 QStringLiteral("无法读取本地文件：%1").arg(local.errorString()));
        return false;
    }

    const qint64 localSize = local.size();
    qint64 offset = resumeOffset < 0 ? 0 : resumeOffset;
    if (offset > localSize)
        offset = 0;

    if (offset > 0) {
        Reply rest;
        if (!sendCommand(QStringLiteral("REST ") + QString::number(offset), &rest, code, message))
            return false;
        if (rest.code != 350) {
            // 服务器不支持在 STOR 前 REST：退回整文件重传。
            offset = 0;
        }
    }

    if (!local.seek(offset)) {
        setError(code, message, QStringLiteral("local_error"),
                 QStringLiteral("无法定位本地文件：%1").arg(local.errorString()));
        return false;
    }

    if (!beginData(code, message))
        return false;

    Reply reply;
    if (!sendCommand(QStringLiteral("STOR ") + remotePath, &reply, code, message)) {
        cleanupData();
        return false;
    }
    if (reply.code != 125 && reply.code != 150) {
        setError(code, message, QStringLiteral("ftp_error"),
                 QStringLiteral("STOR 被拒绝：%1").arg(reply.text));
        cleanupData();
        return false;
    }

    QTcpSocket *data = nullptr;
    if (!finishData(&data, code, message) || !data) {
        cleanupData();
        return false;
    }

    qint64 done = offset;
    QElapsedTimer idle;
    idle.start();
    while (!local.atEnd()) {
        if (isCancelled()) {
            setError(code, message, QStringLiteral("aborted"), QStringLiteral("已取消"));
            cleanupData();
            return false;
        }

        const QByteArray chunk = local.read(kChunkSize);
        if (chunk.isEmpty()) {
            if (local.error() != QFile::NoError) {
                setError(code, message, QStringLiteral("local_error"),
                         QStringLiteral("读取本地文件失败：%1").arg(local.errorString()));
                cleanupData();
                return false;
            }
            break;
        }

        if (m_throttle)
            m_throttle(chunk.size());

        qint64 written = 0;
        while (written < chunk.size()) {
            const qint64 n = data->write(chunk.constData() + written, chunk.size() - written);
            if (n <= 0) {
                setError(code, message, QStringLiteral("network"),
                         QStringLiteral("写入数据连接失败：%1").arg(data->errorString()));
                cleanupData();
                return false;
            }
            written += n;
            if (!waitWritable(data, code, message)) {
                cleanupData();
                return false;
            }
        }

        done += chunk.size();
        if (m_progress && !m_progress(done, localSize)) {
            setError(code, message, QStringLiteral("aborted"), QStringLiteral("已取消"));
            cleanupData();
            return false;
        }
        idle.restart();
    }

    if (!waitWritable(data, code, message)) {
        cleanupData();
        return false;
    }
    // TLS 1.3 下服务端会在数据连接上下发 NewSessionTicket。关闭前必须先把这些
    // 主动下发的内容读掉，否则 Windows 对仍有未读数据的套接字直接发送 RST，
    // 服务端可能因此丢弃仍在途的上传数据。
    if (m_config.tls != FtpConfig::Tls::None) {
        QElapsedTimer drain;
        drain.start();
        while (drain.elapsed() < 1000) {
            if (!data->waitForReadyRead(50) && data->bytesAvailable() == 0)
                break;
            while (data->bytesAvailable() > 0)
                data->readAll();
        }
    }
    data->readAll();
    data->disconnectFromHost();
    QElapsedTimer closeTimer;
    closeTimer.start();
    while (data->state() != QAbstractSocket::UnconnectedState) {
        if (closeTimer.elapsed() >= qint64(m_config.timeoutSecs) * 1000)
            break;
        if (data->bytesAvailable() > 0) {
            data->readAll();
            continue;
        }
        data->waitForDisconnected(kSliceMs);
    }
    data->readAll();
    cleanupData();

    Reply finalReply;
    if (!readReply(&finalReply, code, message))
        return false;
    if (finalReply.code != 226 && finalReply.code != 250) {
        setError(code, message, QStringLiteral("ftp_error"),
                 QStringLiteral("上传未被确认：%1").arg(finalReply.text));
        return false;
    }

    if (sentBytes)
        *sentBytes = done - offset;
    return true;
}

bool FtpClient::download(const QString &remotePath, QFile *partFile, qint64 offset,
                         qint64 totalSize, QString *code, QString *message)
{
    if (!partFile || !partFile->isOpen()) {
        setError(code, message, QStringLiteral("local_error"),
                 QStringLiteral("本地 .part 未打开"));
        return false;
    }
    if (!partFile->seek(offset)) {
        setError(code, message, QStringLiteral("local_error"),
                 QStringLiteral("无法定位本地 .part：%1").arg(partFile->errorString()));
        return false;
    }

    if (!beginData(code, message))
        return false;

    if (offset > 0) {
        Reply rest;
        if (!sendCommand(QStringLiteral("REST ") + QString::number(offset), &rest, code, message)) {
            cleanupData();
            return false;
        }
        if (rest.code != 350) {
            setError(code, message, QStringLiteral("ftp_error"),
                     QStringLiteral("服务器不支持 REST 续传：%1").arg(rest.text));
            cleanupData();
            return false;
        }
    }

    Reply reply;
    if (!sendCommand(QStringLiteral("RETR ") + remotePath, &reply, code, message)) {
        cleanupData();
        return false;
    }
    if (reply.code != 125 && reply.code != 150) {
        setError(code, message, QStringLiteral("ftp_error"),
                 QStringLiteral("RETR 被拒绝：%1").arg(reply.text));
        cleanupData();
        return false;
    }

    QTcpSocket *data = nullptr;
    if (!finishData(&data, code, message) || !data) {
        cleanupData();
        return false;
    }

    qint64 done = offset;
    QElapsedTimer idle;
    idle.start();
    while (true) {
        if (isCancelled()) {
            setError(code, message, QStringLiteral("aborted"), QStringLiteral("已取消"));
            cleanupData();
            return false;
        }

        if (data->bytesAvailable() == 0) {
            if (data->state() != QAbstractSocket::ConnectedState)
                break;
            if (!data->waitForReadyRead(kSliceMs)) {
                if (data->bytesAvailable() == 0
                    && data->state() != QAbstractSocket::ConnectedState)
                    break;
                if (idle.elapsed() >= qint64(m_config.timeoutSecs) * 1000) {
                    setError(code, message, QStringLiteral("timeout"),
                             QStringLiteral("等待数据超时"));
                    cleanupData();
                    return false;
                }
                continue;
            }
        }

        const QByteArray chunk = data->read(kChunkSize);
        if (chunk.isEmpty()) {
            if (data->state() != QAbstractSocket::ConnectedState)
                break;
            continue;
        }

        if (m_throttle)
            m_throttle(chunk.size());

        qint64 written = 0;
        while (written < chunk.size()) {
            const qint64 n = partFile->write(chunk.constData() + written, chunk.size() - written);
            if (n <= 0) {
                setError(code, message, QStringLiteral("local_error"),
                         QStringLiteral("写入本地文件失败：%1").arg(partFile->errorString()));
                cleanupData();
                return false;
            }
            written += n;
        }

        done += chunk.size();
        if (m_progress && !m_progress(done, totalSize)) {
            setError(code, message, QStringLiteral("aborted"), QStringLiteral("已取消"));
            cleanupData();
            return false;
        }
        idle.restart();
    }

    if (data->state() != QAbstractSocket::UnconnectedState)
        data->waitForDisconnected(m_config.timeoutSecs * 1000);
    cleanupData();

    Reply finalReply;
    if (!readReply(&finalReply, code, message))
        return false;
    if (finalReply.code != 226 && finalReply.code != 250) {
        setError(code, message, QStringLiteral("ftp_error"),
                 QStringLiteral("下载未被确认：%1").arg(finalReply.text));
        return false;
    }

    if (totalSize >= 0 && done != totalSize) {
        setError(code, message, QStringLiteral("network"),
                 QStringLiteral("下载长度不一致：期望 %1，实际 %2").arg(totalSize).arg(done));
        return false;
    }
    return true;
}
