#include "protocol.h"

#include <QJsonDocument>
#include <QUuid>

namespace Protocol {

QByteArray encode(const QJsonObject &object)
{
    QByteArray line = QJsonDocument(object).toJson(QJsonDocument::Compact);
    line.append('\n');
    return line;
}

QJsonObject decode(const QByteArray &line, bool *ok)
{
    QJsonParseError parseError;
    const QJsonDocument doc = QJsonDocument::fromJson(line, &parseError);
    if (ok)
        *ok = parseError.error == QJsonParseError::NoError && doc.isObject();
    return doc.object();
}

QJsonObject requestMessage(const QString &id, const QString &op, const QString &path, qint64 size,
                           const QString &sha256, qint64 offset, bool resume, bool overwrite)
{
    QJsonObject obj;
    obj.insert(QStringLiteral("t"), QStringLiteral("req"));
    obj.insert(QStringLiteral("v"), kVersion);
    obj.insert(QStringLiteral("id"), id);
    obj.insert(QStringLiteral("op"), op);
    obj.insert(QStringLiteral("path"), path);
    obj.insert(QStringLiteral("size"), static_cast<double>(size));
    obj.insert(QStringLiteral("sha256"), sha256);
    obj.insert(QStringLiteral("offset"), static_cast<double>(offset));
    obj.insert(QStringLiteral("resume"), resume);
    obj.insert(QStringLiteral("overwrite"), overwrite);
    return obj;
}

QJsonObject readyMessage(const QString &id, qint64 size, const QString &sha256, qint64 offset)
{
    QJsonObject obj;
    obj.insert(QStringLiteral("t"), QStringLiteral("ready"));
    obj.insert(QStringLiteral("id"), id);
    obj.insert(QStringLiteral("size"), static_cast<double>(size));
    obj.insert(QStringLiteral("sha256"), sha256);
    obj.insert(QStringLiteral("offset"), static_cast<double>(offset));
    return obj;
}

QJsonObject dataMessage(qint64 seq, qint64 offset, qint64 length)
{
    QJsonObject obj;
    obj.insert(QStringLiteral("t"), QStringLiteral("data"));
    obj.insert(QStringLiteral("seq"), static_cast<double>(seq));
    obj.insert(QStringLiteral("offset"), static_cast<double>(offset));
    obj.insert(QStringLiteral("len"), static_cast<double>(length));
    return obj;
}

QJsonObject doneMessage(const QString &id, const QString &sha256)
{
    QJsonObject obj;
    obj.insert(QStringLiteral("t"), QStringLiteral("done"));
    obj.insert(QStringLiteral("id"), id);
    obj.insert(QStringLiteral("sha256"), sha256);
    return obj;
}

QJsonObject okMessage(const QString &id, qint64 size, const QString &sha256, bool skipped)
{
    QJsonObject obj;
    obj.insert(QStringLiteral("t"), QStringLiteral("ok"));
    obj.insert(QStringLiteral("id"), id);
    obj.insert(QStringLiteral("size"), static_cast<double>(size));
    obj.insert(QStringLiteral("sha256"), sha256);
    obj.insert(QStringLiteral("skipped"), skipped);
    return obj;
}

QJsonObject errorMessage(const QString &id, const QString &code, const QString &message)
{
    QJsonObject obj;
    obj.insert(QStringLiteral("t"), QStringLiteral("error"));
    obj.insert(QStringLiteral("id"), id);
    obj.insert(QStringLiteral("code"), code);
    obj.insert(QStringLiteral("msg"), message);
    return obj;
}

QString newId()
{
    return QStringLiteral("ft-%1").arg(QUuid::createUuid().toString(QUuid::WithoutBraces).left(8));
}

} // namespace Protocol
