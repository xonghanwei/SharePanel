#include "syncplayer/sdk/DiscoveryProtocol.h"

#include <QCryptographicHash>
#include <QJsonDocument>
#include <QJsonArray>
#include <QJsonObject>
#include <QJsonParseError>
#include <QJsonValue>
#include <QMessageAuthenticationCode>
#include <QRandomGenerator>

#include <cstdint>
#include <string>
#include <utility>

namespace syncplayer::sdk::discovery {

namespace {

constexpr int kNonceHexLength = 32; // 16 字节
constexpr int kSignatureHexLength = 64;

QString tagString()
{
    return QString::fromLatin1(protocol::kDiscoveryTag.data(),
                               static_cast<int>(protocol::kDiscoveryTag.size()));
}

QByteArray hmacSha256(const QByteArray& key, const QByteArray& message)
{
    QMessageAuthenticationCode mac(QCryptographicHash::Sha256, key);
    mac.addData(message);
    return mac.result();
}

QByteArray signatureFor(const QByteArray& key, const QString& type,
                        const QByteArray& nonceHex, const QByteArray& payloadHex)
{
    QByteArray canonical;
    canonical += protocol::kDiscoveryTag.data();
    canonical += '|';
    canonical += QByteArray::number(protocol::kDiscoveryVersion);
    canonical += '|';
    canonical += type.toLatin1();
    canonical += '|';
    canonical += nonceHex;
    canonical += '|';
    canonical += payloadHex;
    return hmacSha256(key, canonical).toHex();
}

bool constantTimeEquals(const QByteArray& left, const QByteArray& right)
{
    if (left.size() != right.size()) {
        return false;
    }
    unsigned char diff = 0;
    for (int index = 0; index < left.size(); ++index) {
        diff |= static_cast<unsigned char>(left.at(index) ^ right.at(index));
    }
    return diff == 0;
}

QByteArray keystream(const QByteArray& key, const QString& type,
                     const QByteArray& nonceHex, int length)
{
    QByteArray stream;
    quint32 counter = 0;
    while (stream.size() < length) {
        QMessageAuthenticationCode mac(QCryptographicHash::Sha256, key);
        mac.addData("SYNCPLAYER-DISCOVERY-ENC");
        mac.addData(type.toLatin1());
        mac.addData(nonceHex);
        QByteArray counterBytes(4, '\0');
        counterBytes[0] = static_cast<char>((counter >> 24) & 0xFF);
        counterBytes[1] = static_cast<char>((counter >> 16) & 0xFF);
        counterBytes[2] = static_cast<char>((counter >> 8) & 0xFF);
        counterBytes[3] = static_cast<char>(counter & 0xFF);
        mac.addData(counterBytes);
        stream += mac.result();
        ++counter;
    }
    stream.truncate(length);
    return stream;
}

QByteArray applyStream(const QByteArray& data, const QByteArray& key,
                       const QString& type, const QByteArray& nonceHex)
{
    const QByteArray stream = keystream(key, type, nonceHex, data.size());
    QByteArray output(data.size(), '\0');
    for (int index = 0; index < data.size(); ++index) {
        output[index] = static_cast<char>(data.at(index) ^ stream.at(index));
    }
    return output;
}

QByteArray wrap(const QByteArray& innerJson, const QByteArray& key,
                const QString& type, const QByteArray& nonceHex)
{
    const QByteArray payloadHex =
        applyStream(innerJson, key, type, nonceHex).toHex();
    const QByteArray signature = signatureFor(key, type, nonceHex, payloadHex);

    QJsonObject envelope;
    envelope.insert(QStringLiteral("tag"), tagString());
    envelope.insert(QStringLiteral("version"),
                    static_cast<int>(protocol::kDiscoveryVersion));
    envelope.insert(QStringLiteral("type"), type);
    envelope.insert(QStringLiteral("nonce"), QString::fromLatin1(nonceHex));
    envelope.insert(QStringLiteral("payload"), QString::fromLatin1(payloadHex));
    envelope.insert(QStringLiteral("signature"), QString::fromLatin1(signature));
    return QJsonDocument(envelope).toJson(QJsonDocument::Compact);
}

// 校验信封标签、版本、签名，并解密内层 JSON；nonce 输出供调用方配对。
bool unwrap(const QByteArray& datagram, const QByteArray& key,
            const QString& expectedType, QJsonObject* inner,
            QByteArray* nonceHex)
{
    QJsonParseError error{};
    const QJsonDocument document = QJsonDocument::fromJson(datagram, &error);
    if (error.error != QJsonParseError::NoError || !document.isObject()) {
        return false;
    }
    const QJsonObject envelope = document.object();
    if (envelope.value(QStringLiteral("tag")).toString() != tagString()) {
        return false;
    }
    if (envelope.value(QStringLiteral("version")).toInt(-1) !=
        static_cast<int>(protocol::kDiscoveryVersion)) {
        return false;
    }
    if (envelope.value(QStringLiteral("type")).toString() != expectedType) {
        return false;
    }
    const QByteArray nonce =
        envelope.value(QStringLiteral("nonce")).toString().toLatin1();
    const QByteArray payloadHex =
        envelope.value(QStringLiteral("payload")).toString().toLatin1();
    const QByteArray signature =
        envelope.value(QStringLiteral("signature")).toString().toLatin1();
    if (nonce.size() != kNonceHexLength || payloadHex.isEmpty() ||
        signature.size() != kSignatureHexLength) {
        return false;
    }
    const QByteArray expectedSignature =
        signatureFor(key, expectedType, nonce, payloadHex);
    if (!constantTimeEquals(signature.toLower(), expectedSignature.toLower())) {
        return false;
    }
    const QByteArray cipher = QByteArray::fromHex(payloadHex);
    if (cipher.isEmpty()) {
        return false;
    }
    const QByteArray plain =
        applyStream(cipher, key, expectedType, nonce);
    QJsonParseError innerError{};
    const QJsonDocument innerDocument =
        QJsonDocument::fromJson(plain, &innerError);
    if (innerError.error != QJsonParseError::NoError ||
        !innerDocument.isObject()) {
        return false;
    }
    *inner = innerDocument.object();
    *nonceHex = nonce;
    return true;
}

bool readPort(const QJsonObject& object, const char* name, bool allowZero,
              std::uint16_t* port)
{
    const QJsonValue value = object.value(QString::fromLatin1(name));
    if (!value.isDouble()) {
        return false;
    }
    const int parsed = value.toInt(-1);
    if (parsed < 0 || parsed > 65535 || (parsed == 0 && !allowZero)) {
        return false;
    }
    *port = static_cast<std::uint16_t>(parsed);
    return true;
}

QByteArray innerRequestJson(const protocol::DiscoveryRequest& request)
{
    QJsonObject object;
    object.insert(QStringLiteral("role"),
                  QString::fromStdString(request.role));
    object.insert(QStringLiteral("mac"), QString::fromStdString(request.mac));
    object.insert(QStringLiteral("name"), QString::fromStdString(request.name));
    return QJsonDocument(object).toJson(QJsonDocument::Compact);
}

QByteArray innerReplyJson(const protocol::DiscoveryReply& reply)
{
    QJsonObject object;
    object.insert(QStringLiteral("serverId"),
                  QString::fromStdString(reply.serverId));
    object.insert(QStringLiteral("name"), QString::fromStdString(reply.name));
    object.insert(QStringLiteral("controlPort"),
                  static_cast<int>(reply.controlPort));
    object.insert(QStringLiteral("backupPort"),
                  static_cast<int>(reply.backupPort));
    object.insert(QStringLiteral("filePort"), static_cast<int>(reply.filePort));
    object.insert(QStringLiteral("httpPort"), static_cast<int>(reply.httpPort));
    object.insert(QStringLiteral("lightingFilePort"),
                  static_cast<int>(reply.lightingFilePort));
    return QJsonDocument(object).toJson(QJsonDocument::Compact);
}

QJsonArray replicasToJson(const std::vector<protocol::DiscoveryReplicaState>& replicas)
{
    QJsonArray array;
    for (const protocol::DiscoveryReplicaState& replica : replicas) {
        QJsonObject object;
        object.insert(QStringLiteral("name"),
                      QString::fromStdString(replica.name));
        object.insert(QStringLiteral("online"), replica.online);
        object.insert(QStringLiteral("state"),
                      QString::fromStdString(replica.state));
        array.append(object);
    }
    return array;
}

QByteArray innerStateJson(const protocol::DiscoveryState& state)
{
    QJsonObject object;
    object.insert(QStringLiteral("serverId"),
                  QString::fromStdString(state.serverId));
    object.insert(QStringLiteral("name"), QString::fromStdString(state.name));
    object.insert(QStringLiteral("controlPort"),
                  static_cast<int>(state.controlPort));
    object.insert(QStringLiteral("backupPort"),
                  static_cast<int>(state.backupPort));
    object.insert(QStringLiteral("filePort"), static_cast<int>(state.filePort));
    object.insert(QStringLiteral("httpPort"), static_cast<int>(state.httpPort));
    object.insert(QStringLiteral("lightingFilePort"),
                  static_cast<int>(state.lightingFilePort));
    object.insert(QStringLiteral("maxRooms"), static_cast<int>(state.maxRooms));
    object.insert(QStringLiteral("maxHostsPerRoom"),
                  static_cast<int>(state.maxHostsPerRoom));
    object.insert(QStringLiteral("maxReplicasPerRoom"),
                  static_cast<int>(state.maxReplicasPerRoom));

    QJsonArray rooms;
    for (const protocol::DiscoveryRoomState& room : state.rooms) {
        QJsonObject entry;
        entry.insert(QStringLiteral("roomId"), static_cast<int>(room.roomId));
        entry.insert(QStringLiteral("hostPresent"), room.hostPresent);
        entry.insert(QStringLiteral("hostOnline"), room.hostOnline);
        entry.insert(QStringLiteral("hostName"),
                     QString::fromStdString(room.hostName));
        entry.insert(QStringLiteral("hostState"),
                     QString::fromStdString(room.hostState));
        entry.insert(QStringLiteral("replicaCount"),
                     static_cast<int>(room.replicaCount));
        entry.insert(QStringLiteral("replicaOnlineCount"),
                     static_cast<int>(room.replicaOnlineCount));
        entry.insert(QStringLiteral("replicas"),
                     replicasToJson(room.replicas));
        rooms.append(entry);
    }
    object.insert(QStringLiteral("rooms"), rooms);
    return QJsonDocument(object).toJson(QJsonDocument::Compact);
}

bool readIntField(const QJsonObject& object, const char* name, int minimum,
                  int maximum, int* value)
{
    const QJsonValue field = object.value(QString::fromLatin1(name));
    if (!field.isDouble()) {
        return false;
    }
    const int parsed = field.toInt(-1);
    if (parsed < minimum || parsed > maximum) {
        return false;
    }
    *value = parsed;
    return true;
}

bool readBoolField(const QJsonObject& object, const char* name, bool* value)
{
    const QJsonValue field = object.value(QString::fromLatin1(name));
    if (!field.isBool()) {
        return false;
    }
    *value = field.toBool();
    return true;
}

} // namespace

QByteArray sharedKey()
{
    const QByteArray fromEnvironment = qgetenv("SP_DISCOVERY_KEY");
    if (!fromEnvironment.isEmpty()) {
        return fromEnvironment;
    }
    return QByteArray(protocol::kDiscoverySharedKey.data(),
                      static_cast<int>(protocol::kDiscoverySharedKey.size()));
}

QByteArray randomNonceHex()
{
    QByteArray nonce(16, '\0');
    for (int index = 0; index < 4; ++index) {
        const quint32 value = QRandomGenerator::system()->generate();
        nonce[index * 4] = static_cast<char>((value >> 24) & 0xFF);
        nonce[index * 4 + 1] = static_cast<char>((value >> 16) & 0xFF);
        nonce[index * 4 + 2] = static_cast<char>((value >> 8) & 0xFF);
        nonce[index * 4 + 3] = static_cast<char>(value & 0xFF);
    }
    return nonce.toHex();
}

QByteArray makeRequest(const protocol::DiscoveryRequest& request,
                       const QByteArray& key)
{
    return wrap(innerRequestJson(request), key, QStringLiteral("request"),
                QByteArray::fromStdString(request.nonce));
}

bool parseRequest(const QByteArray& datagram, const QByteArray& key,
                  protocol::DiscoveryRequest* request)
{
    if (request == nullptr) {
        return false;
    }
    QJsonObject inner;
    QByteArray nonce;
    if (!unwrap(datagram, key, QStringLiteral("request"), &inner, &nonce)) {
        return false;
    }
    const QString role = inner.value(QStringLiteral("role")).toString();
    if (role != QStringLiteral("host") && role != QStringLiteral("replica")) {
        return false;
    }
    request->role = role.toStdString();
    request->mac = inner.value(QStringLiteral("mac")).toString().toStdString();
    request->name =
        inner.value(QStringLiteral("name")).toString().toStdString();
    request->nonce = nonce.toStdString();
    return true;
}

QByteArray makeReply(const protocol::DiscoveryReply& reply,
                     const QByteArray& key)
{
    return wrap(innerReplyJson(reply), key, QStringLiteral("reply"),
                QByteArray::fromStdString(reply.nonce));
}

bool parseReply(const QByteArray& datagram, const QByteArray& key,
                protocol::DiscoveryReply* reply)
{
    if (reply == nullptr) {
        return false;
    }
    QJsonObject inner;
    QByteArray nonce;
    if (!unwrap(datagram, key, QStringLiteral("reply"), &inner, &nonce)) {
        return false;
    }
    protocol::DiscoveryReply parsed;
    parsed.serverId =
        inner.value(QStringLiteral("serverId")).toString().toStdString();
    parsed.name = inner.value(QStringLiteral("name")).toString().toStdString();
    if (!readPort(inner, "controlPort", false, &parsed.controlPort) ||
        !readPort(inner, "backupPort", true, &parsed.backupPort) ||
        !readPort(inner, "filePort", false, &parsed.filePort) ||
        !readPort(inner, "httpPort", true, &parsed.httpPort) ||
        !readPort(inner, "lightingFilePort", true,
                  &parsed.lightingFilePort)) {
        return false;
    }
    parsed.nonce = nonce.toStdString();
    *reply = std::move(parsed);
    return true;
}

QByteArray makeState(const protocol::DiscoveryState& state,
                     const QByteArray& key)
{
    return wrap(innerStateJson(state), key, QStringLiteral("state"),
                randomNonceHex());
}

bool parseState(const QByteArray& datagram, const QByteArray& key,
                protocol::DiscoveryState* state)
{
    if (state == nullptr) {
        return false;
    }
    QJsonObject inner;
    QByteArray nonce;
    if (!unwrap(datagram, key, QStringLiteral("state"), &inner, &nonce)) {
        return false;
    }
    protocol::DiscoveryState parsed;
    parsed.serverId =
        inner.value(QStringLiteral("serverId")).toString().toStdString();
    parsed.name = inner.value(QStringLiteral("name")).toString().toStdString();
    if (!readPort(inner, "controlPort", false, &parsed.controlPort) ||
        !readPort(inner, "backupPort", true, &parsed.backupPort) ||
        !readPort(inner, "filePort", false, &parsed.filePort) ||
        !readPort(inner, "httpPort", true, &parsed.httpPort) ||
        !readPort(inner, "lightingFilePort", true,
                  &parsed.lightingFilePort)) {
        return false;
    }
    int maxRooms = 4;
    int maxHosts = 1;
    int maxReplicas = 5;
    if (!readIntField(inner, "maxRooms", 1, 4, &maxRooms) ||
        !readIntField(inner, "maxHostsPerRoom", 1, 1, &maxHosts) ||
        // 每房分播上限由配置决定（服务端允许 1..29），不能再用 5 的上限
        // 把 7 分播等大房间配置整包判失败，导致客户端收不到房间状态。
        !readIntField(inner, "maxReplicasPerRoom", 1, 29, &maxReplicas)) {
        return false;
    }
    parsed.maxRooms = static_cast<std::uint16_t>(maxRooms);
    parsed.maxHostsPerRoom = static_cast<std::uint16_t>(maxHosts);
    parsed.maxReplicasPerRoom = static_cast<std::uint16_t>(maxReplicas);

