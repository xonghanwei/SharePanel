#include "persistence_tests.h"

#include <cassert>
#include <chrono>
#include <filesystem>
#include <initializer_list>
#include <memory>
#include <string>
#include <utility>

#include "SharePanel/Core/DataTransform.h"
#include "SharePanel/Persistence/OutboxInbox.h"

namespace sc::tests {
namespace {

namespace fs = std::filesystem;
using namespace sc::persistence;

struct TempDirGuard {
    fs::path path;
    explicit TempDirGuard(fs::path p) : path(std::move(p)) {}
    ~TempDirGuard() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

TempDirGuard makeTempDir() {
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    fs::path dir = fs::temp_directory_path() /
                   ("sharepanel_persistence_tests_" + std::to_string(stamp));
    fs::create_directories(dir);
    return TempDirGuard(dir);
}

Bytes bytes(std::initializer_list<int> values) {
    Bytes out;
    for (int value : values) out.push_back(static_cast<std::uint8_t>(value));
    return out;
}

SyncRecord makeRecord(std::string id, std::string stream, Bytes payload,
                      std::uint64_t createdUs) {
    SyncRecord record;
    record.envelopeId = std::move(id);
    record.streamKey = std::move(stream);
    record.payload = std::move(payload);
    record.createdUs = createdUs;
    record.flags = 0x10;
    return record;
}

void testOutboxFileReplay() {
    TempDirGuard guard = makeTempDir();
    FileOutboxInbox journal(guard.path);

    const auto first = makeRecord("env-1", "stream-a", bytes({1, 2, 3, 4}), 100);
    assert(journal.enqueue(first) == PersistenceStatus::Ok);
    assert(journal.enqueue(first) == PersistenceStatus::Duplicate);

    auto all = journal.peek(0);
    assert(all.ok());
    assert(all.value.size() == 1);
    assert(all.value[0].envelopeId == "env-1");
    assert(all.value[0].payload == first.payload);
    assert(all.value[0].flags == first.flags);

    assert(journal.markAttempted("env-1", 200) == PersistenceStatus::Ok);
    auto attempted = journal.peek(0);
    assert(attempted.ok() && attempted.value.size() == 1);
    assert(attempted.value[0].attempts == 1);
    assert(attempted.value[0].lastAttemptUs == 200);

    const auto second = makeRecord("env-2", "stream-b", bytes({9, 9, 8}), 50);
    assert(journal.enqueue(second) == PersistenceStatus::Ok);
    auto sorted = journal.peek(0);
    assert(sorted.ok() && sorted.value.size() == 2);
    assert(sorted.value[0].envelopeId == "env-2");
    assert(sorted.value[1].envelopeId == "env-1");
    auto limited = journal.peek(1);
    assert(limited.ok() && limited.value.size() == 1);
    assert(limited.value[0].envelopeId == "env-2");

    assert(journal.remove("env-1") == PersistenceStatus::Ok);
    assert(journal.remove("env-1") == PersistenceStatus::NotFound);
    assert(journal.peek(0).value.size() == 1);
    assert(journal.clear() == PersistenceStatus::Ok);
    assert(journal.peek(0).value.empty());
}

void testInboxIdempotency() {
    TempDirGuard guard = makeTempDir();
    FileOutboxInbox journal(guard.path);

    assert(journal.rememberProcessed("env-x", 1000) == PersistenceStatus::Ok);
    auto seen = journal.hasProcessed("env-x");
    assert(seen.ok() && seen.value);
    assert(journal.rememberProcessed("env-x", 1001) == PersistenceStatus::Duplicate);

    auto unseen = journal.hasProcessed("env-y");
    assert(unseen.ok() && !unseen.value);
    assert(journal.clearProcessed() == PersistenceStatus::Ok);
    auto cleared = journal.hasProcessed("env-x");
    assert(cleared.ok() && !cleared.value);
}

void testRleRoundTrip() {
    RleTransform rle(1024);
    const Bytes input = bytes({1, 1, 1, 1, 2, 2, 3, 4, 4, 4, 5});
    auto encoded = rle.encode(input);
    assert(encoded.ok());
    assert(!encoded.value.empty());
    auto again = rle.encode(input);
    assert(again.ok() && again.value == encoded.value);
    auto decoded = rle.decode(encoded.value);
    assert(decoded.ok() && decoded.value == input);

    auto empty = rle.encode(Bytes{});
    assert(empty.ok() && empty.value.empty());
    auto emptyDecoded = rle.decode(Bytes{});
    assert(emptyDecoded.ok() && emptyDecoded.value.empty());

    Bytes longRun(300, 7);
    auto longEncoded = rle.encode(longRun);
    assert(longEncoded.ok());
    auto longDecoded = rle.decode(longEncoded.value);
    assert(longDecoded.ok() && longDecoded.value == longRun);

    RleTransform small(4);
    assert(small.encode(bytes({1, 2, 3, 4, 5})).status ==
           TransformStatus::InvalidArgument);
    assert(small.decode(bytes({1})).status == TransformStatus::InvalidData);
    assert(small.decode(bytes({1, 0})).status == TransformStatus::InvalidData);
}

void testTransformChain() {
    const Bytes input = bytes({5, 5, 5, 6, 7, 7, 8, 8, 8, 8});

    DataTransformChain chain;
    chain.add(std::make_shared<PassthroughTransform>());
    chain.add(std::make_shared<RleTransform>(256));
    chain.add(std::make_shared<PassthroughTransform>());
    assert(chain.size() == 3);

    auto encoded = chain.encode(input);
    assert(encoded.ok());
    RleTransform directRle(256);
    auto direct = directRle.encode(input);
    assert(direct.ok() && encoded.value == direct.value);
    auto decoded = chain.decode(encoded.value);
    assert(decoded.ok() && decoded.value == input);

    DataTransformChain twice;
    twice.add(std::make_shared<RleTransform>(256));
    twice.add(std::make_shared<RleTransform>(1024));
    auto twiceEncoded = twice.encode(input);
    assert(twiceEncoded.ok());
    auto twiceDecoded = twice.decode(twiceEncoded.value);
    assert(twiceDecoded.ok() && twiceDecoded.value == input);

    NullCipher cipher;
    auto encrypted = cipher.encrypt(input);
    assert(encrypted.ok() && encrypted.value == input);
    auto decrypted = cipher.decrypt(encrypted.value);
    assert(decrypted.ok() && decrypted.value == input);
}

} // namespace

void runPersistenceTests() {
    testOutboxFileReplay();
    testInboxIdempotency();
    testRleRoundTrip();
    testTransformChain();
}

} // namespace sc::tests
