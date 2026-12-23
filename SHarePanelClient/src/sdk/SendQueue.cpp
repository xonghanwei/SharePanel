#include "SharePanel/SDK/SharePanelClientSdk.h"

#include <chrono>
#include <cstring>
#include <utility>

#include "SharePanel/Core/BusinessPayloadCodec.h"

namespace sc {
namespace sdk {
namespace {

std::uint64_t nowUs() {
    using clock = std::chrono::steady_clock;
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            clock::now().time_since_epoch())
            .count());
}

} // namespace

SendQueue::SendQueue(SendQueueSender sender)
    : sender_(std::move(sender)) {}

SendQueue::~SendQueue() {
    stop();
}

bool SendQueue::start() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopping_) {
            return false;
        }
        if (state_ == SendQueueState::Running) {
            return true;
        }
        state_ = SendQueueState::Running;
        if (!worker_.joinable()) {
            worker_ = std::thread(&SendQueue::run, this);
        }
    }
    cv_.notify_all();
    return true;
}

void SendQueue::stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (state_ == SendQueueState::Stopped && !worker_.joinable()) {
            return;
        }
        stopping_ = true;
        state_ = SendQueueState::Stopped;
    }
    cv_.notify_all();
    if (worker_.joinable()) {
        worker_.join();
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = false;
    }
}

bool SendQueue::pause() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (state_ != SendQueueState::Running) {
            return false;
        }
        state_ = SendQueueState::Paused;
    }
    cv_.notify_all();
    return true;
}

bool SendQueue::resume() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (state_ != SendQueueState::Paused || stopping_) {
            return false;
        }
        state_ = SendQueueState::Running;
    }
    cv_.notify_all();
    return true;
}

void SendQueue::clear() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        tasks_.clear();
    }
    cv_.notify_all();
}

std::uint64_t SendQueue::enqueue(const PayloadDataset& payload,
                                 const SendQueueOptions& options,
                                 const SendQueueRequest& request) {
    if (!sender_ || payload.sections.empty()) {
        return 0;
    }

    Task task;
    task.id = nextTaskId_++;
    task.payload = payload;
    task.request = request;
    task.options = options;
    task.nextSendUs =
        nowUs() + static_cast<std::uint64_t>(options.delayMs) * 1000ull;

    const auto id = task.id;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        tasks_.push_back(std::move(task));
        ++stats_.enqueued;
    }
    cv_.notify_all();
    return id;
}

std::uint64_t SendQueue::enqueue(const Bytes& payload,
                                 const SendQueueOptions& options,
                                 const SendQueueRequest& request) {
    return enqueue(BusinessPayloadCodec::makeSimple(payload,
                                                    PayloadEncoding::Raw),
                   options, request);
}

std::uint64_t SendQueue::enqueue(const std::string& payload,
                                 const SendQueueOptions& options,
                                 const SendQueueRequest& request) {
    Bytes body(payload.size());
    if (!payload.empty()) {
        std::memcpy(body.data(), payload.data(), payload.size());
    }
    return enqueue(body, options, request);
}

bool SendQueue::cancel(std::uint64_t taskId) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto it = tasks_.begin(); it != tasks_.end(); ++it) {
            if (it->id == taskId) {
                tasks_.erase(it);
                ++stats_.cancelled;
                cv_.notify_all();
                return true;
            }
        }
    }
    return false;
}

SendQueueStats SendQueue::stats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    SendQueueStats result = stats_;
    result.pending = tasks_.size();
    result.state = state_;
    return result;
}

void SendQueue::run() {
    while (true) {
        std::unique_lock<std::mutex> lock(mutex_);
        cv_.wait(lock, [this]() {
            return stopping_ ||
                   (state_ == SendQueueState::Running && !tasks_.empty());
        });
        if (stopping_) {
            return;
        }
        if (state_ != SendQueueState::Running || tasks_.empty()) {
            continue;
        }

        auto& next = tasks_.front();
        const auto currentUs = nowUs();
        if (currentUs < next.nextSendUs) {
            const auto waitUs = next.nextSendUs - currentUs;
            cv_.wait_for(lock,
                         std::chrono::milliseconds((waitUs + 999) / 1000),
                         [this]() {
                             return stopping_ ||
                                    state_ != SendQueueState::Running ||
                                    tasks_.empty() ||
                                    nowUs() >= tasks_.front().nextSendUs;
                         });
            continue;
        }

        const Task current = next;
        lock.unlock();

        const Result result = sender_(current.payload, current.request);
        const bool sent = result.ok();

        lock.lock();
        if (tasks_.empty() || tasks_.front().id != current.id) {
            continue;
        }

        auto& active = tasks_.front();
        if (sent) {
            ++stats_.sent;
            ++active.sent;
        } else {
            ++stats_.failed;
        }

        if (active.options.count != 0 &&
            active.sent >= active.options.count) {
            tasks_.pop_front();
        } else {
            active.nextSendUs =
                nowUs() +
                static_cast<std::uint64_t>(active.options.intervalMs) * 1000ull;
        }
    }
}

} // namespace sdk
} // namespace sc
