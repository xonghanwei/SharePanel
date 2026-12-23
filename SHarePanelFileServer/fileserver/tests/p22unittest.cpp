#include <QAtomicInt>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QHash>
#include <QHostAddress>
#include <QMutex>
#include <QMutexLocker>
#include <QTextStream>
#include <QTemporaryDir>
#include <QStringList>
#include <QTcpServer>
#include <QTcpSocket>
#include <QThread>
#include <QWaitCondition>

#include "clioptions.h"
#include "ftpclient.h"

#include <cstdio>

namespace {

int g_checks = 0;
int g_failures = 0;

void report(bool ok, const QString &name, const QString &detail = QString())
{
    ++g_checks;
    if (ok) {
        QTextStream(stdout) << "  PASS  " << name << "\n";
        return;
    }
    ++g_failures;
    QTextStream(stdout) << "  FAIL  " << name;
    if (!detail.isEmpty())
        QTextStream(stdout) << "  (" << detail << ")";
    QTextStream(stdout) << "\n";
}

#define CHECK(cond) report((cond), QStringLiteral(#cond))
#define CHECK_MSG(cond, detail) report((cond), QStringLiteral(#cond), (detail))

void section(const QString &name)
{
    QTextStream(stdout) << "\n[" << name << "]\n";
}

bool writeFile(const QString &path, const QByteArray &data)
{
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate))
        return false;
    const bool ok = file.write(data) == data.size();
    file.close();
    return ok;
}

QByteArray readFile(const QString &path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly))
        return QByteArray();
    return file.readAll();
}

/** 确定性伪随机内容，避免压缩/全零数据掩盖长度问题 */
QByteArray makePayload(int size)
{
    QByteArray data(size, '\0');
    quint32 seed = 0x12345678u;
    for (int i = 0; i < size; ++i) {
        seed = seed * 1664525u + 1013904223u;
        data[i] = static_cast<char>((seed >> 16) & 0xFF);
    }
    return data;
}

/**
 * 最小 FTP 测试服务器（P22）：
 * 在独立线程内用阻塞 socket 串行服务控制连接，支持多行 greeting、USER/PASS、
 * TYPE I、SIZE、MDTM、EPSV/PASV 数据连接、REST、STOR、RETR、QUIT。
 */
class FakeFtpServer : public QThread
{
public:
    struct Options {
        bool rejectLogin = false;      // USER 直接 530
        QString requiredPassword;      // 非空时 PASS 必须匹配
        bool epsvEnabled = true;       // false 时 EPSV 回 500，客户端走 PASV
        bool restEnabled = true;       // false 时 REST 回 502
        bool mdtmEnabled = true;       // false 时 MDTM 回 502
        bool mlsdEnabled = true;       // false 时 MLSD 回 500，客户端应回退 LIST
        QStringList mlsdListing;       // MLSD 数据连接返回的内容（逐行）
        QStringList listListing;       // LIST 数据连接返回的内容（逐行）
        QString mtimeStamp = QStringLiteral("20240102030405");

        // --- 被动模式健壮性测试选项 ---
        int epsv429Once = 0;           // 前 N 次 EPSV 返回 429 Too Many Connections
        int pasvFailOnce = 0;          // 前 N 次 PASV 返回 500（模拟服务器端口耗尽）
        int closeListenAfterEpsv = 0;  // 前 N 次 EPSV 返回 229 后立即关闭 listen socket
        int closeListenAfterPasv = 0;  // 前 N 次 PASV 返回 227 后立即关闭 listen socket
    };

    FakeFtpServer() = default;

    explicit FakeFtpServer(const Options &options)
        : m_options(options)
    {
    }

    ~FakeFtpServer() override { stop(); }

    void stop()
    {
        if (!isRunning())
            return;
        m_stop.storeRelaxed(1);
        wait();
    }

    quint16 port()
    {
        QMutexLocker locker(&m_mutex);
        while (m_port == 0 && !m_failed && isRunning())
            m_ready.wait(&m_mutex);
        return m_port;
    }

    bool failed()
    {
        QMutexLocker locker(&m_mutex);
        return m_failed;
    }

    void setFile(const QString &path, const QByteArray &content)
    {
        QMutexLocker locker(&m_mutex);
        m_files.insert(path, content);
    }

    QByteArray fileBytes(const QString &path)
    {
        QMutexLocker locker(&m_mutex);
        return m_files.value(path);
    }

    QStringList commands()
    {
        QMutexLocker locker(&m_mutex);
        return m_commands;
    }

    QList<qint64> restOffsets()
    {
        QMutexLocker locker(&m_mutex);
        return m_restOffsets;
    }

    int epsvCount()
    {
        QMutexLocker locker(&m_mutex);
        return m_epsvCount;
    }

    int pasvCount()
    {
        QMutexLocker locker(&m_mutex);
        return m_pasvCount;
    }

protected:
    void run() override
    {
        QTcpServer server;
        if (!server.listen(QHostAddress::LocalHost, 0)) {
            QMutexLocker locker(&m_mutex);
            m_failed = true;
            m_ready.wakeAll();
            return;
        }
        {
            QMutexLocker locker(&m_mutex);
            m_port = server.serverPort();
            m_ready.wakeAll();
        }

        while (m_stop.loadRelaxed() == 0) {
            if (!server.waitForNewConnection(100))
                continue;
            QTcpSocket *control = server.nextPendingConnection();
            if (!control)
                continue;
            serveControl(control);
            control->disconnectFromHost();
            if (control->state() != QAbstractSocket::UnconnectedState)
                control->waitForDisconnected(1000);
            delete control;
        }
        server.close();
    }

private:
    void sendLine(QTcpSocket *socket, const QByteArray &line)
    {
        socket->write(line + "\r\n");
        socket->waitForBytesWritten(1000);
    }

    void serveControl(QTcpSocket *control)
    {
        sendLine(control, QByteArrayLiteral("220-Fake FTP server ready"));
        sendLine(control, QByteArrayLiteral("220-多行欢迎信息（测试 readReply）"));
        sendLine(control, QByteArrayLiteral("220 Ready"));

        QTcpServer *dataServer = nullptr;
        qint64 rest = 0;
        QByteArray rx;
        QElapsedTimer idle;
        idle.start();

        while (m_stop.loadRelaxed() == 0) {
            if (!control->waitForReadyRead(100)) {
                if (control->state() != QAbstractSocket::ConnectedState)
                    break;
                if (idle.elapsed() >= 30000)
                    break;
                continue;
            }
            idle.restart();
            rx += control->readAll();
            int nl = -1;
            while ((nl = rx.indexOf('\n')) >= 0) {
                QByteArray raw = rx.left(nl);
                rx.remove(0, nl + 1);
                if (raw.endsWith('\r'))
                    raw.chop(1);
                if (!handleCommand(control, QString::fromUtf8(raw), &dataServer, &rest))
                    return;
            }
        }

        delete dataServer;
    }

