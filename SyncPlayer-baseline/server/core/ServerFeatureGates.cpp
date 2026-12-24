#include "ServerFeatureGates.h"

#include <QByteArray>
#include <QString>

namespace syncplayer::servercore {
namespace {

// 空 / 0 / false / off = 关闭；其余非空值 = 开启。
bool parseFlag(const char* envName, bool fallback)
{
    const QByteArray raw = qgetenv(envName);
    if (raw.isEmpty()) {
        return fallback;
    }
    const QString text = QString::fromLocal8Bit(raw).trimmed();
    if (text.isEmpty()) {
        return fallback;
    }
    if (text == QStringLiteral("0")
        || text.compare(QStringLiteral("false"), Qt::CaseInsensitive) == 0
        || text.compare(QStringLiteral("off"), Qt::CaseInsensitive) == 0) {
        return false;
    }
    return true;
}

int parseIntEnv(const char* envName)
{
    const QByteArray raw = qgetenv(envName);
    if (raw.isEmpty()) {
        return -1;
    }
    bool ok = false;
    const int value = raw.trimmed().toInt(&ok);
    return ok ? value : -1;
}

double parseDoubleEnv(const char* envName)
{
    const QByteArray raw = qgetenv(envName);
    if (raw.isEmpty()) {
        return -1.0;
    }
    bool ok = false;
    const double value = raw.trimmed().toDouble(&ok);
    return ok ? value : -1.0;
}

} // namespace

ServerFeatureGates ServerFeatureGates::fromEnvironment()
{
    ServerFeatureGates gates;
    gates.runtimeRoomCreation = parseFlag("SP_ROOM_RUNTIME_CREATE", false);

    gates.syncStrictness = parseIntEnv("SP_SYNC_STRICTNESS");
    if (gates.syncStrictness != 0 && gates.syncStrictness != 1) {
        gates.syncStrictness = -1;
    }
    gates.followJoinWindowSec = parseDoubleEnv("SP_FOLLOW_JOIN_WINDOW_SEC");
    gates.followInterRoundWindowSec = parseDoubleEnv("SP_FOLLOW_INTER_ROUND_WINDOW_SEC");
    gates.followStartLeadMs = parseIntEnv("SP_FOLLOW_START_LEAD_MS");
    return gates;
}

} // namespace syncplayer::servercore
