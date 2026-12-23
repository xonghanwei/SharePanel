#include "seedmaintainer.h"

#include "discovery.h"
#include "log.h"
#include "nodeconfig.h"

#include <QDateTime>
#include <QJsonArray>
#include <QJsonDocument>
#include <QTcpSocket>
#include <QTimer>

#include <algorithm>
#include <limits>

namespace {

constexpr int kHttpTimeoutMs = 2000;
constexpr int kPeriodicOfflineSecs = 20;
constexpr int kForceOfflineSecs = 8;

QString stamp(qint64 ms)
{
    if (ms <= 0)
        return QStringLiteral("未知");
    return QDateTime::fromMSecsSinceEpoch(ms).toString(QStringLiteral("yyyy-MM-dd HH:mm:ss"));
}

QString peerLabel(const PeerInfo &peer)
{
    const QString name = peer.name.isEmpty() ? peer.id.left(8) : peer.name;
    return peer.sn.isEmpty() ? name : QStringLiteral("%1(%2)").arg(name, peer.sn);
}

/** 阻塞式 HTTP + JSON（局域网内超时设短，避免拖慢维护线程） */
bool httpJson(const QByteArray &method, const QString &ip, quint16 port, const QByteArray &path,
              const QByteArray &payload, QJsonObject *out, QString *error)
{
    if (port == 0) {
        *error = QStringLiteral("对端未开启网页端口");
        return false;
    }
    QTcpSocket socket;
    socket.connectToHost(ip, port);
    if (!socket.waitForConnected(kHttpTimeoutMs)) {
        *error = QStringLiteral("连接 %1:%2 失败：%3").arg(ip).arg(port).arg(socket.errorString());
        return false;
    }

    QByteArray request;
    request += method + ' ' + path + " HTTP/1.1\r\n";
    request += "Host: " + ip.toUtf8() + ':' + QByteArray::number(port) + "\r\n";
    request += "Connection: close\r\n";
    if (method == QByteArrayLiteral("POST")) {
        request += "Content-Type: application/json\r\n";
        request += "Content-Length: " + QByteArray::number(payload.size()) + "\r\n";
    }
    request += "\r\n";
    request += payload;
    socket.write(request);
    socket.waitForBytesWritten(kHttpTimeoutMs);

    QByteArray data;
    while (socket.state() == QAbstractSocket::ConnectedState) {
        if (!socket.waitForReadyRead(kHttpTimeoutMs))
            break;
        data += socket.readAll();
        if (data.size() > 1024 * 1024)
            break;
    }
    data += socket.readAll();

    const int split = data.indexOf("\r\n\r\n");
    if (split < 0) {
        *error = QStringLiteral("对端响应不完整");
        return false;
    }
    QJsonParseError parse{};
    const QJsonDocument doc = QJsonDocument::fromJson(data.mid(split + 4), &parse);
    if (parse.error != QJsonParseError::NoError || !doc.isObject()) {
        *error = QStringLiteral("对端返回的不是 JSON：%1").arg(parse.errorString());
        return false;
    }
    *out = doc.object();
    const QByteArray status = data.left(data.indexOf("\r\n"));
    if (!status.contains(" 200 ")) {
        *error = out->value(QStringLiteral("error"))
                     .toString(QStringLiteral("对端返回 %1").arg(QString::fromLatin1(status)));
        return false;
    }
    return true;
}

QByteArray objectBytes(const QJsonObject &object)
{
    return QJsonDocument(object).toJson(QJsonDocument::Compact);
}

} // namespace

SeedMaintainer::SeedMaintainer(NodeConfig *node, Discovery *discovery, int intervalMs,
                               QObject *parent)
    : QThread(parent), m_node(node), m_discovery(discovery), m_intervalMs(intervalMs)
{
}

SeedMaintainer::~SeedMaintainer()
{
    stop();
}

void SeedMaintainer::stop()
{
    m_stop.storeRelease(1);
    quit();
    wait(3000);
}

void SeedMaintainer::run()
{
    QTimer timer;
    // 接收者选在定时器自身：与发现线程一样，避免跨线程排队
    QObject::connect(&timer, &QTimer::timeout, &timer, [this]() {
        if (m_stop.loadAcquire())
            return;
        evaluate(false, kPeriodicOfflineSecs);
    });
    timer.start(qMax(1000, m_intervalMs));
    exec();
}

QJsonObject SeedMaintainer::evaluateOnce(bool force, int offlineSecs)
{
    QMutexLocker locker(&m_evalMutex);
    return evaluate(force, offlineSecs);
}

