#include "syncplayer/fileserver/ControlCodec.h"

#include <QJsonDocument>
#include <QJsonParseError>

#include <cstring>

#include "syncplayer/protocol/WireCodec.h"

namespace syncplayer::fileserver::control {

QJsonObject toJson(const MaterialEntry& entry)
{
    QJsonObject object;
    object.insert(QStringLiteral("materialId"), QString::fromStdString(entry.materialId));
    object.insert(QStringLiteral("sha256"), QString::fromStdString(entry.sha256));
    object.insert(QStringLiteral("sizeBytes"), static_cast<double>(entry.sizeBytes));
    return object;
}

MaterialEntry materialFromJson(const QJsonObject& object)
{
    MaterialEntry entry;
    entry.materialId = object.value(QStringLiteral("materialId")).toString().toStdString();
    entry.sha256 = object.value(QStringLiteral("sha256")).toString().toStdString();
    entry.sizeBytes = static_cast<std::uint64_t>(
        object.value(QStringLiteral("sizeBytes")).toDouble());
    return entry;
}

QJsonArray toJson(const std::vector<MaterialEntry>& entries)
{
    QJsonArray array;
    for (const MaterialEntry& entry : entries) {
        array.append(toJson(entry));
    }
    return array;
}

std::vector<MaterialEntry> materialsFromJson(const QJsonArray& array)
{
    std::vector<MaterialEntry> entries;
    entries.reserve(static_cast<std::size_t>(array.size()));
    for (const QJsonValue& value : array) {
        if (value.isObject()) {
            entries.push_back(materialFromJson(value.toObject()));
        }
    }
    return entries;
}

QString messageToHex(const protocol::Message& message)
{
    std::vector<std::uint8_t> bytes;
    if (!protocol::encodeMessage(message, bytes).ok()) {
        return {};
    }
    return QString::fromLatin1(
        QByteArray(reinterpret_cast<const char*>(bytes.data()),
                   static_cast<int>(bytes.size()))
            .toHex());
}

bool messageFromHex(const QString& hex, protocol::Message& message)
{
    const QByteArray bytes = QByteArray::fromHex(hex.toLatin1());
    if (bytes.isEmpty()) {
        return false;
    }
    const protocol::MessageDecodeResult result = protocol::decodeMessage(
        protocol::ByteView(reinterpret_cast<const std::uint8_t*>(bytes.constData()),
                           static_cast<std::size_t>(bytes.size())));
    if (!result.status.ok() || !result.message.has_value()) {
        return false;
    }
    message = *result.message;
    return true;
}

QByteArray frame(const QJsonObject& object)
{
    const QByteArray payload = QJsonDocument(object).toJson(QJsonDocument::Compact);
    QByteArray out;
    out.resize(4);
    const std::uint32_t size = static_cast<std::uint32_t>(payload.size());
    out[0] = static_cast<char>((size >> 24) & 0xFF);
    out[1] = static_cast<char>((size >> 16) & 0xFF);
    out[2] = static_cast<char>((size >> 8) & 0xFF);
    out[3] = static_cast<char>(size & 0xFF);
    out.append(payload);
    return out;
}

void StreamReader::append(const QByteArray& data)
{
    buffer_.append(data);
}

bool StreamReader::next(QJsonObject& object)
{
    if (buffer_.size() < 4) {
        return false;
    }
    const std::uint32_t size =
        (static_cast<std::uint32_t>(static_cast<unsigned char>(buffer_[0])) << 24) |
        (static_cast<std::uint32_t>(static_cast<unsigned char>(buffer_[1])) << 16) |
        (static_cast<std::uint32_t>(static_cast<unsigned char>(buffer_[2])) << 8) |
        static_cast<std::uint32_t>(static_cast<unsigned char>(buffer_[3]));
    if (size > 16u * 1024u * 1024u) {
        buffer_.clear();
        return false;
    }
    if (static_cast<std::uint32_t>(buffer_.size() - 4) < size) {
        return false;
    }
    const QByteArray payload = buffer_.mid(4, static_cast<int>(size));
    buffer_.remove(0, static_cast<int>(size) + 4);
    QJsonParseError error{};
    const QJsonDocument document = QJsonDocument::fromJson(payload, &error);
    if (error.error != QJsonParseError::NoError || !document.isObject()) {
        return false;
    }
    object = document.object();
    return true;
}

void StreamReader::clear()
{
    buffer_.clear();
}

} // namespace syncplayer::fileserver::control
