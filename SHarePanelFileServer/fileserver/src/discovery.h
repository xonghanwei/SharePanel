#pragma once

#include <QHostAddress>
#include <QMutex>
#include <QString>
#include <QStringList>
#include <QThread>
#include <QVector>

struct PeerInfo {
    QString sn;   ///< 节点唯一标识（FS-yyyyMMdd-XXXXXX）；老版本节点可能为空
    QString id;
    QString name;
    QString ip;
    quint16 protoPort = 9600;
    quint16 httpPort = 9601;
    quint16 discPort = 9610;  ///< 对端发现端口（用于生成新的种子地址）
    qint64 startedMs = 0;     ///< 对端进程启动时间（接替排序的次级依据）
    qint64 joinedMs = 0;      ///< 对端加入集群的时间（接替排序的首要依据）
    qint64 lastSeenMs = 0;
    bool seed = false;
    bool online = false;
};

/**
 * 终端自动发现：UDP 广播 + 种子节点单播心跳。
 *
 *   - 每 2 秒向 255.255.255.255:<port> 广播一条 JSON 心跳；
 *   - 同时向配置里的种子节点单播同一份心跳，用于跨网段；
 *   - 监听同一端口，收到其它节点心跳后登记/刷新在线列表；
 *   - 8 秒无心跳标记离线，5 分钟无心跳移出列表。
 *
 * 全部逻辑跑在独立线程的事件循环里，不依赖主线程 Qt 循环
 * （安卓切到浏览器后主循环可能被暂停）。
 */
class Discovery : public QThread
{
    Q_OBJECT
public:
    Discovery(const QString &nodeId, const QString &nodeSn, const QString &nodeName,
              quint16 protoPort, quint16 httpPort, quint16 discoveryPort,
              const QStringList &seeds, qint64 joinedMs, QObject *parent = nullptr);
    ~Discovery() override;

    void stop();

    QVector<PeerInfo> peers() const;
    QStringList seeds() const;
    /** 整体替换种子列表（种子自动替换后调用，下一条心跳即生效） */
    void setSeeds(const QStringList &seeds);
    quint16 discoveryPort() const { return m_port; }
    QString localAddress() const;
    /** 本机进程启动时间 / 首次加入集群时间（毫秒时间戳），随心跳广播给其它节点 */
    qint64 startedMs() const { return m_startedMs; }
    qint64 joinedMs() const { return m_joinedMs; }

    /** 节点改名后同步到心跳报文（下一条广播即生效，无需重启） */
    void setNodeName(const QString &name);
    QString nodeName() const;

    void addSeed(const QString &spec);
    void removeSeed(const QString &spec);

    static QString normalizeSeed(const QString &spec, quint16 defaultPort);
    /**
     * 判断种子地址是否指向该终端：host 必须相同；
     * 种子显式带端口时还要求与对端发现端口一致（同机多实例时靠端口区分）。
     */
    static bool seedMatchesPeer(const QString &seed, const PeerInfo &peer, quint16 defaultPort);

protected:
    void run() override;

private:
    QByteArray beaconPayload() const;
    void sendBeacon(void *socketPtr);
    /** 每个在线网卡的广播地址：多网卡（如 eth0 + 热点 wlan0）时逐网卡广播 */
    QList<QHostAddress> broadcastAddresses() const;
    void readPending(void *socketPtr);
    void remember(const QString &id, const QString &sn, const QString &name, const QString &ip,
                  quint16 protoPort, quint16 httpPort, quint16 discPort, qint64 startedMs,
                  qint64 joinedMs, bool seed);
    void prune();

    const QString m_nodeId;
    const QString m_nodeSn;
    const quint16 m_protoPort;
    const quint16 m_httpPort;
    const quint16 m_port;
    const qint64 m_startedMs;
    const qint64 m_joinedMs;

    mutable QMutex m_mutex;
    QString m_nodeName;
    QStringList m_seeds;
    QVector<PeerInfo> m_peers;
    QString m_localAddress;
    /** 本机全部 IPv4 地址（含回环）：用于区分单播心跳与广播，避免互相回包成环 */
    QVector<QHostAddress> m_localAddresses;
};
