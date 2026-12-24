#include "syncplayer/observability/JsonLogger.h"

#include <chrono>
#include <cstdio>
#include <ctime>
#include <utility>

namespace syncplayer::observability {
namespace {

std::string escapeJson(const std::string& value)
{
    std::string out;
    out.reserve(value.size() + 8);
    for (const char ch : value) {
        switch (ch) {
        case '\\':
            out += "\\\\";
            break;
        case '"':
            out += "\\\"";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\r':
            out += "\\r";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            if (static_cast<unsigned char>(ch) < 0x20) {
                char buffer[8];
                std::snprintf(buffer, sizeof(buffer), "\\u%04x",
                              static_cast<unsigned>(static_cast<unsigned char>(ch)));
                out += buffer;
            } else {
                out += ch;
            }
            break;
        }
    }
    return out;
}

std::string nowUtcText()
{
    const auto now = std::chrono::system_clock::now();
    const std::time_t seconds = std::chrono::system_clock::to_time_t(now);
    const auto millis = std::chrono::duration_cast<std::chrono::milliseconds>(
                            now.time_since_epoch())
                            .count() %
        1000;
    std::tm utc{};
#if defined(_WIN32)
    gmtime_s(&utc, &seconds);
#else
    gmtime_r(&seconds, &utc);
#endif
    char buffer[40];
    std::snprintf(buffer, sizeof(buffer), "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ",
                  utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday, utc.tm_hour, utc.tm_min,
                  utc.tm_sec, static_cast<int>(millis));
    return buffer;
}

} // namespace

JsonLogger::Field JsonLogger::text(std::string name, const std::string& value)
{
    return Field{std::move(name), '"' + escapeJson(value) + '"'};
}

JsonLogger::Field JsonLogger::number(std::string name, std::int64_t value)
{
    return Field{std::move(name), std::to_string(value)};
}

JsonLogger::Field JsonLogger::boolean(std::string name, bool value)
{
    return Field{std::move(name), value ? "true" : "false"};
}

JsonLogger::JsonLogger(std::size_t capacity)
    : capacity_(capacity == 0 ? 1 : capacity)
{
}

JsonLogger::~JsonLogger()
{
    stop();
}

void JsonLogger::start(const std::string& filePath)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (running_) {
        return;
    }
    if (!filePath.empty()) {
        file_.open(filePath, std::ios::out | std::ios::app);
    }
    stopping_ = false;
    running_ = true;
    writer_ = std::thread([this] { writerLoop(); });
}

void JsonLogger::stop()
{
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!running_) {
            return;
        }
        stopping_ = true;
    }
    cv_.notify_all();
    if (writer_.joinable()) {
        writer_.join();
    }
    std::lock_guard<std::mutex> lock(mutex_);
    running_ = false;
    stopping_ = false;
    queue_.clear();
    if (file_.is_open()) {
        file_.flush();
        file_.close();
    }
}

void JsonLogger::log(const std::string& level,
                     const std::string& event,
                     const std::vector<Field>& fields)
{
    std::string line;
    line.reserve(128 + fields.size() * 32);
    line += "{\"ts\":\"";
    line += nowUtcText();
    line += "\",\"level\":\"";
    line += escapeJson(level);
    line += "\",\"event\":\"";
    line += escapeJson(event);
    line += '"';
    for (const Field& field : fields) {
        line += ",\"";
        line += escapeJson(field.name);
        line += "\":";
        line += field.encodedValue;
    }
    line += "}\n";

    std::lock_guard<std::mutex> lock(mutex_);
    if (!running_) {
        // 未启动时退化为同步输出，避免丢日志。
        std::fwrite(line.data(), 1, line.size(), stdout);
        std::fflush(stdout);
        return;
    }
    if (queue_.size() >= capacity_) {
        dropped_.fetch_add(1);
        return;
    }
    queue_.push_back(std::move(line));
    cv_.notify_one();
}

void JsonLogger::writerLoop()
{
    for (;;) {
        std::string line;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
            if (queue_.empty()) {
                if (stopping_) {
                    break;
                }
                continue;
            }
            line = std::move(queue_.front());
            queue_.pop_front();
        }
        writeLine(line);
    }
}

void JsonLogger::writeLine(const std::string& line)
{
    std::fwrite(line.data(), 1, line.size(), stdout);
    std::fflush(stdout);
    if (file_.is_open()) {
        file_.write(line.data(), static_cast<std::streamsize>(line.size()));
    }
}

} // namespace syncplayer::observability
