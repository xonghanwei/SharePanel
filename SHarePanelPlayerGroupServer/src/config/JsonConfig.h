#pragma once

#include <QCommandLineParser>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QString>

#include <cstdint>
#include <string>

namespace spgs::config {

struct LoadResult {
    QJsonObject object;
    std::string error;

    bool ok() const { return error.empty(); }
};

inline LoadResult loadJsonObject(const std::string& path)
{
    LoadResult result;
    if (path.empty()) {
        return result;
    }
    QFile file(QString::fromStdString(path));
    if (!file.open(QIODevice::ReadOnly)) {
        result.error = "cannot open config file " + path + ": " +
                       file.errorString().toStdString();
        return result;
    }
    QJsonParseError parseError;
    const QJsonDocument document = QJsonDocument::fromJson(file.readAll(), &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
        result.error = "invalid JSON config " + path + ": " +
                       parseError.errorString().toStdString();
        return result;
    }
    result.object = document.object();
    return result;
}

inline std::string stringValue(const QJsonObject& object,
                               const char* key,
                               const std::string& fallback = {})
{
    const QJsonValue value = object.value(QString::fromLatin1(key));
    if (value.isUndefined() || value.isNull()) {
        return fallback;
    }
    return value.toString().toStdString();
}

inline std::uint32_t uintValue(const QJsonObject& object,
                               const char* key,
                               std::uint32_t fallback = 0)
{
    const QJsonValue value = object.value(QString::fromLatin1(key));
    if (value.isUndefined() || value.isNull()) {
        return fallback;
    }
    return value.toVariant().toUInt();
}

inline int intValue(const QJsonObject& object, const char* key, int fallback = 0)
{
    const QJsonValue value = object.value(QString::fromLatin1(key));
    if (value.isUndefined() || value.isNull()) {
        return fallback;
    }
    return value.toVariant().toInt();
}

inline bool boolValue(const QJsonObject& object, const char* key, bool fallback = false)
{
    const QJsonValue value = object.value(QString::fromLatin1(key));
    if (value.isUndefined() || value.isNull()) {
        return fallback;
    }
    return value.toBool();
}

inline QString envOr(const char* name, const QString& fallback)
{
    const QByteArray value = qgetenv(name);
    return value.isEmpty() ? fallback : QString::fromUtf8(value);
}

inline QString optionValue(const QCommandLineParser& parser,
                           const char* name,
                           const char* envName,
                           const QString& fallback)
{
    if (parser.isSet(name)) {
        return parser.value(name);
    }
    return envOr(envName, fallback);
}

inline QString optionValue(const QCommandLineParser& parser,
                           const char* name,
                           const char* envName,
                           const QJsonObject& config,
                           const char* configKey,
                           const QString& fallback)
{
    if (parser.isSet(name)) {
        return parser.value(name);
    }
    const QByteArray env = qgetenv(envName);
    if (!env.isEmpty()) {
        return QString::fromUtf8(env);
    }
    const QJsonValue jsonValue = config.value(QString::fromLatin1(configKey));
    if (!jsonValue.isUndefined() && !jsonValue.isNull()) {
        return jsonValue.toVariant().toString();
    }
    return fallback;
}

inline bool optionPortStrict(const QCommandLineParser& parser,
                             const char* name,
                             const char* envName,
                             const QJsonObject& config,
                             const char* configKey,
                             quint16 fallback,
                             bool allowZero,
                             quint16* out,
                             QString* error)
{
    const QString raw = optionValue(parser, name, envName, config, configKey, {});
    if (raw.isEmpty()) {
        *out = fallback;
        return true;
    }
    bool ok = false;
    const auto value = raw.toUShort(&ok);
    if (!ok) {
        *error = QStringLiteral("--%1 is not a valid port: %2")
                     .arg(QString::fromLatin1(name), raw);
        return false;
    }
    if (value == 0 && !allowZero) {
        *error = QStringLiteral("--%1 must not be zero").arg(QString::fromLatin1(name));
        return false;
    }
    *out = value;
    return true;
}

inline std::uint32_t optionUInt(const QCommandLineParser& parser,
                                const char* name,
                                const char* envName,
                                const QJsonObject& config,
                                const char* configKey,
                                std::uint32_t fallback)
{
    const QString raw = optionValue(parser, name, envName, config, configKey, {});
    if (raw.isEmpty()) {
        return fallback;
    }
    bool ok = false;
    const auto value = raw.toULong(&ok);
    return ok ? static_cast<std::uint32_t>(value) : fallback;
}

inline bool optionUIntStrict(const QCommandLineParser& parser,
                             const char* name,
                             const char* envName,
                             const QJsonObject& config,
                             const char* configKey,
                             std::uint32_t fallback,
                             std::uint32_t* out,
                             QString* error)
{
    const QString raw = optionValue(parser, name, envName, config, configKey, {});
    if (raw.isEmpty()) {
        *out = fallback;
        return true;
    }
    bool ok = false;
    const auto value = raw.toULong(&ok);
    if (!ok) {
        *error = QStringLiteral("--%1 is not a valid number: %2")
                     .arg(QString::fromLatin1(name), raw);
        return false;
    }
    *out = static_cast<std::uint32_t>(value);
    return true;
}

} // namespace spgs::config