    QTcpServer *makeDataServer()
    {
        QTcpServer *server = new QTcpServer;
        if (!server->listen(QHostAddress::LocalHost, 0)) {
            delete server;
            return nullptr;
        }
        return server;
    }

    QTcpSocket *acceptData(QTcpServer *server)
    {
        if (!server)
            return nullptr;
        if (!server->waitForNewConnection(5000))
            return nullptr;
        return server->nextPendingConnection();
    }

    void resetPassive(QTcpServer **dataServer)
    {
        delete *dataServer;
        *dataServer = nullptr;
    }

    bool handleCommand(QTcpSocket *control, const QString &line, QTcpServer **dataServer,
                       qint64 *rest)
    {
        {
            QMutexLocker locker(&m_mutex);
            m_commands.append(line);
        }

        const int sp = line.indexOf(QLatin1Char(' '));
        const QString cmd = (sp < 0 ? line : line.left(sp)).toUpper();
        const QString arg = sp < 0 ? QString() : line.mid(sp + 1);
        const QByteArray argBytes = arg.toUtf8();

        if (cmd == QLatin1String("USER")) {
            if (m_options.rejectLogin) {
                sendLine(control, QByteArrayLiteral("530 Login incorrect"));
                return true;
            }
            sendLine(control, QByteArrayLiteral("331 Password required"));
            return true;
        }
        if (cmd == QLatin1String("PASS")) {
            if (!m_options.requiredPassword.isEmpty()
                && arg != m_options.requiredPassword) {
                sendLine(control, QByteArrayLiteral("530 Login incorrect"));
                return true;
            }
            sendLine(control, QByteArrayLiteral("230 Login successful"));
            return true;
        }
        if (cmd == QLatin1String("TYPE")) {
            sendLine(control, QByteArrayLiteral("200 Type set to I"));
            return true;
        }
        if (cmd == QLatin1String("SIZE")) {
            QByteArray content;
            bool exists = false;
            {
                QMutexLocker locker(&m_mutex);
                exists = m_files.contains(arg);
                if (exists)
                    content = m_files.value(arg);
            }
            if (!exists)
                sendLine(control, QByteArrayLiteral("550 No such file"));
            else
                sendLine(control, QByteArrayLiteral("213 ") + QByteArray::number(content.size()));
            return true;
        }
        if (cmd == QLatin1String("MDTM")) {
            if (!m_options.mdtmEnabled) {
                sendLine(control, QByteArrayLiteral("502 MDTM not implemented"));
                return true;
            }
            bool exists = false;
            {
                QMutexLocker locker(&m_mutex);
                exists = m_files.contains(arg);
            }
            if (!exists)
                sendLine(control, QByteArrayLiteral("550 No such file"));
            else
                sendLine(control, QByteArrayLiteral("213 ") + m_options.mtimeStamp.toLatin1());
            return true;
        }
        if (cmd == QLatin1String("EPSV")) {
            {
                QMutexLocker locker(&m_mutex);
                ++m_epsvCount;
            }
            resetPassive(dataServer);
            if (!m_options.epsvEnabled) {
                sendLine(control, QByteArrayLiteral("500 EPSV not understood"));
                return true;
            }
            // 前 N 次 EPSV 返回 429（Too Many Connections）
            if (m_options.epsv429Once > 0) {
                int count = 0;
                {
                    QMutexLocker locker(&m_mutex);
                    count = m_epsvCount;
                }
                if (count <= m_options.epsv429Once) {
                    sendLine(control, QByteArrayLiteral("429 Too Many Connections"));
                    return true;
                }
            }
            QTcpServer *server = makeDataServer();
            if (!server) {
                sendLine(control, QByteArrayLiteral("425 Cannot open data connection"));
                return true;
            }
            *dataServer = server;
            sendLine(control, QByteArrayLiteral("229 Entering Extended Passive Mode (|||")
                                  + QByteArray::number(server->serverPort()) + "|)");
            if (m_options.closeListenAfterEpsv > 0) {
                int count = 0;
                {
                    QMutexLocker locker(&m_mutex);
                    count = m_epsvCount;
                }
                if (count <= m_options.closeListenAfterEpsv)
                    resetPassive(dataServer);
            }
            return true;
        }
        if (cmd == QLatin1String("PASV")) {
            {
                QMutexLocker locker(&m_mutex);
                ++m_pasvCount;
            }
            resetPassive(dataServer);
            // 前 N 次 PASV 返回 500（模拟服务器端口耗尽）
            if (m_options.pasvFailOnce > 0) {
                int count = 0;
                {
                    QMutexLocker locker(&m_mutex);
                    count = m_pasvCount;
                }
                if (count <= m_options.pasvFailOnce) {
                    sendLine(control, QByteArrayLiteral("500 PASV not understood"));
                    return true;
                }
            }
            QTcpServer *server = makeDataServer();
            if (!server) {
                sendLine(control, QByteArrayLiteral("425 Cannot open data connection"));
                return true;
            }
            *dataServer = server;
            const quint16 p = server->serverPort();
            sendLine(control, QByteArrayLiteral("227 Entering Passive Mode (127,0,0,1,")
                                  + QByteArray::number(p / 256) + ","
                                  + QByteArray::number(p % 256) + ")");
            if (m_options.closeListenAfterPasv > 0) {
                int count = 0;
                {
                    QMutexLocker locker(&m_mutex);
                    count = m_pasvCount;
                }
                if (count <= m_options.closeListenAfterPasv)
                    resetPassive(dataServer);
            }
            return true;
        }
        if (cmd == QLatin1String("REST")) {
            if (!m_options.restEnabled) {
                sendLine(control, QByteArrayLiteral("502 REST not implemented"));
                return true;
            }
            bool ok = false;
            const qint64 offset = arg.toLongLong(&ok);
            if (!ok || offset < 0) {
                sendLine(control, QByteArrayLiteral("501 Bad REST offset"));
                return true;
            }
            {
                QMutexLocker locker(&m_mutex);
                m_restOffsets.append(offset);
            }
            *rest = offset;
            sendLine(control, QByteArrayLiteral("350 Restarting at ")
                                  + QByteArray::number(offset));
            return true;
        }
        if (cmd == QLatin1String("MLSD") || cmd == QLatin1String("LIST")) {
            const bool mlsd = cmd == QLatin1String("MLSD");
            if (mlsd && !m_options.mlsdEnabled) {
                sendLine(control, QByteArrayLiteral("500 MLSD not understood"));
                return true;
            }
            QTcpSocket *data = acceptData(*dataServer);
            if (!data) {
                sendLine(control, QByteArrayLiteral("425 Cannot open data connection"));
                resetPassive(dataServer);
                return true;
            }
            sendLine(control, QByteArrayLiteral("150 Opening ASCII mode data connection"));
            const QStringList &lines = mlsd ? m_options.mlsdListing : m_options.listListing;
            QByteArray body;
            for (const QString &line : lines)
                body += line.toUtf8() + "\r\n";
            data->write(body);
            data->waitForBytesWritten(5000);
            data->disconnectFromHost();
            if (data->state() != QAbstractSocket::UnconnectedState)
                data->waitForDisconnected(5000);
            delete data;
            resetPassive(dataServer);
            sendLine(control, QByteArrayLiteral("226 Transfer complete"));
            return true;
        }
        if (cmd == QLatin1String("MKD")) {
            sendLine(control, QByteArrayLiteral("257 \"") + argBytes + QByteArrayLiteral("\" created"));
            return true;
        }
        if (cmd == QLatin1String("RMD")) {
            sendLine(control, QByteArrayLiteral("250 Removed"));
            return true;
        }
        if (cmd == QLatin1String("DELE")) {
            {
                QMutexLocker locker(&m_mutex);
                m_files.remove(arg);
            }
            sendLine(control, QByteArrayLiteral("250 Deleted"));
            return true;
        }
        if (cmd == QLatin1String("STOR")) {
            QTcpSocket *data = acceptData(*dataServer);
            if (!data) {
                sendLine(control, QByteArrayLiteral("425 Cannot open data connection"));
                resetPassive(dataServer);
                *rest = 0;
                return true;
            }
            sendLine(control, QByteArrayLiteral("150 Opening binary mode data connection"));

            QByteArray received;
            QElapsedTimer timer;
            timer.start();
            while (timer.elapsed() < 15000) {
                if (data->waitForReadyRead(100))
                    received += data->readAll();
                else
                    received += data->readAll();
                if (data->state() != QAbstractSocket::ConnectedState
                    && data->bytesAvailable() == 0)
                    break;
            }
            received += data->readAll();
            delete data;
            resetPassive(dataServer);

            {
                QMutexLocker locker(&m_mutex);
                QByteArray assembled;
                if (*rest > 0 && m_files.contains(arg))
                    assembled = m_files.value(arg).left(static_cast<int>(*rest));
                assembled += received;
                m_files.insert(arg, assembled);
            }
            *rest = 0;
            sendLine(control, QByteArrayLiteral("226 Transfer complete"));
            return true;
        }
        if (cmd == QLatin1String("RETR")) {
            QByteArray content;
            bool exists = false;
            {
                QMutexLocker locker(&m_mutex);
                exists = m_files.contains(arg);
                if (exists)
                    content = m_files.value(arg);
            }
            QTcpSocket *data = acceptData(*dataServer);
            if (!data) {
                sendLine(control, QByteArrayLiteral("425 Cannot open data connection"));
                resetPassive(dataServer);
                *rest = 0;
                return true;
            }
            if (!exists) {
                delete data;
                resetPassive(dataServer);
                *rest = 0;
                sendLine(control, QByteArrayLiteral("550 No such file"));
                return true;
            }
            sendLine(control, QByteArrayLiteral("150 Opening binary mode data connection"));

            if (*rest > 0)
                content = content.mid(static_cast<int>(*rest));
            *rest = 0;
            data->write(content);
            data->waitForBytesWritten(5000);
            data->disconnectFromHost();
            if (data->state() != QAbstractSocket::UnconnectedState)
                data->waitForDisconnected(5000);
            delete data;
            resetPassive(dataServer);

            sendLine(control, QByteArrayLiteral("226 Transfer complete"));
            return true;
        }
        if (cmd == QLatin1String("QUIT")) {
            sendLine(control, QByteArrayLiteral("221 Bye"));
            return false;
        }
        if (cmd == QLatin1String("NOOP")) {
            sendLine(control, QByteArrayLiteral("200 OK"));
            return true;
        }

        sendLine(control, QByteArrayLiteral("502 Command not implemented"));
        return true;
    }