    const QJsonValue roomsValue = inner.value(QStringLiteral("rooms"));
    if (!roomsValue.isArray()) {
        return false;
    }
    const QJsonArray rooms = roomsValue.toArray();
    parsed.rooms.reserve(static_cast<std::size_t>(rooms.size()));
    for (const QJsonValue& roomValue : rooms) {
        if (!roomValue.isObject()) {
            continue;
        }
        const QJsonObject roomObject = roomValue.toObject();
        protocol::DiscoveryRoomState room;
        int roomId = 0;
        if (!readIntField(roomObject, "roomId", 0, 65535, &roomId)) {
            continue;
        }
        room.roomId = static_cast<std::uint32_t>(roomId);
        (void)readBoolField(roomObject, "hostPresent", &room.hostPresent);
        (void)readBoolField(roomObject, "hostOnline", &room.hostOnline);
        room.hostName =
            roomObject.value(QStringLiteral("hostName")).toString().toStdString();
        room.hostState =
            roomObject.value(QStringLiteral("hostState")).toString().toStdString();
        int replicaCount = 0;
        int replicaOnline = 0;
        if (readIntField(roomObject, "replicaCount", 0, 8, &replicaCount)) {
            room.replicaCount = static_cast<std::uint16_t>(replicaCount);
        }
        if (readIntField(roomObject, "replicaOnlineCount", 0, 8,
                         &replicaOnline)) {
            room.replicaOnlineCount =
                static_cast<std::uint16_t>(replicaOnline);
        }
        const QJsonValue replicasValue =
            roomObject.value(QStringLiteral("replicas"));
        if (replicasValue.isArray()) {
            for (const QJsonValue& replicaValue : replicasValue.toArray()) {
                if (!replicaValue.isObject()) {
                    continue;
                }
                const QJsonObject replicaObject = replicaValue.toObject();
                protocol::DiscoveryReplicaState replica;
                replica.name = replicaObject.value(QStringLiteral("name"))
                                   .toString()
                                   .toStdString();
                (void)readBoolField(replicaObject, "online", &replica.online);
                replica.state =
                    replicaObject.value(QStringLiteral("state"))
                        .toString()
                        .toStdString();
                room.replicas.push_back(std::move(replica));
            }
        }
        parsed.rooms.push_back(std::move(room));
    }
    parsed.nonce = nonce.toStdString();
    *state = std::move(parsed);
    return true;
}

} // namespace syncplayer::sdk::discovery
