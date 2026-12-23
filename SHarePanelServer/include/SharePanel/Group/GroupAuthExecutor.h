#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "SharePanel/Group/GroupTypes.h"

namespace sc {

class GroupDirectory;

// The credentials a group client presents when it connects.
struct GroupAuthRequest {
    std::string account;
    std::string password;
    std::string guid;
    std::string name;
    GroupRoute route;
};

struct GroupAuthResult {
    bool ok = false;
    GroupPeerInfo peer;
    std::string error;
};

// Verifies the credentials of group clients outside of the network event loop.
//
// The group password is stored as an iterated SHA-256 digest, so verifying it
// costs far more than the rest of the request handling. Doing that inline
// stalls the heartbeat and the other traffic of every client of the group.
// The executor runs the check on a bounded pool of worker threads and reports
// the result through the callback, which runs on the worker thread as well.
//
// The callback must therefore be safe to call from a foreign thread; the SDK
// marshals the answer back to the network thread.
class GroupAuthExecutor final {
public:
    using Callback = std::function<void(const GroupAuthResult&)>;

    // `workerCount` is the number of worker threads, `maxPending` the number
    // of authentications that may wait in the queue at the same time.
    GroupAuthExecutor(std::shared_ptr<GroupDirectory> directory,
                      std::size_t workerCount = 4,
                      std::size_t maxPending = 256);
    ~GroupAuthExecutor();

    GroupAuthExecutor(const GroupAuthExecutor&) = delete;
    GroupAuthExecutor& operator=(const GroupAuthExecutor&) = delete;

    // Queues a credential check. Returns false when the queue is full or the
    // executor is stopping; the caller has to reject the client instead of
    // waiting for a result that will never arrive.
    bool submit(const GroupAuthRequest& request, Callback callback);

    std::size_t workerCount() const;
    std::size_t pendingCount() const;
    std::uint64_t completedCount() const;
    std::uint64_t rejectedCount() const;
    std::uint64_t failedCount() const;

    // Stops the workers. The requests that are still queued are finished
    // before the call returns.
    void stop();

private:
    struct Task {
        GroupAuthRequest request;
        Callback callback;
    };

    void workerLoop();

    std::shared_ptr<GroupDirectory> directory_;
    std::size_t maxPending_ = 1;
    std::vector<std::thread> workers_;
    std::deque<Task> queue_;
    mutable std::mutex mutex_;
    std::condition_variable condition_;
    std::atomic<std::uint64_t> completed_{0};
    std::atomic<std::uint64_t> rejected_{0};
    std::atomic<std::uint64_t> failed_{0};
    bool stopping_ = false;
};

} // namespace sc
