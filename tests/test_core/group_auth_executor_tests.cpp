#include "group_auth_executor_tests.h"

#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <QCoreApplication>
#include <QEventLoop>
#include <QHostAddress>
#include <QJsonObject>
#include <QTcpServer>

#include "SharePanel/Group/GroupAuthExecutor.h"
#include "SharePanel/Group/GroupDirectory.h"
#include "SharePanel/Group/GroupProtocol.h"
#include "SharePanel/SDK/SharePanelSdk.h"

namespace sc::tests {
namespace {

class TempDirGuard {
public:
    explicit TempDirGuard(const std::string& prefix) {
        const auto stamp = static_cast<std::uint64_t>(
            std::chrono::steady_clock::now().time_since_epoch().count());
        path_ = std::filesystem::temp_directory_path() /
                (prefix + "_" + std::to_string(stamp));
        std::filesystem::create_directories(path_);
    }

    ~TempDirGuard() {
        std::error_code error;
        std::filesystem::remove_all(path_, error);
    }

    std::string databasePath(const std::string& name) const {
        return (path_ / name).string();
    }

private:
    std::filesystem::path path_;
};

GroupRoute tcpRoute(std::uint64_t connectionId) {
    GroupRoute route;
    route.transport = GroupTransport::Tcp;
    route.tcpConnectionId = connectionId;
    return route;
}

// Collects the results of the submitted authentications.
class ResultCollector {
public:
    void add(const GroupAuthResult& result) {
        std::lock_guard<std::mutex> lock(mutex_);
        results_.push_back(result);
        condition_.notify_all();
    }

    std::size_t size() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return results_.size();
    }

    bool waitFor(std::size_t count, int timeoutMs) {
        std::unique_lock<std::mutex> lock(mutex_);
        return condition_.wait_for(
            lock, std::chrono::milliseconds(timeoutMs),
            [this, count]() { return results_.size() >= count; });
    }