    const Options m_options;
    QMutex m_mutex;
    QWaitCondition m_ready;
    quint16 m_port = 0;
    bool m_failed = false;
    QAtomicInt m_stop{0};
    QHash<QString, QByteArray> m_files;
    QStringList m_commands;
    QList<qint64> m_restOffsets;
    int m_epsvCount = 0;
    int m_pasvCount = 0;
};

FtpConfig makeConfig(quint16 port, int timeoutSecs = 5)
{
    FtpConfig config;
    config.host = QStringLiteral("127.0.0.1");
    config.port = port;
    config.timeoutSecs = timeoutSecs;
    return config;
}

// ---------------------------------------------------------------------------
// CLI 解析
// ---------------------------------------------------------------------------

void testCli()
{
    section(QStringLiteral("CLI options"));

    {
        const CliResult r = parseCliOptions({QStringLiteral("fileserver")});
        CHECK(r.status == CliStatus::Ok);
        CHECK(r.options.ftpPort == 21);
        CHECK(r.options.ftpUser == QStringLiteral("anonymous"));
        CHECK(r.options.ftpPassword == QStringLiteral("anonymous"));
        CHECK(r.options.ftpTimeoutSecs == 30);
        CHECK(!r.options.hasFtpTasks());
        CHECK(!r.options.hasProtocolTasks());
    }

    {
        const CliResult r = parseCliOptions(
            {QStringLiteral("fileserver"), QStringLiteral("--ftp-host"),
             QStringLiteral("127.0.0.1"), QStringLiteral("--ftp-upload"),
             QStringLiteral("a.bin=b/c.bin"), QStringLiteral("--ftp-download"),
             QStringLiteral("x.bin")});
        CHECK(r.status == CliStatus::Ok);
        CHECK(r.options.hasFtpTasks());
        CHECK(!r.options.hasProtocolTasks());
        CHECK(r.options.ftpUploadSpecs
              == QStringList{QStringLiteral("a.bin=b/c.bin")});
        CHECK(r.options.ftpDownloadSpecs == QStringList{QStringLiteral("x.bin")});
        CHECK(r.options.ftpHost == QStringLiteral("127.0.0.1"));
    }

    {
        // 自定义用户名且未给密码：默认空密码
        const CliResult r = parseCliOptions(
            {QStringLiteral("fileserver"), QStringLiteral("--ftp-host"), QStringLiteral("h"),
             QStringLiteral("--ftp-user"), QStringLiteral("bob"),
             QStringLiteral("--ftp-upload"), QStringLiteral("a")});
        CHECK(r.status == CliStatus::Ok);
        CHECK(r.options.ftpUser == QStringLiteral("bob"));
        CHECK(r.options.ftpPassword.isEmpty());
    }

    {
        const CliResult r = parseCliOptions(
            {QStringLiteral("fileserver"), QStringLiteral("--ftp-host"), QStringLiteral("h"),
             QStringLiteral("--ftp-user"), QStringLiteral("bob"),
             QStringLiteral("--ftp-password"), QStringLiteral("secret"),
             QStringLiteral("--ftp-upload"), QStringLiteral("a")});
        CHECK(r.status == CliStatus::Ok);
        CHECK(r.options.ftpPassword == QStringLiteral("secret"));
    }

    {
        // 缺少 --ftp-host
        const CliResult r = parseCliOptions(
            {QStringLiteral("fileserver"), QStringLiteral("--ftp-upload"), QStringLiteral("a")});
        CHECK(r.status == CliStatus::Error);
        CHECK_MSG(r.error.contains(QStringLiteral("--ftp-host")), r.error);
    }

    {
        // --op 与 FTP 任务互斥
        const CliResult r = parseCliOptions(
            {QStringLiteral("fileserver"), QStringLiteral("--ftp-host"), QStringLiteral("h"),
             QStringLiteral("--ftp-upload"), QStringLiteral("a"), QStringLiteral("--op"),
             QStringLiteral("send"), QStringLiteral("--source"), QStringLiteral("a"),
             QStringLiteral("--dest"), QStringLiteral("b")});
        CHECK(r.status == CliStatus::Error);
        CHECK_MSG(r.error.contains(QStringLiteral("--op")), r.error);
    }

    {
        // 端口/超时越界
        CHECK(parseCliOptions({QStringLiteral("fileserver"), QStringLiteral("--ftp-port"),
                               QStringLiteral("0")})
                  .status
              == CliStatus::Error);
        CHECK(parseCliOptions({QStringLiteral("fileserver"), QStringLiteral("--ftp-port"),
                               QStringLiteral("70000")})
                  .status
              == CliStatus::Error);
        CHECK(parseCliOptions({QStringLiteral("fileserver"), QStringLiteral("--ftp-timeout"),
                               QStringLiteral("0")})
                  .status
              == CliStatus::Error);
        CHECK(parseCliOptions({QStringLiteral("fileserver"), QStringLiteral("--ftp-timeout"),
                               QStringLiteral("3601")})
                  .status
              == CliStatus::Error);
    }

    {
        // 空用户名
        const CliResult r = parseCliOptions(
            {QStringLiteral("fileserver"), QStringLiteral("--ftp-host"), QStringLiteral("h"),
             QStringLiteral("--ftp-user"), QString(), QStringLiteral("--ftp-upload"),
             QStringLiteral("a")});
        CHECK(r.status == CliStatus::Error);
        CHECK_MSG(r.error.contains(QStringLiteral("--ftp-user")), r.error);
    }

    {
        const CliResult r =
            parseCliOptions({QStringLiteral("fileserver"), QStringLiteral("--help")});
        CHECK(r.status == CliStatus::Help);
        CHECK(r.helpText.contains(QStringLiteral("--ftp-upload")));
        CHECK(r.helpText.contains(QStringLiteral("--ftp-download")));
        CHECK(r.helpText.contains(QStringLiteral("--ftp-host")));
        CHECK(r.helpText.contains(QStringLiteral("--ftp-password")));
        CHECK(r.helpText.contains(QStringLiteral("--ftp-timeout")));
    }

    // ---------- FTP 清单文件解析（readSpecList 通过 CLI 参数间接覆盖） ----------
    {
        QTemporaryDir dir;
        CHECK(dir.isValid());
        const QString manifest = dir.filePath(QStringLiteral("dl-list.txt"));

        // 清单含 BOM、# 注释、空行、显式本地路径、默认本地名
        QByteArray content = "\xEF\xBB\xBF"  // UTF-8 BOM
                             "# 下载清单测试\r\n"
                             "\r\n"
                             "/remote/a.bin=/local/a.bin\r\n"
                             "# comment only\r\n"
                             "/remote/b.bin\r\n"
                             "\n"
                             "/remote/sub/c.bin=D:\\\\foo\\\\c.bin\n";
        CHECK(writeFile(manifest, content));

        const CliResult r = parseCliOptions(
            {QStringLiteral("fileserver"), QStringLiteral("--ftp-host"), QStringLiteral("h"),
             QStringLiteral("--ftp-download-list"), manifest});
        CHECK(r.status == CliStatus::Ok);
        CHECK(r.options.ftpDownloadSpecs.size() == 3);
        CHECK(r.options.ftpDownloadSpecs.at(0) == QStringLiteral("/remote/a.bin=/local/a.bin"));
        CHECK(r.options.ftpDownloadSpecs.at(1) == QStringLiteral("/remote/b.bin"));
        CHECK(r.options.ftpDownloadSpecs.at(2)
              == QStringLiteral("/remote/sub/c.bin=D:\\\\foo\\\\c.bin"));
    }

    {
        // --ftp-upload-list 不存在 → 退出码 1
        const CliResult r = parseCliOptions(
            {QStringLiteral("fileserver"), QStringLiteral("--ftp-host"), QStringLiteral("h"),
             QStringLiteral("--ftp-upload-list"), QStringLiteral("nope.txt")});
        CHECK(r.status == CliStatus::Error);
        CHECK_MSG(r.error.contains(QStringLiteral("清单")), r.error);
    }

    {
        // --ftp-download-list 不存在 → 退出码 1
        const CliResult r = parseCliOptions(
            {QStringLiteral("fileserver"), QStringLiteral("--ftp-host"), QStringLiteral("h"),
             QStringLiteral("--ftp-download-list"), QStringLiteral("nope-dl.txt")});
        CHECK(r.status == CliStatus::Error);
        CHECK_MSG(r.error.contains(QStringLiteral("清单")), r.error);
    }

    {
        QTemporaryDir dir;
        CHECK(dir.isValid());

        // 多个 --ftp-download-list 合并
        const QString m1 = dir.filePath(QStringLiteral("m1.txt"));
        const QString m2 = dir.filePath(QStringLiteral("m2.txt"));
        CHECK(writeFile(m1, "/only-a\n/only-b\n"));
        CHECK(writeFile(m2, "/merged-c\n"));

        const CliResult r = parseCliOptions(
            {QStringLiteral("fileserver"), QStringLiteral("--ftp-host"), QStringLiteral("h"),
             QStringLiteral("--ftp-download-list"), m1, QStringLiteral("--ftp-download-list"),
             m2});
        CHECK(r.status == CliStatus::Ok);
        CHECK(r.options.ftpDownloadSpecs.size() == 3);
        CHECK(r.options.ftpDownloadSpecs.at(0) == QStringLiteral("/only-a"));
        CHECK(r.options.ftpDownloadSpecs.at(1) == QStringLiteral("/only-b"));
        CHECK(r.options.ftpDownloadSpecs.at(2) == QStringLiteral("/merged-c"));
    }

    {
        QTemporaryDir dir;
        CHECK(dir.isValid());

        // --ftp-download 直接指定 + --ftp-download-list 混用 → 合并
        // 注意：parser.values(ftpDownloadOpt) 先收集所有 --ftp-download，
        // 然后 for 循环遍历 --ftp-download-list 追加 → 清单整体排在直接指定之后
        const QString manifest = dir.filePath(QStringLiteral("m.txt"));
        CHECK(writeFile(manifest, "/from-list\n/from-list-2\n"));

        const CliResult r = parseCliOptions(
            {QStringLiteral("fileserver"), QStringLiteral("--ftp-host"), QStringLiteral("h"),
             QStringLiteral("--ftp-download"), QStringLiteral("/direct-a"),
             QStringLiteral("--ftp-download-list"), manifest,
             QStringLiteral("--ftp-download"), QStringLiteral("/direct-b")});
        CHECK(r.status == CliStatus::Ok);
        CHECK(r.options.ftpDownloadSpecs.size() == 4);
        // 所有 --ftp-download 先按命令行顺序（direct-a, direct-b），清单整体追加在后
        CHECK(r.options.ftpDownloadSpecs.at(0) == QStringLiteral("/direct-a"));
        CHECK(r.options.ftpDownloadSpecs.at(1) == QStringLiteral("/direct-b"));
        CHECK(r.options.ftpDownloadSpecs.at(2) == QStringLiteral("/from-list"));
        CHECK(r.options.ftpDownloadSpecs.at(3) == QStringLiteral("/from-list-2"));
    }
}