QJsonObject SeedMaintainer::evaluate(bool force, int offlineSecs)
{
    QJsonObject summary;
    summary.insert(QStringLiteral("ok"), true);
    summary.insert(QStringLiteral("changed"), false);
    if (!m_node || !m_discovery) {
        summary.insert(QStringLiteral("ok"), false);
        summary.insert(QStringLiteral("error"), QStringLiteral("终端发现未启用，无法维护种子节点"));
        return summary;
    }

    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    const int thresholdSecs = offlineSecs > 0 ? offlineSecs
                                              : (force ? kForceOfflineSecs : kPeriodicOfflineSecs);
    const qint64 offlineMs = static_cast<qint64>(thresholdSecs) * 1000;
    const QString selfSn = m_node->sn();
    const QString selfId = m_node->nodeId();

    QStringList seeds = m_node->seeds();
    qint64 version = m_node->seedVersion();
    QVector<PeerInfo> peers = m_discovery->peers();

    // 1) 逐个种子收集状态（含启动/加入时间戳），并挑出确实离线超时的
    QJsonArray seedStates;
    QStringList offlineSeeds;
    for (const QString &seed : seeds) {
        const PeerInfo *matched = nullptr;
        for (const PeerInfo &peer : peers) {
            if (Discovery::seedMatchesPeer(seed, peer, m_discovery->discoveryPort())) {
                matched = &peer;
                break;
            }
        }
        QJsonObject entry;
        entry.insert(QStringLiteral("address"), seed);
        if (!matched) {
            entry.insert(QStringLiteral("known"), false);
            entry.insert(QStringLiteral("online"), false);
            seedStates.append(entry);
            Log::debug(Log::listenerScope(),
                       QStringLiteral("种子检查：%1 暂无心跳记录（等待发现结果）").arg(seed));
            continue;
        }
        const bool stale = matched->lastSeenMs <= 0 || now - matched->lastSeenMs > offlineMs;
        entry.insert(QStringLiteral("known"), true);
        entry.insert(QStringLiteral("online"), !stale);
        entry.insert(QStringLiteral("sn"), matched->sn);
        entry.insert(QStringLiteral("name"), matched->name);
        entry.insert(QStringLiteral("joinedAt"), static_cast<double>(matched->joinedMs));
        entry.insert(QStringLiteral("startedAt"), static_cast<double>(matched->startedMs));
        entry.insert(QStringLiteral("lastSeenAt"), static_cast<double>(matched->lastSeenMs));
        seedStates.append(entry);
        if (stale)
            offlineSeeds.append(seed);
        else
            Log::debug(Log::listenerScope(),
                       QStringLiteral("种子检查：%1 可用（%2，加入 %3）")
                           .arg(seed, peerLabel(*matched), stamp(matched->joinedMs)));
    }
    summary.insert(QStringLiteral("seeds"), seedStates);
    summary.insert(QStringLiteral("thresholdSecs"), thresholdSecs);

    // 2) 候选池：在线、非种子、非本机、有 SN；按加入集群时间升序（未知排最后）
    auto isSeedAddress = [this, &seeds](const PeerInfo &peer) {
        for (const QString &seed : seeds) {
            if (Discovery::seedMatchesPeer(seed, peer, m_discovery->discoveryPort()))
                return true;
        }
        return false;
    };
    QVector<PeerInfo> candidates;
    for (const PeerInfo &peer : peers) {
        if (!peer.online || peer.id == selfId || peer.sn.isEmpty() || isSeedAddress(peer))
            continue;
        candidates.append(peer);
    }
    const qint64 unknown = std::numeric_limits<qint64>::max();
    std::sort(candidates.begin(), candidates.end(), [](const PeerInfo &a, const PeerInfo &b) {
        const qint64 aj = a.joinedMs > 0 ? a.joinedMs : unknown;
        const qint64 bj = b.joinedMs > 0 ? b.joinedMs : unknown;
        if (aj != bj)
            return aj < bj;
        const qint64 as = a.startedMs > 0 ? a.startedMs : unknown;
        const qint64 bs = b.startedMs > 0 ? b.startedMs : unknown;
        if (as != bs)
            return as < bs;
        return a.sn < b.sn;
    });

    QJsonArray candidateList;
    for (int i = 0; i < candidates.size(); ++i) {
        const PeerInfo &peer = candidates.at(i);
        QJsonObject entry;
        entry.insert(QStringLiteral("order"), i + 1);
        entry.insert(QStringLiteral("sn"), peer.sn);
        entry.insert(QStringLiteral("name"), peer.name);
        entry.insert(QStringLiteral("ip"), peer.ip);
        entry.insert(QStringLiteral("joinedAt"), static_cast<double>(peer.joinedMs));
        entry.insert(QStringLiteral("startedAt"), static_cast<double>(peer.startedMs));
        candidateList.append(entry);
    }
    summary.insert(QStringLiteral("candidates"), candidateList);

    QJsonArray replaced;
    QJsonArray skipped;
    QJsonArray synced;
    QJsonArray syncFailed;
    bool commitFailed = false;

    // 3) 逐个替换离线的种子：候选先探测可用性，不可用则顺延到排序里的下一个
    for (const QString &offline : offlineSeeds) {
        QString lastSeenText = QStringLiteral("未知");
        for (const PeerInfo &peer : peers) {
            if (Discovery::seedMatchesPeer(offline, peer, m_discovery->discoveryPort())) {
                lastSeenText = stamp(peer.lastSeenMs);
                break;
            }
        }

        bool replacedThis = false;
        while (!candidates.isEmpty()) {
            const PeerInfo candidate = candidates.takeFirst();
            const quint16 discPort =
                candidate.discPort > 0 ? candidate.discPort : m_discovery->discoveryPort();
            const QString address = QStringLiteral("%1:%2").arg(candidate.ip).arg(discPort);

            QString probeError;
            QJsonObject probe;
            if (!httpJson(QByteArrayLiteral("GET"), candidate.ip, candidate.httpPort,
                          QByteArrayLiteral("/api/state"), QByteArray(), &probe, &probeError)) {
                QJsonObject skip;
                skip.insert(QStringLiteral("sn"), candidate.sn);
                skip.insert(QStringLiteral("name"), candidate.name);
                skip.insert(QStringLiteral("joinedAt"), static_cast<double>(candidate.joinedMs));
                skip.insert(QStringLiteral("error"), probeError);
                skipped.append(skip);
                Log::warn(Log::listenerScope(),
                          QStringLiteral("种子替换：候选 %1（加入 %2）不可用：%3，顺延下一个")
                              .arg(peerLabel(candidate), stamp(candidate.joinedMs), probeError));
                continue;
            }

            QStringList nextSeeds;
            for (const QString &seed : seeds) {
                if (seed == offline)
                    nextSeeds.append(address);
                else if (!nextSeeds.contains(seed))
                    nextSeeds.append(seed);
            }
            if (!nextSeeds.contains(address))
                nextSeeds.append(address);

            const qint64 nextVersion = version + 1;
            QString commitError;
            if (!m_node->setSeeds(nextSeeds, nextVersion, selfSn, &commitError)) {
                Log::error(Log::listenerScope(),
                           QStringLiteral("种子替换失败：写入配置未成功（%1），保持原种子列表")
                               .arg(commitError));
                summary.insert(QStringLiteral("error"), commitError);
                commitFailed = true;
                break;
            }
            seeds = nextSeeds;
            version = nextVersion;
            m_discovery->setSeeds(nextSeeds);

            QJsonObject fields;
            fields.insert(QStringLiteral("from"), offline);
            fields.insert(QStringLiteral("to"), address);
            fields.insert(QStringLiteral("sn"), candidate.sn);
            fields.insert(QStringLiteral("name"), candidate.name);
            fields.insert(QStringLiteral("joinedAt"), static_cast<double>(candidate.joinedMs));
            fields.insert(QStringLiteral("startedAt"), static_cast<double>(candidate.startedMs));
            fields.insert(QStringLiteral("order"), replaced.size() + 1);
            fields.insert(QStringLiteral("version"), static_cast<double>(nextVersion));
            fields.insert(QStringLiteral("lastSeenAt"), lastSeenText);
            fields.insert(QStringLiteral("thresholdSecs"), thresholdSecs);
            Log::event(Log::listenerScope(), QStringLiteral("seed_replaced"), fields,
                       QStringLiteral("种子替换：%1 超过 %2 秒无心跳（最后心跳 %3），"
                                      "按加入时间顺序选中第 %4 个候选 %5（加入 %6），"
                                      "种子版本 %7 → %8")
                           .arg(offline)
                           .arg(thresholdSecs)
                           .arg(lastSeenText)
                           .arg(replaced.size() + 1)
                           .arg(peerLabel(candidate))
                           .arg(stamp(candidate.joinedMs))
                           .arg(version - 1)
                           .arg(version));

            QJsonObject record;
            record.insert(QStringLiteral("from"), offline);
            record.insert(QStringLiteral("to"), address);
            record.insert(QStringLiteral("sn"), candidate.sn);
            record.insert(QStringLiteral("name"), candidate.name);
            record.insert(QStringLiteral("joinedAt"), static_cast<double>(candidate.joinedMs));
            record.insert(QStringLiteral("order"), replaced.size() + 1);
            replaced.append(record);
            replacedThis = true;
            break;
        }

        if (!replacedThis && candidates.isEmpty()) {
            Log::warn(Log::listenerScope(),
                      QStringLiteral("种子替换：%1 已离线（最后心跳 %2），但没有可用的接替候选，保持原配置")
                          .arg(offline, lastSeenText));
        }
        if (commitFailed)
            break;
    }

    if (replaced.isEmpty()) {
        summary.insert(QStringLiteral("replaced"), replaced);
        summary.insert(QStringLiteral("skipped"), skipped);
        summary.insert(QStringLiteral("synced"), synced);
        summary.insert(QStringLiteral("syncFailed"), syncFailed);
        summary.insert(QStringLiteral("version"), static_cast<double>(version));
        return summary;
    }

    // 4) 广播给所有在线节点（版本大者生效；同版本按发起节点 SN 仲裁，避免分裂）
    for (const PeerInfo &peer : peers) {
        if (peer.id == selfId || peer.httpPort == 0)
            continue;
        QJsonObject body;
        body.insert(QStringLiteral("version"), static_cast<double>(version));
        body.insert(QStringLiteral("by"), selfSn);
        body.insert(QStringLiteral("joinedAt"), static_cast<double>(m_discovery->joinedMs()));
        QJsonArray seedArray;
        for (const QString &seed : seeds)
            seedArray.append(seed);
        body.insert(QStringLiteral("seeds"), seedArray);

        QJsonObject response;
        QString syncError;
        QJsonObject record;
        record.insert(QStringLiteral("sn"), peer.sn);
        record.insert(QStringLiteral("name"), peer.name);
        if (!httpJson(QByteArrayLiteral("POST"), peer.ip, peer.httpPort,
                      QByteArrayLiteral("/api/seeds/sync"), objectBytes(body), &response,
                      &syncError)) {
            record.insert(QStringLiteral("error"), syncError);
            syncFailed.append(record);
            Log::warn(Log::listenerScope(),
                      QStringLiteral("种子同步失败：%1：%2").arg(peerLabel(peer), syncError));
            continue;
        }
        record.insert(QStringLiteral("applied"),
                      response.value(QStringLiteral("applied")).toBool());
        record.insert(QStringLiteral("version"),
                      static_cast<double>(response.value(QStringLiteral("version")).toDouble()));
        synced.append(record);

        if (!response.value(QStringLiteral("applied")).toBool()) {
            const qint64 remoteVersion =
                static_cast<qint64>(response.value(QStringLiteral("version")).toDouble());
            const QString remoteBy = response.value(QStringLiteral("by")).toString();
            const QString localBy = m_node->seedUpdatedBy();
            QStringList remoteSeeds;
            const QJsonArray remoteArray = response.value(QStringLiteral("seeds")).toArray();
            for (const QJsonValue &value : remoteArray) {
                const QString seed = value.toString().trimmed();
                if (!seed.isEmpty() && !remoteSeeds.contains(seed))
                    remoteSeeds.append(seed);
            }
            const bool newer = remoteVersion > version;
            const bool tieBreak =
                remoteVersion == version && !remoteBy.isEmpty()
                && (localBy.isEmpty() || remoteBy < localBy);
            const bool same = remoteVersion == version && remoteSeeds == seeds;
            if (!same && (newer || tieBreak) && !remoteSeeds.isEmpty()) {
                QString adoptError;
                if (m_node->setSeeds(remoteSeeds, remoteVersion, remoteBy, &adoptError, true)) {
                    seeds = remoteSeeds;
                    version = remoteVersion;
                    m_discovery->setSeeds(seeds);
                    Log::warn(Log::listenerScope(),
                              QStringLiteral("种子列表以 %1 的版本为准（v%2，%3），本机已跟随")
                                  .arg(peerLabel(peer))
                                  .arg(version)
                                  .arg(newer ? QStringLiteral("版本更新")
                                             : QStringLiteral("版本相同，按 SN 仲裁")));
                }
            }
        }
    }

    Log::info(Log::listenerScope(),
              QStringLiteral("种子替换完成：共替换 %1 个，同步成功 %2 个、失败 %3 个，当前版本 v%4")
                  .arg(replaced.size())
                  .arg(synced.size())
                  .arg(syncFailed.size())
                  .arg(version));

    QJsonArray finalSeeds;
    for (const QString &seed : seeds)
        finalSeeds.append(seed);

    summary.insert(QStringLiteral("changed"), true);
    summary.insert(QStringLiteral("replaced"), replaced);
    summary.insert(QStringLiteral("skipped"), skipped);
    summary.insert(QStringLiteral("synced"), synced);
    summary.insert(QStringLiteral("syncFailed"), syncFailed);
    summary.insert(QStringLiteral("version"), static_cast<double>(version));
    summary.insert(QStringLiteral("seedList"), finalSeeds);
    return summary;
}