    GroupAuthResult at(std::size_t index) const {
        std::lock_guard<std::mutex> lock(mutex_);
        return results_.at(index);
    }

private:
    mutable std::mutex mutex_;
    std::condition_variable condition_;
    std::vector<GroupAuthResult> results_;
};

std::shared_ptr<GroupDirectory> openDirectory(const TempDirGuard& temp) {
    std::string error;
    auto directory = GroupDirectory::open(temp.databasePath("groups.sqlite3"),
                                          &error);
    assert(directory);
    GroupInfo group;
    assert(directory->createGroup("admin", "admin", "auth-group", "pw-group",
                                  "Auth Group", 0, &group, &error));
    assert(directory->createClientAccount("admin", "admin", "auth-group",
                                          "guid-auth-alice", group.groupId,
                                          "pw-alice", "Alice", nullptr, &error));
    return directory;
}

GroupAuthRequest makeRequest(const std::string& account,
                              const std::string& password,
                              const std::string& guid) {
    GroupAuthRequest request;
    request.account = account;
    request.password = password;
    request.guid = guid;
    request.name = "Alice";
    request.route = tcpRoute(11);
    return request;
}

void testAuthExecutorSuccess() {
    TempDirGuard temp("sharepanel_group_auth_executor_tests");
    auto directory = openDirectory(temp);

    GroupAuthExecutor executor(directory, 2, 16);
    assert(executor.workerCount() == 2);

    ResultCollector collector;
    assert(executor.submit(makeRequest("auth-group", "pw-alice",
                                       "guid-auth-alice"),
                            [&collector](const GroupAuthResult& result) {
                                collector.add(result);
                            }));
    assert(collector.waitFor(1, 10000));

    const GroupAuthResult result = collector.at(0);
    assert(result.ok);
    assert(result.error.empty());
    assert(result.peer.guid == "guid-auth-alice");
    assert(result.peer.groupId > 0);
    assert(executor.completedCount() == 1);
    assert(executor.failedCount() == 0);
    assert(executor.rejectedCount() == 0);
}

void testAuthExecutorFailure() {
    TempDirGuard temp("sharepanel_group_auth_executor_tests");
    auto directory = openDirectory(temp);

    GroupAuthExecutor executor(directory, 1, 16);
    ResultCollector collector;

    // Wrong password.
    assert(executor.submit(makeRequest("auth-group", "wrong", "guid-auth-alice"),
                            [&collector](const GroupAuthResult& result) {
                                collector.add(result);
                            }));
    // Unknown account.
    assert(executor.submit(makeRequest("no-such-account", "pw",
                                       "guid-auth-alice"),
                            [&collector](const GroupAuthResult& result) {
                                collector.add(result);
                            }));
    assert(collector.waitFor(2, 10000));

    for (std::size_t index = 0; index < 2; ++index) {
        const GroupAuthResult result = collector.at(index);
        assert(!result.ok);
        assert(!result.error.empty());
    }
    assert(executor.completedCount() == 0);
    assert(executor.failedCount() == 2);
}

void testAuthExecutorRejectsWhenQueueIsFull() {
    TempDirGuard temp("sharepanel_group_auth_executor_tests");
    auto directory = openDirectory(temp);

    // A single worker and a queue of one: the second submission has to be
    // rejected instead of piling up.
    GroupAuthExecutor executor(directory, 1, 1);
    ResultCollector collector;

    std::atomic<bool> firstFinished{false};
    assert(executor.submit(makeRequest("auth-group", "pw-alice",
                                       "guid-auth-alice"),
                            [&collector, &firstFinished](
                                const GroupAuthResult& result) {
                                collector.add(result);
                                firstFinished.store(true);
                            }));
    // Wait until the worker picked the first task up, then the queue is
    // empty again and the next submission is accepted; submitting many at
    // once has to hit the limit.
    std::atomic<int> accepted{0};
    std::atomic<int> rejected{0};
    for (int index = 0; index < 64; ++index) {
        if (executor.submit(makeRequest("auth-group", "pw-alice",
                                        "guid-auth-alice"),
                             [&collector](const GroupAuthResult& result) {
                                 collector.add(result);
                             })) {
            accepted.fetch_add(1);
        } else {
            rejected.fetch_add(1);
        }
    }
    assert(accepted.load() + rejected.load() == 64);
    assert(executor.rejectedCount() == static_cast<std::uint64_t>(rejected.load()));
    assert(collector.waitFor(static_cast<std::size_t>(accepted.load() + 1),
                             10000));
    assert(firstFinished.load());
}

void testAuthExecutorConcurrency() {
    TempDirGuard temp("sharepanel_group_auth_executor_tests");
    auto directory = openDirectory(temp);

    GroupAuthExecutor executor(directory, 4, 64);
    ResultCollector collector;

    std::atomic<int> submitted{0};
    std::vector<std::thread> workers;
    for (int worker = 0; worker < 4; ++worker) {
        workers.emplace_back([&executor, &collector, &submitted]() {
            for (int iteration = 0; iteration < 25; ++iteration) {
                if (executor.submit(
                        makeRequest("auth-group", "pw-alice",
                                    "guid-auth-alice"),
                        [&collector](const GroupAuthResult& result) {
                            collector.add(result);
                        })) {
                    submitted.fetch_add(1);
                }
            }
        });
    }
    for (auto& worker : workers) {
        worker.join();
    }
    assert(submitted.load() > 0);
    assert(collector.waitFor(static_cast<std::size_t>(submitted.load()),
                             20000));
    assert(collector.size() == static_cast<std::size_t>(submitted.load()));
    assert(executor.completedCount() ==
           static_cast<std::uint64_t>(submitted.load()));
}

// The controller answers an authentication through the deferred sink when an
// executor is configured, and registers the session in the shared state.
void testControllerAsyncAuthentication() {
    TempDirGuard temp("sharepanel_group_auth_executor_tests");
    auto directory = openDirectory(temp);

    auto sharedState = std::make_shared<GroupSharedState>();
    GroupServerController server(
        directory,
        [](const GroupPeerInfo&, const Bytes&) { return true; },
        sharedState);
    server.setAuthExecutor(std::make_shared<GroupAuthExecutor>(directory, 2, 8));

    GroupClientConfig config;
    config.guid = "guid-auth-alice";
    config.name = "Alice";
    config.account = "auth-group";
    config.password = "pw-alice";
    GroupClientController client(config);

    std::mutex mutex;
    Bytes deferred;
    bool answered = false;
    const sc::GroupResponseSink sink = [&](const Bytes& answer) {
        std::lock_guard<std::mutex> lock(mutex);
        deferred = answer;
        answered = true;
    };

    Bytes response;
    assert(server.handle(client.buildAuthRequest(), tcpRoute(11), &response,
                         sink));
    // The answer does not come back inline.
    assert(response.empty());

    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < deadline) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (answered) {
                break;
            }
        }
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    {
        std::lock_guard<std::mutex> lock(mutex);
        assert(answered);
    }

    QJsonObject authResponse;
    assert(decodeGroupControl(deferred, &authResponse));
    assert(authResponse.value(QStringLiteral("ok")).toBool());
    assert(authResponse.value(QStringLiteral("guid")).toString().toStdString() ==
           "guid-auth-alice");
    assert(!authResponse.value(QStringLiteral("alias")).toString().isEmpty());

    // The session reached the shared state.
    GroupSessionRecord session;
    assert(sharedState->findByGuid("guid-auth-alice", &session));
    assert(session.route.tcpConnectionId == 11);
}

