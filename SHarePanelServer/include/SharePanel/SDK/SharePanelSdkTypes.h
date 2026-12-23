#pragma once

// Shared SDK types used by both the SharePanel client SDK and the
// SharePanel server SDK. The two components ship this header unchanged so
// that a single Result/Status vocabulary is used on both ends of the wire.

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include <QtGlobal>

#include "SharePanel/Core/BusinessPayload.h"
#include "SharePanel/Core/BusinessPayloadCodec.h"
#include "SharePanel/Core/Interfaces.h"
#include "SharePanel/Core/Message.h"
#include "SharePanel/Core/Types.h"
#include "SharePanel/Group/GroupTypes.h"
#include "SharePanel/Identity/ClientId.h"
#include "SharePanel/Load/LoadCodec.h"
#include "SharePanel/Load/LoadCodecRegistry.h"

namespace sc {
namespace sdk {

enum class Status : std::uint8_t {
    Ok = 0,
    InvalidArgument = 1,
    NotStarted = 2,
    AlreadyStarted = 3,
    ConnectFailed = 4,
    ConnectionRejected = 5,
    SendFailed = 6,
    InternalError = 7,
    Busy = 8,
    AuthenticationFailed = 9,
    GroupNotFound = 10,
    ClientNotRegistered = 11,
    CrossGroupDenied = 12,
    SessionExpired = 13,
    DatabaseError = 14,
    PermissionDenied = 15,
    AlreadyExists = 16
};

const char* statusName(Status status);

enum class LogLevel : std::uint8_t {
    Debug = 0,
    Info = 1,
    Warning = 2,
    Error = 3
};

const char* logLevelName(LogLevel level);

using LogSink =
    std::function<void(LogLevel level, const std::string& component,
                       const std::string& message)>;

struct Result {
    Status status = Status::Ok;
    std::string message;

    Result() = default;
    Result(Status statusValue, std::string detail = {});

    bool ok() const { return status == Status::Ok; }
    explicit operator bool() const { return ok(); }
};

using PayloadDataset = BusinessPayload;
using PayloadDatasetSection = PayloadSection;
using PayloadDatasetHeader = PayloadHeader;
using PayloadDatasetCodec = IBusinessPayloadCodec;
using DefaultPayloadDatasetCodec = BusinessPayloadCodec;
using PayloadCompression = sc::PayloadCompression;

using LoadCodec = sc::load::ILoadDataCodec;
using DefaultLoadCodec = sc::load::LoadDataCodec;
using LoadCodecRegistry = sc::load::ILoadCodecRegistry;
using DefaultLoadCodecRegistry = sc::load::LoadCodecRegistry;

enum class RejectReason : std::uint8_t {
    None = 0,
    ClientLimitReached = 1
};

enum class HeartbeatStatus : std::uint8_t {
    Reply = 0,
    Timeout = 1
};

struct HeartbeatOptions {
    bool enabled = false;
    std::uint32_t intervalMs = kDefaultHeartbeatIntervalMs;
    std::uint32_t timeoutMultiplier = 3;
    Bytes payload;
    Bytes replySuffix = Bytes{'!', '!'};
};

using HeartbeatHandler =
    std::function<void(HeartbeatStatus status,
                       const Bytes& payload,
                       std::uint64_t rttUs,
                       std::uint32_t missed)>;

struct HeartbeatState {
    bool enabled = false;
    bool alive = false;
    std::uint64_t lastSentUs = 0;
    std::uint64_t lastReplyUs = 0;
    std::uint64_t lastRttUs = 0;
    std::uint32_t missed = 0;
};

struct MetricsSnapshot {
    std::uint64_t rxBytes = 0;
    std::uint64_t txBytes = 0;
    std::uint64_t dropped = 0;
};

using GroupClientProfile = sc::GroupClientConfig;
using GroupAuthState = sc::GroupClientState;
using GroupAuthHandler = sc::GroupAuthHandler;
using GroupPeerListHandler = sc::GroupPeerListHandler;
using GroupMessageHandler = sc::GroupMessageHandler;
using GroupSendResultHandler = sc::GroupSendResultHandler;
using GroupPeerInfo = sc::GroupPeerInfo;

} // namespace sdk
} // namespace sc
