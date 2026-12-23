#include "send_queue_tests.h"

#include <cassert>
#include <chrono>
#include <iostream>
#include <mutex>
#include <thread>
#include <vector>

#include "SharePanel/SDK/SharePanelClientSdk.h"

namespace sc::tests {
namespace {

std::uint64_t nowMs() {
    using clock = std::chrono::steady_clock;
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            clock::now().time_since_epoch())
            .count());
}

struct SentRecord {
    std::uint64_t atMs = 0;
    sc::Bytes body;
};

} // namespace

void runSendQueueTests() {
    using namespace sc::sdk;

    std::mutex mutex;
    std::vector<SentRecord> records;

    SendQueue queue([&mutex, &records](const PayloadDataset& payload,
                                       const SendQueueRequest&) {
        const Bytes body = payload.sections.empty()
                               ? Bytes{}
                               : payload.sections.front().value;
        std::lock_guard<std::mutex> lock(mutex);
        records.push_back(SentRecord{nowMs(), body});
        return sc::sdk::Result{};
    });

    assert(queue.start());
    assert(queue.stats().state == SendQueueState::Running);

    const auto countedId = queue.enqueue(Bytes{1, 2, 3}, {3, 40, 0});
    assert(countedId != 0);

    auto waitForCount = [&mutex, &records](std::size_t expected) {
        for (int i = 0; i < 200; ++i) {
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (records.size() >= expected) {
                    return true;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return false;
    };

    assert(waitForCount(3));
    {
        std::lock_guard<std::mutex> lock(mutex);
        assert(records.size() == 3);
        assert((records[0].body == Bytes{1, 2, 3}));
        assert(records[1].atMs >= records[0].atMs + 30);
        assert(records[2].atMs >= records[1].atMs + 30);
    }

    const auto stats = queue.stats();
    assert(stats.sent == 3);
    assert(stats.failed == 0);
    assert(stats.pending == 0);

    const auto infiniteId = queue.enqueue(Bytes{9}, {0, 30, 0});
    assert(infiniteId != 0);
    assert(waitForCount(5));

    assert(queue.pause());
    std::size_t pausedCount = 0;
    {
        std::lock_guard<std::mutex> lock(mutex);
        pausedCount = records.size();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    {
        std::lock_guard<std::mutex> lock(mutex);
        assert(records.size() == pausedCount);
    }

    assert(queue.resume());
    assert(waitForCount(pausedCount + 1));
    assert(queue.cancel(infiniteId));

    std::size_t afterCancel = 0;
    {
        std::lock_guard<std::mutex> lock(mutex);
        afterCancel = records.size();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    {
        std::lock_guard<std::mutex> lock(mutex);
        assert(records.size() == afterCancel);
    }

    const auto cancelledStats = queue.stats();
    assert(cancelledStats.cancelled == 1);

    queue.stop();
    assert(queue.stats().state == SendQueueState::Stopped);

    std::cout << "Send queue tests passed" << std::endl;
}

} // namespace sc::tests
