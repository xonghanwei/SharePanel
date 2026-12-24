#pragma once

#include <cstdint>
#include <functional>
#include <string>

namespace syncplayer::sdk {

// SDK 统一日志等级：宿主把 sink 接到自己的日志系统（如 log::Manager）。
enum class LogLevel : std::uint8_t {
    Debug = 0,
    Info = 1,
    Warning = 2,
    Error = 3,
};

// 线程安全：可在任意线程调用 logMessage；sink 内部应按宿主日志系统的约定排队。
using LogSink = std::function<void(LogLevel, const std::string&)>;

// 安装统一输出口；传入空函数即关闭。重复安装会替换旧 sink。
void setLogSink(LogSink sink);
bool hasLogSink() noexcept;

// 无 sink 时静默丢弃，不打印、不抛异常。
void logMessage(LogLevel level, const std::string& line) noexcept;
void logMessage(LogLevel level, const char* tag, const std::string& text) noexcept;

} // namespace syncplayer::sdk