// ---------------------------------------------------------------------------
// FtpClient：连接与登录
// ---------------------------------------------------------------------------

void testOpen()
{
    section(QStringLiteral("FtpClient open/login"));

    {
        FakeFtpServer server;
        server.start();
        FtpClient client(makeConfig(server.port()));
        QString code;
        QString message;
        CHECK_MSG(client.open(&code, &message), code + QStringLiteral(" ") + message);
        CHECK(code.isEmpty());
        const QStringList cmds = server.commands();
        CHECK(cmds.contains(QStringLiteral("USER anonymous")));
        CHECK(cmds.contains(QStringLiteral("PASS anonymous")));
        CHECK(cmds.contains(QStringLiteral("TYPE I")));
        client.close();
        server.stop();
    }

    {
        FakeFtpServer::Options options;
        options.rejectLogin = true;
        FakeFtpServer server(options);
        server.start();
        FtpClient client(makeConfig(server.port()));
        QString code;
        QString message;
        CHECK(!client.open(&code, &message));
        CHECK_MSG(code == QStringLiteral("unauthorized"), code);
        server.stop();
    }

    {
        FakeFtpServer::Options options;
        options.requiredPassword = QStringLiteral("secret");
        FakeFtpServer server(options);
        server.start();
        FtpClient client(makeConfig(server.port()));
        QString code;
        QString message;
        CHECK(!client.open(&code, &message));
        CHECK_MSG(code == QStringLiteral("unauthorized"), code);
        server.stop();
    }

    {
        FakeFtpServer server;
        server.start();
        const quint16 port = server.port();
        server.stop();
        FtpClient client(makeConfig(port, 2));
        QString code;
        QString message;
        CHECK(!client.open(&code, &message));
        CHECK_MSG(code == QStringLiteral("network"), code);
    }

    {
        // 打开前已取消：直接 aborted，不做任何连接
        FtpClient client(makeConfig(1, 2), FtpClient::ThrottleFn(), FtpClient::ProgressFn(),
                         []() { return true; });
        QString code;
        QString message;
        CHECK(!client.open(&code, &message));
        CHECK_MSG(code == QStringLiteral("aborted"), code);
    }
}

