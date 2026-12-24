#pragma once

#include <QByteArray>
#include <QJsonArray>
#include <QJsonObject>
#include <QString>

#include <cstdint>
#include <vector>

#include "syncplayer/fileserver/FileTypes.h"
#include "syncplayer/protocol/WireTypes.h"

// 服务端 <-> 独立 fileserver 的控制面编码：长度前缀 JSON + 协议消息十六进制。
namespace syncplayer::fileserver::control {

inline constexpr const char* kDefaultPipeName = "sp_fileserver_control";

QJsonObject toJson(const MaterialEntry& entry);
MaterialEntry materialFromJson(const QJsonObject& object);
QJsonArray toJson(const std::vector<MaterialEntry>& entries);
std::vector<MaterialEntry> materialsFromJson(const QJsonArray& array);

// protocol::Message <-> 完整帧十六进制（含帧头），便于跨进程转发。
QString messageToHex(const protocol::Message& message);
bool messageFromHex(const QString& hex, protocol::Message& message);

// quint32 大端长度 + UTF-8 JSON。
QByteArray frame(const QJsonObject& object);

// 流式拆帧：socket 每次 readyRead 的数据喂进来，循环取完整 JSON。
class StreamReader {
public:
    void append(const QByteArray& data);
    bool next(QJsonObject& object);
    void clear();

private:
    QByteArray buffer_;
};

} // namespace syncplayer::fileserver::control
