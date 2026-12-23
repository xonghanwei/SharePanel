#pragma once

#include <QByteArray>
#include <QJsonObject>
#include <QString>

/** 传输协议 v1：控制帧为一行 JSON（\n 结束），数据帧为 JSON 头 + len 字节负载 */
namespace Protocol {

enum { kVersion = 1 };

constexpr int kMaxPayload = 8 * 1024 * 1024;
constexpr int kThrottleBytes = 2 * 1024 * 1024;

QByteArray encode(const QJsonObject &object);
QJsonObject decode(const QByteArray &line, bool *ok);

QJsonObject requestMessage(const QString &id, const QString &op, const QString &path, qint64 size,
                           const QString &sha256, qint64 offset, bool resume, bool overwrite);
QJsonObject readyMessage(const QString &id, qint64 size, const QString &sha256, qint64 offset);
QJsonObject dataMessage(qint64 seq, qint64 offset, qint64 length);
QJsonObject doneMessage(const QString &id, const QString &sha256);
QJsonObject okMessage(const QString &id, qint64 size, const QString &sha256, bool skipped);
QJsonObject errorMessage(const QString &id, const QString &code, const QString &message);

QString newId();

} // namespace Protocol