// ---------------------------------------------------------------------------
// FtpClient：SIZE / MDTM
// ---------------------------------------------------------------------------

void testRemoteInfo()
{
    section(QStringLiteral("FtpClient SIZE/MDTM"));

    FakeFtpServer server;
    server.setFile(QStringLiteral("/data/a.bin"), makePayload(1234));
    server.start();

    FtpClient client(makeConfig(server.port()));
    QString code;
    QString message;
    CHECK_MSG(client.open(&code, &message), code + QStringLiteral(" ") + message);

    qint64 size = -1;
    bool exists = false;
    CHECK(client.remoteSize(QStringLiteral("/data/a.bin"), &size, &exists, &code, &message));
    CHECK(exists);
    CHECK(size == 1234);

    size = -1;
    exists = true;
    CHECK(client.remoteSize(QStringLiteral("/data/missing.bin"), &size, &exists, &code,
                            &message));
    CHECK(!exists);
    CHECK(size == -1);

    qint64 mtimeMs = 0;
    CHECK(client.remoteMtime(QStringLiteral("/data/a.bin"), &mtimeMs, &message));
    const QDateTime expected(QDate(2024, 1, 2), QTime(3, 4, 5), Qt::UTC);
    CHECK(mtimeMs == expected.toMSecsSinceEpoch());

    client.close();
    server.stop();

    {
        FakeFtpServer::Options options;
        options.mdtmEnabled = false;
        FakeFtpServer noMdtm(options);
        noMdtm.setFile(QStringLiteral("/data/a.bin"), QByteArrayLiteral("x"));
        noMdtm.start();
        FtpClient c2(makeConfig(noMdtm.port()));
        QString c2code;
        QString c2message;
        CHECK_MSG(c2.open(&c2code, &c2message), c2code + QStringLiteral(" ") + c2message);
        qint64 value = 0;
        CHECK(!c2.remoteMtime(QStringLiteral("/data/a.bin"), &value, &c2message));
        c2.close();
        noMdtm.stop();
    }
}

// ---------------------------------------------------------------------------
// FtpClient：上传
// ---------------------------------------------------------------------------

