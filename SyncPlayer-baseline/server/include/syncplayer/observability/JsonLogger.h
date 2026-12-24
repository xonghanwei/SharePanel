#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace syncplayer::observability {

// 有界异步 JSON Lines 日志：写 stdout（可选同时写文件）。
// 队列满时丢弃新记录并计数，绝不阻塞调用线程（尤其是房间提交线程）。
// 禁止写入 token、管理密钥与素材内容。
class JsonLogger {
public:
    struct Field {
        std::string name;
        std::string encodedValue;
    };

    static Field text(std::string name, const std::string& value);
    static Field number(std::string name, std::int64_t value);
    static Field boolean(std::string name, bool value);

    explicit JsonLogger(std::size_t capacity = 4096);
    ~JsonLogger();

    JsonLogger(const JsonLogger&) = delete;
    JsonLogger& operator=(const JsonLogger&) = delete;

    // filePath 为空时只写 stdout；重复 start 视为无操作。
    void start(const std::string& filePath = {});
    void stop();

    void log(const std::string& level,
             const std::string& event,
             const std::vector<Field>& fields = {});

    std::uint64_t dropped() const noexcept { return dropped_.load(); }

private:
    void writerLoop();
    void writeLine(const std::string& line);

    const std::size_t capacity_;
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<std::string> queue_;
    std::ofstream file_;
    std::thread writer_;
    bool running_ = false;
    bool stopping_ = false;
    std::atomic<std::uint64_t> dropped_{0};
};

} // namespace syncplayer::observability
