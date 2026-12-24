#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "syncplayer/protocol/MessageValidator.h"
#include "syncplayer/protocol/WireCodec.h"

using namespace syncplayer::protocol;

namespace {

int g_failures = 0;

void check(bool condition, const char* expression, int line)
{
    if (!condition) {
        std::printf("FAIL line %d: %s\n", line, expression);
        ++g_failures;
    }
}

#define CHECK(expr) check((expr), #expr, __LINE__)

void checkDecodeError(const std::vector<std::uint8_t>& bytes, WireError expected, int line)
{
    const MessageDecodeResult result = decodeMessage(ByteView(bytes));
    if (result.status.ok() || result.status.code != expected) {
        std::printf("FAIL line %d: expected decode error %d, got %d (%s)\n",
                    line,
                    static_cast<int>(expected),
                    static_cast<int>(result.status.code),
                    result.status.detail.c_str());
        ++g_failures;
    }
}

#define CHECK_DECODE_ERROR(bytes, expected) checkDecodeError((bytes), (expected), __LINE__)

void checkValid(const Message& message, const char* label, int line)
{
    const WireStatus status = validateMessage(message);
    if (!status.ok()) {
        std::printf("FAIL line %d: expected valid %s (%s)\n",
                    line,
                    label,
                    status.detail.c_str());
        ++g_failures;
    }
}

void checkInvalid(const Message& message, const char* label, int line)
{
    const WireStatus status = validateMessage(message);
    if (status.ok()) {
        std::printf("FAIL line %d: expected invalid %s\n", line, label);
        ++g_failures;
    }
}

#define CHECK_VALID(message) checkValid((message), #message, __LINE__)
#define CHECK_INVALID(message) checkInvalid((message), #message, __LINE__)

constexpr Token kToken = 0x1122334455667788ULL;

std::string hash64()
{
    return std::string(64, 'a');
}

std::vector<std::uint8_t> encodeBytes(const Message& message)
{
    std::vector<std::uint8_t> bytes;
    const WireStatus status = encodeMessage(message, bytes);
    CHECK(status.ok());
    return bytes;
}

std::vector<std::uint8_t> makeFrame(MessageType type,
                                    const std::vector<std::uint8_t>& payload,
                                    std::uint8_t minor = 0)
{
    std::vector<std::uint8_t> frame;
    const WireStatus status = encodeFrame(type, ByteView(payload), 0, minor, frame);
    CHECK(status.ok());
    return frame;
}

AuthBlock replicaAuth()
{
    return AuthBlock{1, Role::Replica, 3, kToken};
}

AuthBlock hostAuth()
{
    return AuthBlock{1, Role::Host, 0, kToken};
}

JoinRequest sampleJoinRequest()
{
    JoinRequest message;
    message.roomId = 0x0102030405060708ULL;
    message.role = Role::Replica;
    message.sessionId = kUnassignedSessionId;
    message.mac = "AA:BB:CC:DD:EE:FF";
    message.name = "\xE5\x88\x86\xE6\x92\xAD\x31";
    return message;
}

std::vector<Message> sampleMessages()
{
    const std::string hash = hash64();
    std::vector<Message> messages;

    messages.push_back(sampleJoinRequest());

    JoinReply joinReply;
    joinReply.result = JoinResultCode::Ok;
    joinReply.roomId = 1;
    joinReply.sessionId = 3;
    joinReply.token = kToken;
    joinReply.epoch = 1;
    messages.push_back(joinReply);

    ResumeRequest resume;
    resume.auth = replicaAuth();
    resume.epoch = 1;
    resume.lastControlRev = 42;
    messages.push_back(resume);

    ResumeReply resumeReply;
    resumeReply.result = JoinResultCode::Ok;
    resumeReply.roomId = 1;
    resumeReply.sessionId = 3;
    resumeReply.token = kToken;
    resumeReply.epoch = 1;
    resumeReply.controlRev = 42;
    resumeReply.playbackId = 7;
    resumeReply.phase = Phase::Playing;
    messages.push_back(resumeReply);

    LeaveRequest leave;
    leave.auth = replicaAuth();
    messages.push_back(leave);

    LeaveReply leaveReply;
    leaveReply.result = LeaveResultCode::Ok;
    messages.push_back(leaveReply);

    Redirect redirect;
    redirect.nodeId = "node-2";
    redirect.host = "192.168.1.2";
    redirect.port = 8600;
    redirect.epoch = 1;
    messages.push_back(redirect);

    ErrorReply error;
    error.code = ErrorCode::BadRequest;
    error.retryable = true;
    error.retryAfterMs = 1500;
    error.epoch = 1;
    error.message = "busy";
    messages.push_back(error);

    HeartbeatQuery query;
    query.roundId = 7;
    query.queryMask = 0x81;
    messages.push_back(query);

    HeartbeatReply reply;
    reply.roundId = 7;
    reply.replyMask = 0x80;
    messages.push_back(reply);

    ClockSyncRequest clockRequest;
    clockRequest.t0 = 123;
    messages.push_back(clockRequest);

    ClockSyncReply clockReply;
    clockReply.t0 = 100;
    clockReply.t1 = 110;
    clockReply.t2 = 120;
    messages.push_back(clockReply);

    RoomSnapshot snapshot;
    snapshot.epoch = 1;
    snapshot.playbackId = 7;
    snapshot.phase = Phase::Playing;
    snapshot.controlRev = 42;
    snapshot.materialId = "mat-1";
    snapshot.materialHash = hash;
    snapshot.playlistRevision = 3;
    snapshot.positionUs = 250000;
    snapshot.playing = true;
    snapshot.muted = false;
    snapshot.volume = 75;
    snapshot.expectedMask = 0x80;
    snapshot.readyMask = 0x80;
    snapshot.stoppedMask = 0;
    messages.push_back(snapshot);

    ResyncRequest resync;
    resync.auth = replicaAuth();
    resync.epoch = 1;
    resync.lastControlRev = 42;
    messages.push_back(resync);

    Prepare prepare;
    prepare.epoch = 1;
    prepare.playbackId = 7;
    prepare.materialId = "mat-1";
    prepare.materialHash = hash;
    prepare.lightingHash = hash;
    prepare.lightingId = "lg-0001";
    prepare.lightingSizeBytes = 12345;
    prepare.playlistRevision = 3;
    prepare.startPositionUs = 0;
    prepare.expectedMask = 0x81;
    messages.push_back(prepare);

    Ready ready;
    ready.auth = replicaAuth();
    ready.epoch = 1;
    ready.playbackId = 7;
    ready.materialHash = hash;
    ready.lightingHash = hash;
    ready.lightingId = "lg-0001";
    ready.lightingSizeBytes = 12345;
    ready.ready = true;
    messages.push_back(ready);

    AllReady allReady;
    allReady.epoch = 1;
    allReady.playbackId = 7;
    allReady.readyMask = 0x80;
    messages.push_back(allReady);

    Scheduled scheduled;
    scheduled.epoch = 1;
    scheduled.playbackId = 7;
    scheduled.startAtHostMonoUs = 1000000;
    scheduled.startPositionUs = 0;
    messages.push_back(scheduled);

    Stopped stopped;
    stopped.auth = replicaAuth();
    stopped.epoch = 1;
    stopped.playbackId = 7;
    stopped.reason = StopReason::Normal;
    messages.push_back(stopped);

    Timecode timecode;
    timecode.epoch = 1;
    timecode.playbackId = 7;
    timecode.sampleSeq = 3;
    timecode.hostMonoUs = 1000000;
    timecode.positionUs = 250000;
    timecode.playing = true;
    messages.push_back(timecode);

    HostCommand command;
    command.auth = hostAuth();
    command.epoch = 1;
    command.playbackId = 7;
    command.operationId = 9;
    command.hostSeq = 5;
    command.command = CommandType::Seek;
    command.value = 250000;
    messages.push_back(command);

    HostCommandResult commandResult;
    commandResult.operationId = 9;
    commandResult.hostSeq = 5;
    commandResult.result = CommitResult::Committed;
    commandResult.controlRev = 42;
    commandResult.epoch = 1;
    commandResult.playbackId = 7;
    messages.push_back(commandResult);

    ControlEvent controlEvent;
    controlEvent.epoch = 1;
    controlEvent.playbackId = 7;
    controlEvent.controlRev = 42;
    controlEvent.operationId = 9;
    controlEvent.hostSeq = 5;
    controlEvent.command = CommandType::Seek;
    controlEvent.value = 250000;
    messages.push_back(controlEvent);

    HostPlaybackSnapshot playbackSnapshot;
    playbackSnapshot.auth = hostAuth();
    playbackSnapshot.epoch = 1;
    playbackSnapshot.playbackId = 7;
    playbackSnapshot.controlRev = 42;
    playbackSnapshot.playing = true;
    playbackSnapshot.positionUs = 250000;
    playbackSnapshot.hostMonoUs = 1000000;
    playbackSnapshot.volume = 75;
    playbackSnapshot.muted = false;
    messages.push_back(playbackSnapshot);

    LightingConfig lightingConfig;
    lightingConfig.epoch = 1;
    lightingConfig.defaultPort = 6454;
    lightingConfig.allowLocalOverride = true;
    lightingConfig.targets.push_back(LightingTarget{"192.168.1.10", 6454});
    lightingConfig.targets.push_back(LightingTarget{"10.0.0.2", 6455});
    messages.push_back(lightingConfig);

    return messages;
}

int hexDigit(char character)
{
    if (character >= '0' && character <= '9') {
        return character - '0';
    }
    if (character >= 'a' && character <= 'f') {
        return character - 'a' + 10;
    }
    if (character >= 'A' && character <= 'F') {
        return character - 'A' + 10;
    }
    return -1;
}

std::vector<std::uint8_t> hexToBytes(std::string_view hex, bool* ok)
{
    std::vector<std::uint8_t> bytes;
    int high = -1;
    for (const char character : hex) {
        if (character == ' ' || character == '\t' || character == '\r' || character == '\n') {
            continue;
        }
        const int value = hexDigit(character);
        if (value < 0) {
            *ok = false;
            return {};
        }
        if (high < 0) {
            high = value;
        } else {
            bytes.push_back(static_cast<std::uint8_t>((high << 4) | value));
            high = -1;
        }
    }
    if (high >= 0) {
        *ok = false;
        return {};
    }
    *ok = true;
    return bytes;
}

std::optional<Message> buildNamedMessage(const std::string& name)
{
    if (name == "JoinRequest") {
        return sampleJoinRequest();
    }
    if (name == "ResumeRequest") {
        ResumeRequest message;
        message.auth = AuthBlock{1, Role::Replica, 3, 0x0102030405060708ULL};
        message.epoch = 2;
        message.lastControlRev = 42;
        return message;
    }
    if (name == "HeartbeatQuery") {
        HeartbeatQuery message;
        message.roundId = 7;
        message.queryMask = 0x81;
        return message;
    }
    if (name == "Timecode") {
        Timecode message;
        message.epoch = 1;
        message.playbackId = 0x1122334455667788ULL;
        message.sampleSeq = 3;
        message.hostMonoUs = 1000000;
        message.positionUs = 250000;
        message.playing = true;
        return message;
    }
    if (name == "ErrorReply") {
        ErrorReply message;
        message.code = static_cast<ErrorCode>(0x0102);
        message.retryable = true;
        message.retryAfterMs = 1500;
        message.epoch = 9;
        message.message = "busy";
        return message;
    }
    return std::nullopt;
}

void testGoldenBuiltin()
{
    bool ok = false;
    const std::vector<std::uint8_t> expected = hexToBytes(
        "53 50 01 02 01 00 00 00 26 00 00 00"
        " 01 08 07 06 05 04 03 02 01 FF 11 00"
        " 41 41 3A 42 42 3A 43 43 3A 44 44 3A 45 45 3A 46 46"
        " 07 00 E5 88 86 E6 92 AD 31",
        &ok);
    CHECK(ok);
    for (const Message& message : sampleMessages()) {
        if (!std::holds_alternative<JoinRequest>(message)) {
            continue;
        }
        CHECK(encodeBytes(message) == expected);
    }
}

void testGoldenFile(const char* path)
{
    std::ifstream input(path);
    if (!input) {
        std::printf("FAIL cannot open golden file %s\n", path);
        ++g_failures;
        return;
    }
    std::string line;
    int cases = 0;
    while (std::getline(input, line)) {
        if (line.empty() || line[0] == '#') {
            continue;
        }
        const std::size_t separator = line.find('|');
        if (separator == std::string::npos) {
            std::printf("FAIL malformed golden line: %s\n", line.c_str());
            ++g_failures;
            continue;
        }
        const std::string name = line.substr(0, separator);
        bool hexOk = false;
        const std::vector<std::uint8_t> expected = hexToBytes(line.substr(separator + 1), &hexOk);
        if (!hexOk) {
            std::printf("FAIL invalid hex in golden %s\n", name.c_str());
            ++g_failures;
            continue;
        }
        const std::optional<Message> message = buildNamedMessage(name);
        if (!message) {
            std::printf("FAIL unknown golden message %s\n", name.c_str());
            ++g_failures;
            continue;
        }
        const std::vector<std::uint8_t> actual = encodeBytes(*message);
        if (actual != expected) {
            std::printf("FAIL golden bytes differ for %s\n", name.c_str());
            ++g_failures;
        }
        const MessageDecodeResult decoded = decodeMessage(ByteView(actual));
        if (!decoded.status.ok() || !decoded.message || !(*decoded.message == *message)) {
            std::printf("FAIL golden round-trip failed for %s\n", name.c_str());
            ++g_failures;
        }
        ++cases;
    }
    if (cases < 5) {
        std::printf("FAIL golden file covered only %d cases\n", cases);
        ++g_failures;
    }
}

void testRoundTrip()
{
    for (const Message& message : sampleMessages()) {
        const std::vector<std::uint8_t> bytes = encodeBytes(message);
        const MessageDecodeResult decoded = decodeMessage(ByteView(bytes));
        CHECK(decoded.status.ok());
        CHECK(decoded.message.has_value());
        if (decoded.message) {
            CHECK(*decoded.message == message);
        }
        CHECK_VALID(message);
    }
}

void testStreaming()
{
    std::vector<Message> messages = sampleMessages();
    const std::vector<std::uint8_t> first = encodeBytes(messages.front());
    const std::vector<std::uint8_t> second = encodeBytes(messages[8]);

    std::vector<std::uint8_t> combined = first;
    combined.insert(combined.end(), second.begin(), second.end());

    FrameDecoder decoder;
    decoder.append(ByteView(combined));
    const FrameDecodeResult one = decoder.nextFrame();
    CHECK(one.status.ok());
    CHECK(one.frame.header.type == MessageType::JoinRequest);
    const FrameDecodeResult two = decoder.nextFrame();
    CHECK(two.status.ok());
    CHECK(two.frame.header.type == MessageType::HeartbeatQuery);
    const FrameDecodeResult none = decoder.nextFrame();
    CHECK(none.status.needMoreData());
    CHECK(decoder.bufferedBytes() == 0);

    FrameDecoder split;
    for (std::size_t index = 0; index + 1 < first.size(); ++index) {
        split.append(&first[index], 1);
        const FrameDecodeResult partial = split.nextFrame();
        check(partial.status.needMoreData(), "split frame must need more data", __LINE__);
    }
    split.append(&first.back(), 1);
    const FrameDecodeResult complete = split.nextFrame();
    CHECK(complete.status.ok());
    CHECK(complete.frame.header.type == MessageType::JoinRequest);
}

void testInvalidFrames()
{
    const std::vector<std::uint8_t> valid = encodeBytes(HeartbeatQuery{7, 0x81});

    std::vector<std::uint8_t> mutated = valid;
    mutated[0] = 0x00;
    CHECK_DECODE_ERROR(mutated, WireError::BadMagic);

    mutated = valid;
    mutated[2] = 2;
    CHECK_DECODE_ERROR(mutated, WireError::UnsupportedMajor);

    mutated = valid;
    mutated[4] = 0xFF;
    mutated[5] = 0x7F;
    CHECK_DECODE_ERROR(mutated, WireError::UnknownMessageType);

    mutated = valid;
    mutated[8] = 0x01;
    mutated[9] = 0x00;
    mutated[10] = 0x01;
    mutated[11] = 0x00;
    CHECK_DECODE_ERROR(mutated, WireError::FrameTooLarge);

    mutated = valid;
    mutated.pop_back();
    CHECK_DECODE_ERROR(mutated, WireError::Truncated);

    mutated = valid;
    mutated.push_back(0x00);
    CHECK_DECODE_ERROR(mutated, WireError::TrailingBytes);

    const FrameDecodeResult frame = decodeFrame(ByteView(valid));
    CHECK(frame.status.ok());
    if (frame.status.ok()) {
        std::vector<std::uint8_t> payload = frame.frame.payload;
        payload.push_back(0x00);
        CHECK_DECODE_ERROR(makeFrame(MessageType::HeartbeatQuery, payload), WireError::TrailingBytes);
    }
}

void testInvalidUtf8()
{
    PayloadWriter writer;
    writer.writeU8(static_cast<std::uint8_t>(Role::Replica));
    writer.writeU64(1);
    writer.writeU8(kUnassignedSessionId);
    writer.writeString("AA:BB:CC:DD:EE:FF");
    writer.writeString(std::string("\xFF\xFE", 2));
    CHECK(writer.status().ok());
    const std::vector<std::uint8_t> frame = makeFrame(MessageType::JoinRequest, writer.take());
    CHECK_DECODE_ERROR(frame, WireError::InvalidUtf8);
}

void testExtensions()
{
    const std::vector<std::uint8_t> frame = encodeBytes(sampleJoinRequest());
    const FrameDecodeResult decoded = decodeFrame(ByteView(frame));
    CHECK(decoded.status.ok());
    if (!decoded.status.ok()) {
        return;
    }
    const std::vector<std::uint8_t> base = decoded.frame.payload;
    constexpr std::uint8_t kFutureMinor = kVersionMinor + 1;

    std::vector<std::uint8_t> extended = base;
    extended.insert(extended.end(), {0x02, 0x00, 0x02, 0x00, 'o', 'k'});
    const MessageDecodeResult accepted = decodeMessage(ByteView(makeFrame(MessageType::JoinRequest, extended, kFutureMinor)));
    CHECK(accepted.status.ok());
    CHECK(accepted.message.has_value());
    if (accepted.message) {
        CHECK(std::holds_alternative<JoinRequest>(*accepted.message));
    }

    std::vector<std::uint8_t> duplicate = extended;
    duplicate.insert(duplicate.end(), {0x02, 0x00, 0x00, 0x00});
    CHECK_DECODE_ERROR(makeFrame(MessageType::JoinRequest, duplicate, kFutureMinor), WireError::InvalidExtension);

    std::vector<std::uint8_t> descending = base;
    descending.insert(descending.end(), {0x03, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00});
    CHECK_DECODE_ERROR(makeFrame(MessageType::JoinRequest, descending, kFutureMinor), WireError::InvalidExtension);

    std::vector<std::uint8_t> zeroTag = base;
    zeroTag.insert(zeroTag.end(), {0x00, 0x00, 0x00, 0x00});
    CHECK_DECODE_ERROR(makeFrame(MessageType::JoinRequest, zeroTag, kFutureMinor), WireError::InvalidExtension);

    std::vector<std::uint8_t> truncated = base;
    truncated.insert(truncated.end(), {0x05, 0x00, 0x10, 0x00, 0x41});
    CHECK_DECODE_ERROR(makeFrame(MessageType::JoinRequest, truncated, kFutureMinor), WireError::Truncated);
}

// 旧客户端(minor=0)的 Prepare/Ready 不带 lightingHash，新解码器必须仍能解析（空哈希）。
void testLegacyLightinglessFrames()
{
    PayloadWriter prepareWriter;
    prepareWriter.writeU64(1);
    prepareWriter.writeU64(7);
    prepareWriter.writeString("mat-1");
    prepareWriter.writeString(hash64());
    prepareWriter.writeU32(1);
    prepareWriter.writeU64(0);
    prepareWriter.writeU8(0x01);
    prepareWriter.writeU8(0);
    CHECK(prepareWriter.status().ok());
    const MessageDecodeResult decodedPrepare =
        decodeMessage(ByteView(makeFrame(MessageType::Prepare, prepareWriter.take(), 0)));
    CHECK(decodedPrepare.status.ok());
    CHECK(decodedPrepare.message.has_value());
    if (decodedPrepare.message) {
        const Prepare* prepare = std::get_if<Prepare>(&*decodedPrepare.message);
        CHECK(prepare != nullptr);
        CHECK(prepare != nullptr && prepare->lightingHash.empty());
    }

    PayloadWriter readyWriter;
    readyWriter.writeU64(1);
    readyWriter.writeU8(static_cast<std::uint8_t>(Role::Replica));
    readyWriter.writeU8(3);
    readyWriter.writeU64(kToken);
    readyWriter.writeU64(1);
    readyWriter.writeU64(7);
    readyWriter.writeString(hash64());
    readyWriter.writeBool(true);
    CHECK(readyWriter.status().ok());
    const MessageDecodeResult decodedReady =
        decodeMessage(ByteView(makeFrame(MessageType::Ready, readyWriter.take(), 0)));
    CHECK(decodedReady.status.ok());
    CHECK(decodedReady.message.has_value());
    if (decodedReady.message) {
        const Ready* ready = std::get_if<Ready>(&*decodedReady.message);
        CHECK(ready != nullptr);
        CHECK(ready != nullptr && ready->lightingHash.empty());
    }

    // minor=1 帧只有 lightingHash，新解码器补齐 id/size 默认值。
    PayloadWriter v1Prepare;
    v1Prepare.writeU64(1);
    v1Prepare.writeU64(7);
    v1Prepare.writeString("mat-1");
    v1Prepare.writeString(hash64());
    v1Prepare.writeU32(1);
    v1Prepare.writeU64(0);
    v1Prepare.writeU8(0x01);
    v1Prepare.writeU8(0);
    v1Prepare.writeString(hash64());
    CHECK(v1Prepare.status().ok());
    const MessageDecodeResult decodedV1Prepare =
        decodeMessage(ByteView(makeFrame(MessageType::Prepare, v1Prepare.take(), 1)));
    CHECK(decodedV1Prepare.status.ok());
    CHECK(decodedV1Prepare.message.has_value());
    if (decodedV1Prepare.message) {
        const Prepare* prepare = std::get_if<Prepare>(&*decodedV1Prepare.message);
        CHECK(prepare != nullptr);
        CHECK(prepare != nullptr && prepare->lightingHash == hash64());
        CHECK(prepare != nullptr && prepare->lightingId.empty());
        CHECK(prepare != nullptr && prepare->lightingSizeBytes == 0);
    }
}

void testBoundsAndOversize()
{
    const std::vector<std::uint8_t> maxPayload(kMaxPayloadBytes, 0x00);
    std::vector<std::uint8_t> frame;
    CHECK(encodeFrame(MessageType::JoinRequest, ByteView(maxPayload), 0, 0, frame).ok());
    const FrameDecodeResult decoded = decodeFrame(ByteView(frame));
    CHECK(decoded.status.ok());
    CHECK(decoded.frame.payload.size() == kMaxPayloadBytes);

    const std::vector<std::uint8_t> overPayload(kMaxPayloadBytes + 1, 0x00);
    CHECK(encodeFrame(MessageType::JoinRequest, ByteView(overPayload), 0, 0, frame).code
          == WireError::FrameTooLarge);

    JoinRequest bigName = sampleJoinRequest();
    bigName.name = std::string(70000, 'a');
    std::vector<std::uint8_t> out;
    CHECK(encodeMessage(bigName, out).code == WireError::InvalidLength);

    RoomSnapshot huge;
    huge.epoch = 1;
    huge.playbackId = 1;
    huge.phase = Phase::Playing;
    huge.materialId = std::string(40000, 'a');
    huge.materialHash = std::string(40000, 'b');
    CHECK(encodeMessage(huge, out).code == WireError::PayloadTooLarge);
}

void testValidator()
{
    JoinRequest join = sampleJoinRequest();
    join.sessionId = 0;
    CHECK_INVALID(join);

    join = sampleJoinRequest();
    join.mac.clear();
    CHECK_INVALID(join);

    LeaveRequest leave;
    leave.auth = AuthBlock{1, Role::Replica, 3, 0};
    CHECK_INVALID(leave);

    leave.auth = AuthBlock{1, Role::Replica, 8, kToken};
    CHECK_INVALID(leave);

    leave.auth = AuthBlock{1, Role::Host, 1, kToken};
    CHECK_INVALID(leave);

    HeartbeatReply heartbeat;
    heartbeat.roundId = 1;
    heartbeat.replyMask = 0x80;
    CHECK_VALID(heartbeat);

    heartbeat.replyMask = 0;
    CHECK_INVALID(heartbeat);

    HeartbeatQuery query;
    query.roundId = 0;
    CHECK_INVALID(query);

    Prepare prepare;
    prepare.epoch = 1;
    prepare.playbackId = 7;
    prepare.materialId = "mat-1";
    prepare.materialHash = hash64();
    prepare.expectedMask = 0x80;
    CHECK_VALID(prepare);

    prepare.epoch = 0;
    CHECK_INVALID(prepare);

    prepare.epoch = 1;
    prepare.materialHash = "abc";
    CHECK_INVALID(prepare);

    AllReady allReady;
    allReady.epoch = 1;
    allReady.playbackId = 7;
    allReady.readyMask = 0x80;
    CHECK_VALID(allReady);

    Ready ready;
    ready.auth = replicaAuth();
    ready.epoch = 1;
    ready.playbackId = 7;
    ready.ready = true;
    CHECK_INVALID(ready);

    ready.ready = false;
    CHECK_VALID(ready);

    HostPlaybackSnapshot playback;
    playback.auth = hostAuth();
    playback.epoch = 1;
    playback.playbackId = 7;
    playback.volume = 101;
    CHECK_INVALID(playback);

    playback.volume = 100;
    CHECK_VALID(playback);

    HostCommand command;
    command.auth = hostAuth();
    command.epoch = 1;
    command.playbackId = 7;
    command.operationId = 9;
    command.hostSeq = 1;
    command.command = CommandType::Mute;
    command.value = 2;
    CHECK_INVALID(command);

    command.value = 1;
    CHECK_VALID(command);

    command.command = CommandType::Volume;
    command.value = 101;
    CHECK_INVALID(command);

    command.command = CommandType::Previous;
    command.value = 1;
    CHECK_INVALID(command);

    command.value = 0;
    CHECK_VALID(command);

    command.command = CommandType::Seek;
    command.value = 999999;
    CHECK_VALID(command);

    HostCommandResult commandResult;
    commandResult.operationId = 9;
    commandResult.hostSeq = 5;
    commandResult.result = CommitResult::NotLeader;
    CHECK_VALID(commandResult);

    ControlEvent event;
    event.epoch = 1;
    event.playbackId = 7;
    event.operationId = 9;
    event.hostSeq = 1;
    event.command = CommandType::Play;
    event.controlRev = 0;
    CHECK_INVALID(event);

    event.controlRev = 1;
    CHECK_VALID(event);

    ErrorReply error;
    error.code = ErrorCode::BadRequest;
    error.epoch = 1;
    error.message = "busy";
    CHECK_VALID(error);

    error.code = static_cast<ErrorCode>(0);
    CHECK_INVALID(error);

    Redirect redirect;
    redirect.nodeId = "node-2";
    redirect.host = "192.168.1.2";
    redirect.port = 0;
    redirect.epoch = 1;
    CHECK_INVALID(redirect);

    redirect.port = 8600;
    CHECK_VALID(redirect);

    ClockSyncReply clock;
    clock.t0 = 1;
    clock.t1 = 10;
    clock.t2 = 9;
    CHECK_INVALID(clock);

    RoomSnapshot snapshot;
    snapshot.epoch = 1;
    snapshot.phase = Phase::Idle;
    CHECK_VALID(snapshot);

    snapshot.phase = Phase::Playing;
    CHECK_INVALID(snapshot);

    snapshot.playbackId = 7;
    snapshot.materialId = "mat-1";
    snapshot.materialHash = hash64();
    CHECK_VALID(snapshot);

    snapshot.volume = 101;
    CHECK_INVALID(snapshot);

    LightingConfig lighting;
    lighting.epoch = 1;
    lighting.targets.push_back(LightingTarget{"192.168.1.10", 6454});
    CHECK_VALID(lighting);

    lighting.epoch = 0;
    CHECK_INVALID(lighting);

    lighting.epoch = 1;
    lighting.defaultPort = 0;
    CHECK_INVALID(lighting);

    lighting.defaultPort = 6454;
    lighting.targets[0].port = 0;
    CHECK_INVALID(lighting);

    lighting.targets[0].port = 6454;
    lighting.targets[0].host.clear();
    CHECK_INVALID(lighting);
}

void testFrameHeaderValidation()
{
    FrameHeader header;
    CHECK(validateFrameHeader(header).ok());

    header.versionMajor = 2;
    CHECK(!validateFrameHeader(header).ok());

    header = FrameHeader{};
    header.payloadLength = kMaxPayloadBytes + 1;
    CHECK(!validateFrameHeader(header).ok());

    header = FrameHeader{};
    header.type = static_cast<MessageType>(0xFFFF);
    CHECK(!validateFrameHeader(header).ok());
}

} // namespace

int main(int argc, char** argv)
{
    testGoldenBuiltin();
    testRoundTrip();
    testStreaming();
    testInvalidFrames();
    testInvalidUtf8();
    testExtensions();
    testLegacyLightinglessFrames();
    testBoundsAndOversize();
    testValidator();
    testFrameHeaderValidation();

    if (argc > 1) {
        testGoldenFile(argv[1]);
    }

    if (g_failures == 0) {
        std::printf("all protocol tests passed\n");
        return 0;
    }
    std::printf("%d protocol test failure(s)\n", g_failures);
    return 1;
}