void testUpload()
{
    section(QStringLiteral("FtpClient upload"));

    QTemporaryDir dir;
    CHECK(dir.isValid());
    const QByteArray payload = makePayload(150000);
    const QString localPath = dir.filePath(QStringLiteral("up.bin"));
    CHECK(writeFile(localPath, payload));

    {
        FakeFtpServer server;
        server.start();

        qint64 throttled = 0;
        int progressCalls = 0;
        qint64 lastDone = -1;
        qint64 lastTotal = -1;
        FtpClient client(
            makeConfig(server.port()), [&](qint64 bytes) { throttled += bytes; },
            [&](qint64 done, qint64 total) {
                ++progressCalls;
                lastDone = done;
                lastTotal = total;
                return true;
            });

        QString code;
        QString message;
        CHECK_MSG(client.open(&code, &message), code + QStringLiteral(" ") + message);

        qint64 sentBytes = -1;
        const bool ok = client.upload(localPath, QStringLiteral("/upload/up.bin"), 0, &code,
                                      &message, &sentBytes);
        CHECK_MSG(ok, code + QStringLiteral(" ") + message);
        CHECK(sentBytes == payload.size());
        CHECK_MSG(server.fileBytes(QStringLiteral("/upload/up.bin")) == payload,
                  QStringLiteral("远端内容不一致"));
        CHECK(throttled == payload.size());
        CHECK(progressCalls > 0);
        CHECK(lastDone == payload.size());
        CHECK(lastTotal == payload.size());
        CHECK(client.lastPassiveMode() == QStringLiteral("EPSV"));

        client.close();
        server.stop();
    }

    {
        // 空文件
        const QString emptyPath = dir.filePath(QStringLiteral("empty.bin"));
        CHECK(writeFile(emptyPath, QByteArray()));

        FakeFtpServer server;
        server.start();
        int progressCalls = 0;
        FtpClient client(makeConfig(server.port()), FtpClient::ThrottleFn(),
                         [&](qint64, qint64) {
                             ++progressCalls;
                             return true;
                         });
        QString code;
        QString message;
        CHECK_MSG(client.open(&code, &message), code + QStringLiteral(" ") + message);
        qint64 sentBytes = -1;
        CHECK_MSG(client.upload(emptyPath, QStringLiteral("/upload/empty.bin"), 0, &code,
                                &message, &sentBytes),
                  code + QStringLiteral(" ") + message);
        CHECK(sentBytes == 0);
        CHECK(progressCalls == 0);
        CHECK(server.fileBytes(QStringLiteral("/upload/empty.bin")).isEmpty());
        client.close();
        server.stop();
    }

    {
        // REST 续传上传：只发送 offset 之后的内容
        const QByteArray resumed = makePayload(100000);
        const QString path = dir.filePath(QStringLiteral("resume.bin"));
        CHECK(writeFile(path, resumed));

        FakeFtpServer server;
        server.setFile(QStringLiteral("/upload/resume.bin"), resumed.left(40000));
        server.start();
        FtpClient client(makeConfig(server.port()));
        QString code;
        QString message;
        CHECK_MSG(client.open(&code, &message), code + QStringLiteral(" ") + message);
        qint64 sentBytes = -1;
        CHECK_MSG(client.upload(path, QStringLiteral("/upload/resume.bin"), 40000, &code,
                                &message, &sentBytes),
                  code + QStringLiteral(" ") + message);
        CHECK(sentBytes == resumed.size() - 40000);
        CHECK(server.restOffsets() == QList<qint64>{40000});
        CHECK_MSG(server.fileBytes(QStringLiteral("/upload/resume.bin")) == resumed,
                  QStringLiteral("续传拼接后内容不一致"));
        client.close();
        server.stop();
    }

    {
        // 服务器不支持 REST：退回整文件重传
        FakeFtpServer::Options options;
        options.restEnabled = false;
        FakeFtpServer server(options);
        server.start();
        FtpClient client(makeConfig(server.port()));
        QString code;
        QString message;
        CHECK_MSG(client.open(&code, &message), code + QStringLiteral(" ") + message);
        qint64 sentBytes = -1;
        const QByteArray payload2 = makePayload(50000);
        const QString path = dir.filePath(QStringLiteral("fallback.bin"));
        CHECK(writeFile(path, payload2));
        CHECK_MSG(client.upload(path, QStringLiteral("/upload/fallback.bin"), 20000, &code,
                                &message, &sentBytes),
                  code + QStringLiteral(" ") + message);
        CHECK(sentBytes == payload2.size());
        CHECK(server.restOffsets().isEmpty());
        CHECK(server.fileBytes(QStringLiteral("/upload/fallback.bin")) == payload2);
        client.close();
        server.stop();
    }

    {
        // 本地文件不存在
        FtpClient client(makeConfig(1));
        QString code;
        QString message;
        qint64 sentBytes = -1;
        CHECK(!client.upload(dir.filePath(QStringLiteral("nope.bin")),
                            QStringLiteral("/upload/nope.bin"), 0, &code, &message,
                            &sentBytes));
        CHECK_MSG(code == QStringLiteral("local_error"), code);
    }

    {
        // 进度回调取消
        FakeFtpServer server;
        server.start();
        FtpClient client(makeConfig(server.port()), FtpClient::ThrottleFn(),
                         [](qint64, qint64) { return false; });
        QString code;
        QString message;
        CHECK_MSG(client.open(&code, &message), code + QStringLiteral(" ") + message);
        const QString path = dir.filePath(QStringLiteral("cancel.bin"));
        CHECK(writeFile(path, makePayload(5000)));
        qint64 sentBytes = -1;
        CHECK(!client.upload(path, QStringLiteral("/upload/cancel.bin"), 0, &code, &message,
                            &sentBytes));
        CHECK_MSG(code == QStringLiteral("aborted"), code);
        client.close();
        server.stop();
    }
}

// ---------------------------------------------------------------------------
// FtpClient：下载
// ---------------------------------------------------------------------------

