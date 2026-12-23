#include "servercore.h"

#include "filelockregistry.h"
#include "inbound_session.h"
#include "log.h"
#include "protocol.h"

#include <QHostAddress>
#include <QTcpSocket>
#include <QThreadPool>

ServerCore::ServerCore(const ServerConfig &config, FileLockRegistry *locks, QObject *parent)
    : QTcpServer(parent), m_config(config), m_locks(locks)
{
    m_activeInbound.storeRelaxed(0);
    m_shutdown.storeRelaxed(0);
    m_stats.reset();
}

ServerCore::~ServerCore()
{
    stop();
    delete m_inboundPool;
    m_inboundPool = nullptr;
}

bool ServerCore::start(QString *error)
{
    if (m_listening)
        return true;

    QHostAddress address;
    const QString text = m_config.listenAddress.trimmed();
    if (text.isEmpty() || text == QLatin1String("0.0.0.0") || text == QLatin1String("*")) {
        address = QHostAddress::AnyIPv4;
    } else if (text == QLatin1String("::")) {
        address = QHostAddress::AnyIPv6;
    } else if (!address.setAddress(text)) {
        if (error)
            *error = QStringLiteral("监听地址非法：%1").arg(text);
        return false;
    }

    m_inboundPool = new QThreadPool;
    m_inboundPool->setMaxThreadCount(m_config.maxInbound);
    m_inboundPool->setExpiryTimeout(30000);

    setMaxPendingConnections(128);

    if (!listen(address, m_config.listenPort)) {
        if (error)
            *error = QStringLiteral("无法监听 %1:%2（%3）")
                         .arg(text)
                         .arg(m_config.listenPort)
                         .arg(errorString());
        return false;
    }

    m_listening = true;
    return true;
}

void ServerCore::stop()
{
    if (m_shutdown.fetchAndAddOrdered(1) > 0)
        return;

    m_listening = false;
    close();

    if (m_inboundPool)
        m_inboundPool->waitForDone(qMax(0, m_config.drainSecs) * 1000);
}

int ServerCore::activeInbound() const
{
    return m_activeInbound.loadAcquire();
}

QString ServerCore::listenDescription() const
{
    return QStringLiteral("%1:%2").arg(m_config.listenAddress).arg(m_config.listenPort);
}

void ServerCore::incomingConnection(qintptr socketDescriptor)
{
    if (m_shutdown.loadAcquire() != 0) {
        QTcpSocket socket;
        if (socket.setSocketDescriptor(socketDescriptor))
            socket.abort();
        return;
    }

    if (m_activeInbound.loadAcquire() >= m_config.maxInbound) {
        rejectConnection(socketDescriptor);
        return;
    }

    m_activeInbound.fetchAndAddOrdered(1);
    auto *session = new InboundSession(socketDescriptor, m_config, m_locks, &m_stats,
                                       &m_activeInbound, &m_shutdown);
    m_inboundPool->start(session);
}

void ServerCore::rejectConnection(qintptr socketDescriptor)
{
    QTcpSocket socket;
    if (!socket.setSocketDescriptor(socketDescriptor)) {
        Log::warn(Log::listenerScope(),
                  QStringLiteral("拒绝连接失败：无法接管 socket 描述符"));
        return;
    }

    const QString peer = QStringLiteral("%1:%2")
                             .arg(socket.peerAddress().toString())
                             .arg(socket.peerPort());
    socket.write(Protocol::encode(Protocol::errorMessage(
        QString(), QString::fromLatin1(Protocol::ErrorCode::kBusy),
        QStringLiteral("入站会话已满"), true)));
    socket.waitForBytesWritten(200);
    socket.abort();

    Log::info(Log::listenerScope(),
              QStringLiteral("拒绝连接 %1：入站已满（%2/%3）code=busy")
                  .arg(peer)
                  .arg(m_activeInbound.loadAcquire())
                  .arg(m_config.maxInbound));
}
