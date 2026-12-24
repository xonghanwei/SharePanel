#pragma once

#include <QDateTime>
#include <QJsonDocument>
#include <QJsonObject>
#include <QString>

namespace sc::logging {

// 统一日志格式（unified-log-v1）：
//   timestamp  完整时间 YYYY-MM-DD HH:mm:ss.zzz
//   server     来源服务器中文名称（按 SERVER_NAMING_AND_RUNTIME_SPEC.md）
//   object     消息对象（目标进程 / 分组 / 客户端 / 文件等；无此概念时省略）
//   event      事件标识
//   type       消息类型 INFO / WARN / ERROR / DEBUG / AUDIT
//   message    消息内容
//
// 各服务器在 /api/logs 与事件 jsonl 中输出这 6 个字段，同时可保留原有兼容字段。

inline QString unifiedLogTimestamp(qint64 msSinceEpoch = 0, bool utc = false) {
    const QDateTime dt = msSinceEpoch > 0
                             ? QDateTime::fromMSecsSinceEpoch(msSinceEpoch)
                             : QDateTime::currentDateTime();
    return (utc ? dt.toUTC() : dt).toString(QStringLiteral("yyyy-MM-dd HH:mm:ss.zzz"));
}

inline QString unifiedLogType(const QString& raw) {
    const QString upper = raw.trimmed().toUpper();
    if (upper == QLatin1String("WARN") || upper == QLatin1String("WARNING"))
        return QStringLiteral("WARN");
    if (upper == QLatin1String("ERR") || upper == QLatin1String("ERROR") ||
        upper == QLatin1String("FATAL") || upper == QLatin1String("CRITICAL"))
        return QStringLiteral("ERROR");
    if (upper == QLatin1String("DEBUG") || upper == QLatin1String("TRACE"))
        return QStringLiteral("DEBUG");
    if (upper == QLatin1String("AUDIT"))
        return QStringLiteral("AUDIT");
    if (upper == QLatin1String("INFO") || upper == QLatin1String("NOTICE"))
        return QStringLiteral("INFO");
    return upper.isEmpty() ? QStringLiteral("INFO") : upper;
}

inline QJsonObject makeUnifiedLog(const QString& server,
                                  const QString& event,
                                  const QString& type,
                                  const QString& message,
                                  const QString& object = QString(),
                                  const QString& timestamp = QString()) {
    QJsonObject entry;
    entry.insert(QStringLiteral("timestamp"),
                 timestamp.isEmpty() ? unifiedLogTimestamp() : timestamp);
    entry.insert(QStringLiteral("server"), server);
    if (!object.trimmed().isEmpty()) {
        entry.insert(QStringLiteral("object"), object.trimmed());
    }
    entry.insert(QStringLiteral("event"),
                 event.trimmed().isEmpty() ? QStringLiteral("log") : event.trimmed());
    entry.insert(QStringLiteral("type"), unifiedLogType(type));
    entry.insert(QStringLiteral("message"), message);
    return entry;
}

inline QJsonObject normalizeLogLine(const QString& rawLine,
                                    const QString& server,
                                    const QString& object = QString(),
                                    const QString& timestamp = QString()) {
    const QString line = rawLine.trimmed();
    const QJsonDocument doc = QJsonDocument::fromJson(line.toUtf8());
    if (doc.isObject()) {
        QJsonObject entry = doc.object();
        const QString message = entry.value(QStringLiteral("message")).toString();
        const QString event = entry.value(QStringLiteral("event")).toString();
        const QString type = entry.value(QStringLiteral("type")).toString();
        const QString level = entry.value(QStringLiteral("level")).toString();
        const QString logObject = entry.value(QStringLiteral("object")).toString();
        const QString logServer = entry.value(QStringLiteral("server")).toString();
        const QString logTimestamp = entry.value(QStringLiteral("timestamp")).toString();
        QJsonObject unified = makeUnifiedLog(
            logServer.isEmpty() ? server : logServer,
            event.isEmpty() ? QStringLiteral("log") : event,
            type.isEmpty() ? level : type,
            message.isEmpty() ? line : message,
            logObject.isEmpty() ? object : logObject,
            logTimestamp.isEmpty() ? timestamp : logTimestamp);
        for (auto it = entry.constBegin(); it != entry.constEnd(); ++it) {
            if (!unified.contains(it.key())) {
                unified.insert(it.key(), it.value());
            }
        }
        return unified;
    }

    QString type = QStringLiteral("INFO");
    if (line.contains(QLatin1String("ERROR"), Qt::CaseInsensitive) ||
        line.contains(QLatin1String("FATAL"), Qt::CaseInsensitive)) {
        type = QStringLiteral("ERROR");
    } else if (line.contains(QLatin1String("WARN"), Qt::CaseInsensitive)) {
        type = QStringLiteral("WARN");
    }
    return makeUnifiedLog(server, QStringLiteral("process.output"), type, line,
                          object, timestamp);
}

} // namespace sc::logging