void testDownload()
{
    section(QStringLiteral("FtpClient download"));

    QTemporaryDir dir;
    CHECK(dir.isValid());
    const QByteArray payload = makePayload(120000);
    const QString remote = QStringLiteral("/dl/data.bin");

    {
        FakeFtpServer server;
        server.setFile(remote, payload);
        server.start();
        FtpClient client(makeConfig(server.port()));
        QString code;
        QString message;
        CHECK_MSG(client.open(&code, &message), code + QStringLiteral(" ") + message);

        const QString partPath = dir.filePath(QStringLiteral("data.bin.part"));
        QFile part(partPath);
        CHECK(part.open(QIODevice::ReadWrite | QIODevice::Truncate));

        CHECK_MSG(client.download(remote, &part, 0, payload.size(), &code, &message),
                  code + QStringLiteral(" ") + message);
        part.close();
        CHECK_MSG(readFile(partPath) == payload, QStringLiteral("下载内容不一致"));
        CHECK(client.lastPassiveMode() == QStringLiteral("EPSV"));

        client.close();
        server.stop();
    }

    {
        // REST 续传下载：.part 已有前缀
        FakeFtpServer server;
        server.setFile(remote, payload);
        server.start();
        FtpClient client(makeConfig(server.port()));
        QString code;
        QString message;
        CHECK_MSG(client.open(&code, &message), code + QStringLiteral(" ") + message);

        const QString partPath = dir.filePath(QStringLiteral("resume.bin.part"));
        CHECK(writeFile(partPath, payload.left(30000)));
        QFile part(partPath);
        CHECK(part.open(QIODevice::ReadWrite));

        CHECK_MSG(client.download(remote, &part, 30000, payload.size(), &code, &message),
                  code + QStringLiteral(" ") + message);
        part.close();
        CHECK(server.restOffsets() == QList<qint64>{30000});
        CHECK_MSG(readFile(partPath) == payload, QStringLiteral("续传下载内容不一致"));

        client.close();
        server.stop();
    }

    {
        // 服务器禁用 EPSV：回退 PASV
        FakeFtpServer::Options options;
        options.epsvEnabled = false;
        FakeFtpServer server(options);
        server.setFile(remote, payload);
        server.start();
        FtpClient client(makeConfig(server.port()));
        QString code;
        QString message;
        CHECK_MSG(client.open(&code, &message), code + QStringLiteral(" ") + message);

        const QString partPath = dir.filePath(QStringLiteral("pasv.bin.part"));
        QFile part(partPath);
        CHECK(part.open(QIODevice::ReadWrite | QIODevice::Truncate));
        CHECK_MSG(client.download(remote, &part, 0, payload.size(), &code, &message),
                  code + QStringLiteral(" ") + message);
        part.close();
        CHECK(readFile(partPath) == payload);
        CHECK(client.lastPassiveMode() == QStringLiteral("PASV"));

        client.close();
        server.stop();
    }

    {
        // 远端不存在
        FakeFtpServer server;
        server.start();
        FtpClient client(makeConfig(server.port()));
        QString code;
        QString message;
        CHECK_MSG(client.open(&code, &message), code + QStringLiteral(" ") + message);

        const QString partPath = dir.filePath(QStringLiteral("missing.bin.part"));
        QFile part(partPath);
        CHECK(part.open(QIODevice::ReadWrite | QIODevice::Truncate));
        CHECK(!client.download(QStringLiteral("/dl/missing.bin"), &part, 0, 10, &code,
                               &message));
        CHECK_MSG(code == QStringLiteral("ftp_error"), code);
        part.close();

        client.close();
        server.stop();
    }

    {
        // 长度与预期不一致
        FakeFtpServer server;
        server.setFile(remote, payload);
        server.start();
        FtpClient client(makeConfig(server.port()));
        QString code;
        QString message;
        CHECK_MSG(client.open(&code, &message), code + QStringLiteral(" ") + message);

        const QString partPath = dir.filePath(QStringLiteral("mismatch.bin.part"));
        QFile part(partPath);
        CHECK(part.open(QIODevice::ReadWrite | QIODevice::Truncate));
        CHECK(!client.download(remote, &part, 0, payload.size() - 10, &code, &message));
        CHECK_MSG(code == QStringLiteral("network"), code);
        part.close();

        client.close();
        server.stop();
    }

    {
        // .part 未打开
        FtpClient client(makeConfig(1));
        QString code;
        QString message;
        QFile part;
        CHECK(!client.download(remote, &part, 0, 0, &code, &message));
        CHECK_MSG(code == QStringLiteral("local_error"), code);
    }
}

// ---------------------------------------------------------------------------
// P23：MLSD/LIST 解析、目录创建与删除
// ---------------------------------------------------------------------------

void testListDirAndDirs()
{
    section(QStringLiteral("FtpClient listDir/ensureDir/remove"));

    {
        FakeFtpServer::Options options;
        options.mlsdListing = QStringList{
            QStringLiteral("type=file;size=12;modify=20240102030405; a.txt"),
            QStringLiteral("type=dir;modify=20240102030405; sub"),
            QStringLiteral("type=cdir;modify=20240102030405; ."),
            QStringLiteral("type=pdir;modify=20240102030405; ..")};
        FakeFtpServer server(options);
        server.start();

        FtpClient client(makeConfig(server.port()));
        QString code;
        QString message;
        QVector<FtpEntry> entries;
        CHECK(client.open(&code, &message));
        CHECK_MSG(client.listDir(QStringLiteral("/"), &entries, &code, &message), code);
        CHECK_MSG(entries.size() == 2, QString::number(entries.size()));
        if (entries.size() == 2) {
            CHECK(entries.at(0).name == QStringLiteral("a.txt"));
            CHECK(!entries.at(0).isDir);
            CHECK(entries.at(0).size == 12);
            CHECK(entries.at(0).mtimeMs > 0);
            CHECK(entries.at(1).name == QStringLiteral("sub"));
            CHECK(entries.at(1).isDir);
        }
        client.close();
        server.stop();
    }

    {
        // MLSD 不被支持时回退 LIST，并同时解析 UNIX 与 DOS 两种格式
        FakeFtpServer::Options options;
        options.mlsdEnabled = false;
        options.listListing = QStringList{
            QStringLiteral("-rw-r--r-- 1 owner group 12 Jan 02 03:04 a.txt"),
            QStringLiteral("drwxr-xr-x 2 owner group 0 Jan 02 03:04 sub"),
            QStringLiteral("total 3"),
            QStringLiteral("01-02-24  03:04PM       <DIR>          win-dir"),
            QStringLiteral("01-02-24  03:04PM                1,024 win.bin")};
        FakeFtpServer server(options);
        server.start();

        FtpClient client(makeConfig(server.port()));
        QString code;
        QString message;
        QVector<FtpEntry> entries;
        CHECK(client.open(&code, &message));
        CHECK_MSG(client.listDir(QStringLiteral("/pub"), &entries, &code, &message), code);
        CHECK_MSG(entries.size() == 4, QString::number(entries.size()));
        if (entries.size() == 4) {
            CHECK(entries.at(0).name == QStringLiteral("a.txt"));
            CHECK(entries.at(0).size == 12);
            CHECK(entries.at(1).name == QStringLiteral("sub"));
            CHECK(entries.at(1).isDir);
            CHECK(entries.at(2).name == QStringLiteral("win-dir"));
            CHECK(entries.at(2).isDir);
            CHECK(entries.at(3).name == QStringLiteral("win.bin"));
            CHECK(entries.at(3).size == 1024);
        }
        CHECK(server.commands().contains(QStringLiteral("MLSD /pub")));
        CHECK(server.commands().contains(QStringLiteral("LIST /pub")));
        client.close();
        server.stop();
    }

    {
        // ensureDir 逐级 MKD；removeFile/removeDir 正常返回
        FakeFtpServer server;
        server.start();

        FtpClient client(makeConfig(server.port()));
        QString code;
        QString message;
        CHECK(client.open(&code, &message));
        CHECK_MSG(client.ensureDir(QStringLiteral("/a/b/c/"), &code, &message), code);
        const QStringList cmds = server.commands();
        CHECK(cmds.contains(QStringLiteral("MKD /a")));
        CHECK(cmds.contains(QStringLiteral("MKD /a/b")));
        CHECK(cmds.contains(QStringLiteral("MKD /a/b/c")));

        bool removed = false;
        CHECK(client.removeFile(QStringLiteral("/a/b/c/x.bin"), &removed, &code, &message));
        CHECK(removed);
        CHECK(client.removeDir(QStringLiteral("/a/b/c"), &removed, &code, &message));
        CHECK(removed);
        client.close();
        server.stop();
    }
}

