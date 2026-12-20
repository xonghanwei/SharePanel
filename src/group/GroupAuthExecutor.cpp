#include "SharePanel/Group/GroupAuthExecutor.h"

#include <utility>

#include "SharePanel/Group/GroupDirectory.h"

namespace sc {

GroupAuthExecutor::GroupAuthExecutor(std::shared_ptr<GroupDirectory> directory,
                                     std::size_t workerCount,
                                     std::size_t maxPending)
    : directory_(std::move(directory)),
      maxPending_(maxPending == 0 ? 1 : maxPending) {
    const std::size_t count = workerCount == 0 ? 1 : workerCount;
    workers_.reserve(count);
    for (std::size_t index = 0; index < count; ++index) {
        workers_.emplace_back([this]() { workerLoop(); });
    }
}

GroupAuthExecutor::~GroupAuthExecutor() {
    stop();
}

bool GroupAuthExecutor::submit(const GroupAuthRequest& request,
                                Callback callback) {
    if (!directory_ || !callback) {
        rejected_.fetch_add(1);
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopping_ || queue_.size() >= maxPending_) {
            rejected_.fetch_add(1);
            return false;
        }
        queue_.push_back(Task{request, std::move(callback)});
    }
    condition_.notify_one();
    return true;
}

std::size_t GroupAuthExecutor::workerCount() const {
    return workers_.size();
}

std::size_t GroupAuthExecutor::pendingCount() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return queue_.size();
}

std::uint64_t GroupAuthExecutor::completedCount() const {
    return completed_.load();
}

std::uint64_t GroupAuthExecutor::rejectedCount() const {
    return rejected_.load();
}

std::uint64_t GroupAuthExecutor::failedCount() const {
    return failed_.load();
}

void GroupAuthExecutor::stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopping_) {
            return;
        }
        stopping_ = true;
    }
    condition_.notify_all();
    for (std::thread& worker : workers_) {
        if (worker.joinable()) {
            worker.join();
        }
    }
    workers_.clear();
}

void GroupAuthExecutor::workerLoop() {
    while (true) {
        Task task;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            condition_.wait(lock,
                            [this]() { return stopping_ || !queue_.empty(); });
            if (queue_.empty()) {
                if (stopping_) {
                    return;
                }
                continue;
            }
            task = std::move(queue_.front());
            queue_.pop_front();
        }

        GroupAuthResult result;
        std::string error;
        result.ok = directory_->authenticate(task.request.account,
                                             task.request.password,
                                             task.request.guid,
                                             task.request.name,
                                             task.request.route,
                                             &result.peer, &error);
        result.error = result.ok ? std::string{} : error;
        if (result.ok) {
            completed_.fetch_add(1);
        } else {
            failed_.fetch_add(1);
        }
        task.callback(result);
    }
}

} // namespace sc
