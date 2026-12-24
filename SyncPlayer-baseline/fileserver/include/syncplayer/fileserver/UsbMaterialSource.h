#pragma once

#include <QStringList>

namespace syncplayer::fileserver {

// 仅在调用时枚举可移动磁盘，收集各 U 盘 files/ 目录中的媒体素材。
// 不创建定时器、线程或系统事件监听。
QStringList findUsbMaterialFiles();

} // namespace syncplayer::fileserver