// ---------------------------------------------------------------------------
// 被动模式健壮性：EPSV 429 重试、connectToHost 被拒换端口、全部耗尽
// ---------------------------------------------------------------------------

void testPassiveRetry()
{
    section(QStringLiteral("FtpClient passive-mode retry"));

    QTemporaryDir dir;
    CHECK(dir.isValid());
    const QByteArray payload = makePayload(8192);
    const QString localPath = dir.filePath(QStringLiteral("retry.bin"));
    CHECK(writeFile(localPath, payload));

    {
        // --- T1: EPSV 429 一次，短等 200ms 后再 EPSV → 229 成功 ---
        FakeFtpServer::Options opt;
        opt.epsv429Once = 1;
        FakeFtpServer server(opt);
        server.start();
        FtpClient client(makeConfig(server.port()));
        QString code, message;
        CHECK_MSG(client.open(&code, &message), code + " " + message);
        qint64 sent = -1;
        CHECK_MSG(client.upload(localPath, "/r1.bin", 0, &code, &message, &sent),
                  code + " " + message);
        CHECK(sent == payload.size());
        CHECK(server.epsvCount() == 2);  // 内层 EPSV 循环重试 1 次
        CHECK(server.pasvCount() == 0);  // 没走到 PASV
        CHECK(client.lastPassiveMode() == QStringLiteral("EPSV"));
        client.close();
        server.stop();
    }

    {
        // --- T2: EPSV 429 两次（内层循环耗尽）→ 回退 PASV 成功 ---
        FakeFtpServer::Options opt;
        opt.epsv429Once = 2;  // 前 2 次 EPSV 都 429，内层尝试 2 次耗尽
        FakeFtpServer server(opt);
        server.start();
        FtpClient client(makeConfig(server.port()));
        QString code, message;
        CHECK_MSG(client.open(&code, &message), code + " " + message);
        qint64 sent = -1;
        CHECK_MSG(client.upload(localPath, "/r2.bin", 0, &code, &message, &sent),
                  code + " " + message);
        CHECK(sent == payload.size());
        CHECK(server.epsvCount() == 2);  // 内层循环 2 次
        CHECK(server.pasvCount() == 1);   // 回退 PASV
        CHECK(client.lastPassiveMode() == QStringLiteral("PASV"));
        client.close();
        server.stop();
    }

    {
        // --- T3: EPSV 被拒（500）+ PASV 也连续失败 → 外层重试 2 次都耗尽 → ftp_error ---
        FakeFtpServer::Options opt;
        opt.epsvEnabled = false;  // EPSV → 500
        opt.pasvFailOnce = 2;     // 前 2 次 PASV → 500（外层 dataAttempt=1 和 2 各一次）
        FakeFtpServer server(opt);
        server.start();
        FtpClient client(makeConfig(server.port()));
        QString code, message;
        CHECK_MSG(client.open(&code, &message), code + " " + message);
        qint64 sent = -1;
        CHECK(!client.upload(localPath, "/r3.bin", 0, &code, &message, &sent));
        // PASV 应答非 227 时，外层两次 dataAttempt 都耗尽 → setError "ftp_error"
        CHECK_MSG(code == QStringLiteral("ftp_error"), code);
        // trail 消息里要能看到经历了什么
        CHECK_MSG(message.contains(QStringLiteral("PASV")), message);
        client.close();
        server.stop();
    }

    {
        // --- T4: EPSV 229 后立即 close listen → connectToHost 被拒 → 外层重试第二次成功 ---
        // closeListenAfterEpsv=1：只有第一次 EPSV 后 close，第二次不 close
        FakeFtpServer::Options opt;
        opt.closeListenAfterEpsv = 1;
        FakeFtpServer server(opt);
        server.start();
        FtpClient client(makeConfig(server.port()));
        QString code, message;
        CHECK_MSG(client.open(&code, &message), code + " " + message);
        qint64 sent = -1;
        CHECK_MSG(client.upload(localPath, "/r4.bin", 0, &code, &message, &sent),
                  code + " " + message);
        CHECK(sent == payload.size());
        // 外层 dataAttempt=1：EPSV→229(close)→connect 失败；dataAttempt=2：EPSV→229→connect 成功
        CHECK(server.epsvCount() == 2);
        CHECK(server.pasvCount() == 0);
        CHECK(client.lastPassiveMode() == QStringLiteral("EPSV"));
        client.close();
        server.stop();
    }

    {
        // --- T5: PASV 返回 227 后每次都 close listen → 外层两次 connectToHost 都被拒 → network ---
        FakeFtpServer::Options opt;
        opt.closeListenAfterPasv = 2;  // 前 2 次 PASV 都 close
        opt.epsvEnabled = false;       // EPSV → 500，直接走 PASV
        FakeFtpServer server(opt);
        server.start();
        FtpClient client(makeConfig(server.port()));
        QString code, message;
        CHECK_MSG(client.open(&code, &message), code + " " + message);
        qint64 sent = -1;
        CHECK(!client.upload(localPath, "/r5.bin", 0, &code, &message, &sent));
        CHECK_MSG(code == QStringLiteral("network"), code);
        client.close();
        server.stop();
    }

    {
        // --- T6: 同一连接连续两次被动传输都成功（EPSV 每次都重新协商）---
        FakeFtpServer server;
        server.start();
        FtpClient client(makeConfig(server.port()));
        QString code, message;
        CHECK_MSG(client.open(&code, &message), code + " " + message);

        // 第一次上传
        qint64 sent1 = -1;
        CHECK_MSG(client.upload(localPath, "/first.bin", 0, &code, &message, &sent1),
                  code + " " + message);
        CHECK(sent1 == payload.size());
        const int epsvAfterFirst = server.epsvCount();
        CHECK(epsvAfterFirst >= 1);

        // 第二次上传：同一控制连接，应该再次 EPSV（不是复用旧的 data port）
        qint64 sent2 = -1;
        CHECK_MSG(client.upload(localPath, "/second.bin", 0, &code, &message, &sent2),
                  code + " " + message);
        CHECK(sent2 == payload.size());
        CHECK(server.epsvCount() >= epsvAfterFirst + 1);

        client.close();
        server.stop();
    }
}

} // namespace

int main(int argc, char *argv[])
{
    QCoreApplication app(argc, argv);

    testCli();
    testOpen();
    testRemoteInfo();
    testUpload();
    testDownload();
    testListDirAndDirs();
    testPassiveRetry();

    QTextStream(stdout) << "\nP22 SELFTEST: " << (g_checks - g_failures) << " passed, "
                        << g_failures << " failed, " << g_checks << " checks\n";
    return g_failures == 0 ? 0 : 1;
}