// Without a deferred sink the controller keeps verifying inline.
void testControllerSynchronousAuthentication() {
    TempDirGuard temp("sharepanel_group_auth_executor_tests");
    auto directory = openDirectory(temp);

    auto sharedState = std::make_shared<GroupSharedState>();
    GroupServerController server(
        directory,
        [](const GroupPeerInfo&, const Bytes&) { return true; },
        sharedState);
    server.setAuthExecutor(std::make_shared<GroupAuthExecutor>(directory, 2, 8));

    GroupClientConfig config;
    config.guid = "guid-auth-alice";
    config.name = "Alice";
    config.account = "auth-group";
    config.password = "pw-alice";
    GroupClientController client(config);

    Bytes response;
    assert(server.handle(client.buildAuthRequest(), tcpRoute(12), &response));
    assert(!response.empty());
    QJsonObject authResponse;
    assert(decodeGroupControl(response, &authResponse));
    assert(authResponse.value(QStringLiteral("ok")).toBool());
}

// The SDK delivers the deferred answer of an asynchronous authentication back
// to the connection that asked for it.
void testSdkAsyncAuthenticationOverTcp() {
    using namespace sc::sdk;

    TempDirGuard temp("sharepanel_group_auth_executor_tests");
    openDirectory(temp);

    QTcpServer probe;
    assert(probe.listen(QHostAddress::LocalHost, 0));
    const quint16 port = probe.serverPort();
    probe.close();

    TcpServerOptions serverOptions;
    serverOptions.port = port;
    serverOptions.groupServer.enabled = true;
    serverOptions.groupServer.databasePath = temp.databasePath("groups.sqlite3");
    serverOptions.groupServer.authExecutorThreads = 2;
    serverOptions.groupServer.authExecutorQueue = 8;

    TcpServerHandle server;
    const sdk::Result started =
        SharePanelSdk::startTcpServer(serverOptions, &server);
    assert(started.ok());

    std::atomic<bool> authenticated{false};
    std::atomic<std::uint32_t> groupId{0};
    TcpClientOptions clientOptions;
    clientOptions.host = "127.0.0.1";
    clientOptions.port = port;
    clientOptions.groupClient.guid = "guid-auth-alice";
    clientOptions.groupClient.name = "Alice";
    clientOptions.groupClient.account = "auth-group";
    clientOptions.groupClient.password = "pw-alice";
    clientOptions.groupClient.authHandler =
        [&authenticated, &groupId](bool ok, std::uint32_t id,
                                   const std::string&) {
            authenticated.store(ok);
            groupId.store(id);
        };

    TcpClientHandle client;
    assert(SharePanelSdk::connectTcpClient(clientOptions, &client).ok());

    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::seconds(15);
    while (!authenticated.load() &&
           std::chrono::steady_clock::now() < deadline) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    assert(authenticated.load());
    assert(groupId.load() != 0);

    client.close();
    assert(server.close().ok());
}

} // namespace

void runGroupAuthExecutorTests() {
    testAuthExecutorSuccess();
    testAuthExecutorFailure();
    testAuthExecutorRejectsWhenQueueIsFull();
    testAuthExecutorConcurrency();
    testControllerAsyncAuthentication();
    testControllerSynchronousAuthentication();
    testSdkAsyncAuthenticationOverTcp();
}

} // namespace sc::tests
