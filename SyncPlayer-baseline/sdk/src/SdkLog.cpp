#include "syncplayer/sdk/SdkLog.h"

#include <mutex>
#include <utility>

namespace syncplayer::sdk {
namespace {

std::mutex& sinkMutex()
{
    static std::mutex mutex;
    return mutex;
}

LogSink& sinkRef()
{
    static LogSink sink;
    return sink;
}

} // namespace

void setLogSink(LogSink sink)
{
    std::lock_guard<std::mutex> lock(sinkMutex());
    sinkRef() = std::move(sink);
}

bool hasLogSink() noexcept
{
    std::lock_guard<std::mutex> lock(sinkMutex());
    return static_cast<bool>(sinkRef());
}

void logMessage(LogLevel level, const std::string& line) noexcept
{
    LogSink sink;
    {
        std::lock_guard<std::mutex> lock(sinkMutex());
        sink = sinkRef();
    }
    if (!sink) {
        return;
    }
    try {
        sink(level, line);
    } catch (...) {
        // 宿主日志系统异常不得影响 SDK 主流程。
    }
}

void logMessage(LogLevel level, const char* tag, const std::string& text) noexcept
{
    std::string line;
    if (tag != nullptr && *tag != '\0') {
        line.reserve(text.size() + 16);
        line.push_back('[');
        line.append(tag);
        line.append("] ");
    }
    line.append(text);
    logMessage(level, line);
}

} // namespace syncplayer::sdk
