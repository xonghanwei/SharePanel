#include "syncplayer/sdk/PlayerClient.h"

#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "syncplayer/protocol/MessageValidator.h"
#include "syncplayer/sdk/MonoClock.h"

namespace syncplayer::sdk {
namespace {

using protocol::Message;

template <typename T>
const T* as(const Message& message) noexcept
{
    return std::get_if<T>(&message);
}

// 轮次字段探测：有 epoch/playbackId 的消息按原值回显，没有的填 0。
template <typename T, typename = void>
struct HasRoundFields : std::false_type {};

template <typename T>
struct HasRoundFields<T,
                      std::void_t<decltype(std::declval<const T&>().epoch),
                                  decltype(std::declval<const T&>().playbackId)>>
    : std::true_type {};

// 指令标记探测：有 commandId 的指令原样回带，保证 HostAck 与指令 1 对 1。
template <typename T, typename = void>
struct HasCommandId : std::false_type {};

template <typename T>
struct HasCommandId<T, std::void_t<decltype(std::declval<const T&>().commandId)>>
    : std::true_type {};

// 发送方 GUID 探测：只有带信封的指令才能生成合规 HostAck。
template <typename T, typename = void>
struct HasSenderGuid : std::false_type {};

template <typename T>
struct HasSenderGuid<T, std::void_t<decltype(std::declval<const T&>().senderGuid)>>
    : std::true_type {};

} // namespace

const char* clientStateName(ClientState state) noexcept
{
    switch (state) {
    case ClientState::Idle:
        return "Idle";
    case ClientState::Connecting:
        return "Connecting";
    case ClientState::Handshaking:
        return "Handshaking";
    case ClientState::Connected:
        return "Connected";
    case ClientState::Ready:
        return "Ready";
    case ClientState::Closing:
        return "Closing";
    case ClientState::Closed:
        return "Closed";
    }
    return "Unknown";
}

PlayerClient::PlayerClient(PlayerClientConfig config,
                           IPlayerClientListener& listener,
                           ClockFn clock)
    : config_(std::move(config))
    , listener_(listener)
    , clock_(std::move(clock))
{
    if (!clock_) {
        clock_ = [] { return steadyNowMonoUs(); };
    }
}

PlayerClient::~PlayerClient()
{
    if (transport_ != nullptr) {
        transport_->setSink(nullptr);
    }
}

void PlayerClient::attachTransport(IClientTransport& transport)
{
    if (transport_ != nullptr) {
        transport_->setSink(nullptr);
    }
    transport_ = &transport;
    transport_->setSink(this);
}

bool PlayerClient::connect(bool join)
{
    if (transport_ == nullptr) {
        listener_.onError(protocol::ErrorCode::BadRequest, "transport is not attached");
        return false;
    }
    if (config_.mac.empty()) {
        listener_.onError(protocol::ErrorCode::BadRequest, "mac is required");
        return false;
    }
    if (state_ == ClientState::Ready || state_ == ClientState::Handshaking ||
        state_ == ClientState::Connecting || state_ == ClientState::Connected) {
        return false;
    }

    joinRequested_ = join;
    decoder_.reset();
    setState(ClientState::Connecting);
    if (!transport_->open()) {
        setState(ClientState::Closed);
        listener_.onError(protocol::ErrorCode::Unavailable, "transport open failed");
        return false;
    }
    return true;
}

void PlayerClient::disconnect()
{
    if (state_ == ClientState::Ready) {
        protocol::LeaveRequest leave;
        leave.auth = authBlock();
        if (sendMessage(leave)) {
            setState(ClientState::Closing);
            return;
        }
    }
    setState(ClientState::Closed);
    if (transport_ != nullptr) {
        transport_->close();
    }
}

void PlayerClient::abort()
{
    setState(ClientState::Closed);
    if (transport_ != nullptr) {
        transport_->close();
    }
}

void PlayerClient::onTransportConnected()
{
    if (state_ != ClientState::Connecting) {
        return;
    }
    if (!joinRequested_) {
        // 被踢后的重连：只建链，停在“已连接、未进房”，不自动回原房间。
        setState(ClientState::Connected);
        return;
    }
    setState(ClientState::Handshaking);
    beginHandshake();
}

bool PlayerClient::joinNow()
{
    if (state_ != ClientState::Connected || transport_ == nullptr) {
        return false;
    }
    joinRequested_ = true;
    setState(ClientState::Handshaking);
    beginHandshake();
    return true;
}

void PlayerClient::onTransportBytes(protocol::ByteView data)
{
    decoder_.append(data);
    for (;;) {
        protocol::FrameDecodeResult decoded = decoder_.nextFrame();
        if (decoded.status.needMoreData()) {
            return;
        }
        if (!decoded.status.ok()) {
            listener_.onError(protocol::ErrorCode::ProtocolError, decoded.status.detail);
            setState(ClientState::Closed);
            if (transport_ != nullptr) {
                transport_->close();
            }
            return;
        }

        protocol::MessageDecodeResult message = protocol::decodeFramePayload(
            decoded.frame.header, protocol::ByteView(decoded.frame.payload));
        if (!message.status.ok() || !message.message.has_value()) {
            listener_.onError(protocol::ErrorCode::ProtocolError, message.status.detail);
            setState(ClientState::Closed);
            if (transport_ != nullptr) {
                transport_->close();
            }
            return;
        }
        // 记录服务端协议次版本：逐端音量等新特性按 minor 做能力协商。
        peerVersionMinor_ = decoded.frame.header.versionMinor;

        const protocol::WireStatus validation = protocol::validateMessage(*message.message);
        if (!validation.ok()) {
            listener_.onError(protocol::ErrorCode::ProtocolError, validation.detail);
            setState(ClientState::Closed);
            if (transport_ != nullptr) {
                transport_->close();
            }
            return;
        }

        handleMessage(*message.message);
        if (state_ == ClientState::Closed) {
            return;
        }
    }
}

void PlayerClient::onTransportClosed(bool peerClosed)
{
    decoder_.reset();
    setState(ClientState::Closed);
    listener_.onDisconnected(peerClosed);
}

void PlayerClient::beginHandshake()
{
    if (config_.token != 0 && !protocol::isNullGuid(config_.sessionId)) {
        protocol::ResumeRequest request;
        request.auth = authBlock();
        request.epoch = config_.lastEpoch;
        request.lastControlRev = config_.lastControlRev;
        if (!sendMessage(request)) {
            listener_.onError(protocol::ErrorCode::Unavailable, "resume send failed");
            rejectHandshake();
        }
        return;
    }

    protocol::JoinRequest request;
    request.roomId = config_.roomId;
    request.role = config_.role;
    request.mac = config_.mac;
    request.name = config_.name;
    // v5.8：上报本端实例 GUID，服务端绑定后用于 HostAck 收发方核对。
    request.endpointGuid = endpointGuid_;
    request.configJson = config_.configJson;
    if (!sendMessage(request)) {
        listener_.onError(protocol::ErrorCode::Unavailable, "join send failed");
        rejectHandshake();
    }
}

void PlayerClient::handleMessage(const Message& message)
{
    maybeAckHostMessage(message);
    if (const auto* reply = as<protocol::JoinReply>(message)) {
        handleJoinReply(*reply);
        return;
    }
    if (const auto* reply = as<protocol::ResumeReply>(message)) {
        handleResumeReply(*reply);
        return;
    }
    if (const auto* reply = as<protocol::LeaveReply>(message)) {
        handleLeaveReply(*reply);
        return;
    }
    if (const auto* query = as<protocol::HeartbeatQuery>(message)) {
        handleHeartbeatQuery(*query);
        return;
    }
    if (const auto* reply = as<protocol::ClockSyncReply>(message)) {
        handleClockSyncReply(*reply);
        return;
    }
    if (const auto* snapshot = as<protocol::RoomSnapshot>(message)) {
        snapshot_ = *snapshot;
        listener_.onSnapshot(*snapshot);
        return;
    }
    if (const auto* timecode = as<protocol::Timecode>(message)) {
        timecode_ = *timecode;
        listener_.onTimecode(*timecode);
        return;
    }
    if (const auto* control = as<protocol::ControlEvent>(message)) {
        if (control->controlRev > config_.lastControlRev) {
            config_.lastControlRev = control->controlRev;
        }
        listener_.onControl(*control);
        return;
    }
    if (const auto* result = as<protocol::HostCommandResult>(message)) {
        listener_.onHostCommandResult(*result);
        return;
    }
    if (const auto* ack = as<protocol::PlaybackFinishedAck>(message)) {
        listener_.onPlaybackFinishedAck(*ack);
        return;
    }
    if (const auto* data = as<protocol::MaterialData>(message)) {
        listener_.onMaterialData(*data);
        return;
    }
    if (const auto* list = as<protocol::MaterialList>(message)) {
        listener_.onMaterialList(*list);
        return;
    }
    if (const auto* changed = as<protocol::MaterialListChanged>(message)) {
        listener_.onMaterialListChanged(*changed);
        return;
    }
    if (const auto* result = as<protocol::MaterialOperationResult>(message)) {
        listener_.onMaterialOperationResult(*result);
        return;
    }
    if (const auto* prepare = as<protocol::Prepare>(message)) {
        listener_.onPrepare(*prepare);
        return;
    }
    if (const auto* lighting = as<protocol::LightingConfig>(message)) {
        listener_.onLightingConfig(*lighting);
        return;
    }
    if (const auto* volume = as<protocol::SetPortVolume>(message)) {
        listener_.onSetPortVolume(*volume);
        return;
    }
    if (const auto* library = as<protocol::LightingLibrary>(message)) {
        listener_.onLightingLibrary(*library);
        return;
    }
    if (as<protocol::LightingResetToInitialState>(message) != nullptr) {
        listener_.onLightingResetToInitialState();
        return;
    }
    if (const auto* kicked = as<protocol::SessionKicked>(message)) {
        // 服务端已回收房内会话，旧凭证不能再用。分播保留传输进入走廊，等服务端
        // 找到空房后推送 JoinReply；主播被踢仍按既有语义断开。
        config_.token = 0;
        config_.sessionId = protocol::kNullGuid;
        listener_.onKicked(kicked->reason);
        if (config_.role == protocol::Role::Replica) {
            joinRequested_ = false;
            setState(ClientState::Connected);
            return;
        }
        setState(ClientState::Closed);
        if (transport_ != nullptr) {
            transport_->close();
        }
        return;
    }
    if (const auto* allReady = as<protocol::AllReady>(message)) {
        listener_.onAllReady(*allReady);
        return;
    }
    if (const auto* scheduled = as<protocol::Scheduled>(message)) {
        listener_.onScheduled(*scheduled);
        return;
    }
    if (const auto* playlist = as<protocol::PlaylistUpdate>(message)) {
        listener_.onPlaylistUpdate(*playlist);
        return;
    }
    if (const auto* redirect = as<protocol::Redirect>(message)) {
        listener_.onRedirect(*redirect);
        return;
    }
    if (const auto* error = as<protocol::ErrorReply>(message)) {
        handleError(*error);
        return;
    }
}

void PlayerClient::maybeAckHostMessage(const Message& message)
{
    if (config_.role != protocol::Role::Host || state_ != ClientState::Ready) {
        return;
    }
    const protocol::MessageType type =
        std::visit([](const auto& typed) noexcept {
            return std::decay_t<decltype(typed)>::kWireType;
        }, message);
    switch (type) {
    // 连接/心跳/时钟/入房应答与主播自身上报的回流不属于“管家→主播指令”，不回执。
    case protocol::MessageType::JoinReply:
    case protocol::MessageType::ResumeReply:
    case protocol::MessageType::LeaveReply:
    case protocol::MessageType::HeartbeatQuery:
    case protocol::MessageType::ClockSyncReply:
    case protocol::MessageType::ErrorReply:
    case protocol::MessageType::SessionKicked:
    case protocol::MessageType::Redirect:
    case protocol::MessageType::Timecode:
    case protocol::MessageType::HostCommandResult:
    case protocol::MessageType::PlaybackFinishedAck:
    case protocol::MessageType::HostAck:
        return;
    default:
        break;
    }
    protocol::HostAck ack;
    ack.auth = authBlock();
    ack.ackFor = static_cast<std::uint8_t>(type);
    ack.hostMonoUs = clock_();
    // v5.8：应答方为本端实例，收方回带指令发送方（管家）GUID。
    ack.senderGuid = endpointGuid_;
    std::visit([&ack](const auto& typed) {
        using T = std::decay_t<decltype(typed)>;
        if constexpr (HasRoundFields<T>::value) {
            ack.epoch = typed.epoch;
            ack.playbackId = typed.playbackId;
        }
        // 指令标记必须原样回带；对不上服务端不认。
        if constexpr (HasCommandId<T>::value) {
            ack.commandId = typed.commandId;
        }
        if constexpr (HasSenderGuid<T>::value) {
            ack.receiverGuid = typed.senderGuid;
        }
    }, message);
    // 无信封的普通下行（如快照/列表）没有发送方 GUID，无法组成合规应答，不回执。
    if (protocol::isNullGuid(ack.receiverGuid)) {
        return;
    }
    (void)sendMessage(ack);
}

void PlayerClient::handleJoinReply(const protocol::JoinReply& reply)
{
    switch (reply.result) {
    case protocol::JoinResultCode::Ok:
        // roomId 由服务端权威分配（含自动入房），后续鉴权与重连都使用该房号。
        config_.roomId = reply.roomId;
        config_.token = reply.token;
        config_.sessionId = reply.sessionId;
        config_.slot = reply.slot;
        config_.lastEpoch = reply.epoch;
        setState(ClientState::Ready);
        listener_.onJoined(reply);
        return;
    case protocol::JoinResultCode::ResumeRequired:
        if (config_.token != 0 && !protocol::isNullGuid(config_.sessionId)) {
            beginHandshake();
            return;
        }
        listener_.onJoinRejected(reply.result);
        rejectHandshake();
        return;
    default:
        listener_.onJoinRejected(reply.result);
        if (config_.role == protocol::Role::Replica &&
            (reply.result == protocol::JoinResultCode::JoinWindowClosed ||
             reply.result == protocol::JoinResultCode::JoinRoundActive ||
             reply.result == protocol::JoinResultCode::RoomNotOpened ||
             reply.result == protocol::JoinResultCode::SessionFull ||
             reply.result == protocol::JoinResultCode::RoomUnavailable)) {
            // R-19/F-08：可重试拒绝由服务端保留连接并后台找房；客户端停在已连接走廊，
            // 后续非请求态 JoinReply(Ok) 仍由本入口恢复 Ready，不主动断开或重发 Join。
            joinRequested_ = false;
            setState(ClientState::Connected);
            return;
        }
        rejectHandshake();
        return;
    }
}

void PlayerClient::handleResumeReply(const protocol::ResumeReply& reply)
{
    if (reply.result == protocol::JoinResultCode::Ok) {
        config_.roomId = reply.roomId;
        config_.token = reply.token;
        config_.sessionId = reply.sessionId;
        config_.slot = reply.slot;
        config_.lastEpoch = reply.epoch;
        config_.lastControlRev = reply.controlRev;
        setState(ClientState::Ready);
        listener_.onResumed(reply);
        return;
    }

    if (reply.result == protocol::JoinResultCode::ResumeRequired ||
        reply.result == protocol::JoinResultCode::TokenInvalid) {
        // v5.9：会话身份为服务端下发的 GUID，拒绝后清空，下一次必须重新 Join。
        config_.token = 0;
        config_.sessionId = protocol::kNullGuid;
        config_.slot = protocol::kUnassignedSlot;
    }
    listener_.onResumeRejected(reply.result);
    rejectHandshake();
}

void PlayerClient::handleLeaveReply(const protocol::LeaveReply& reply)
{
    listener_.onLeaveResult(reply.result);
    if (reply.result == protocol::LeaveResultCode::Ok) {
        config_.token = 0;
        config_.sessionId = protocol::kNullGuid;
        config_.slot = protocol::kUnassignedSlot;
    }
    setState(ClientState::Closed);
    if (transport_ != nullptr) {
        transport_->close();
    }
}

void PlayerClient::handleHeartbeatQuery(const protocol::HeartbeatQuery& query)
{
    if (state_ != ClientState::Ready) {
        return;
    }
    // v5.6：心跳逐连接单播，只回显轮次；不再计算/回填任何位图。
    protocol::HeartbeatReply reply;
    reply.roundId = query.roundId;
    (void)sendMessage(reply);
}

void PlayerClient::handleClockSyncReply(const protocol::ClockSyncReply& reply)
{
    const std::int64_t t0 = static_cast<std::int64_t>(reply.t0);
    const std::int64_t t1 = static_cast<std::int64_t>(reply.t1);
    const std::int64_t t2 = static_cast<std::int64_t>(reply.t2);
    const std::int64_t t3 = static_cast<std::int64_t>(clock_());

    std::int64_t rtt = (t3 - t0) - (t2 - t1);
    if (rtt < 0) {
        rtt = 0;
    }
    const std::int64_t offset = ((t1 - t0) + (t2 - t3)) / 2;

    // 记录样本并按“RTT 最小”选优：延迟抖动对 offset 的影响与 RTT 正相关。
    clockSampleOffsetUs_[clockSampleNext_] = offset;
    clockSampleRttUs_[clockSampleNext_] = static_cast<std::uint64_t>(rtt);
    clockSampleNext_ = (clockSampleNext_ + 1) % kClockSampleCapacity;
    if (clockSampleCount_ < kClockSampleCapacity) {
        ++clockSampleCount_;
    }
    int best = 0;
    for (int i = 1; i < clockSampleCount_; ++i) {
        if (clockSampleRttUs_[i] < clockSampleRttUs_[best]) {
            best = i;
        }
    }
    const std::int64_t target = clockSampleOffsetUs_[best];
    std::int64_t rttBest = static_cast<std::int64_t>(clockSampleRttUs_[best]);

    // 首次同步直接采纳；出现 RTT 明显更低的样本（链路拥塞解除）时也直接采纳，
    // 否则偏差只能按 1ms/次 修正，会在长时间内残留。
    const bool adoptDirectly = !clockSynced_ ||
        (clockAppliedRttUs_ == 0) ||
        (rttBest + 10'000 < static_cast<std::int64_t>(clockAppliedRttUs_));
    if (adoptDirectly) {
        clockOffsetUs_ = target;
        clockAppliedRttUs_ = static_cast<std::uint64_t>(rttBest);
    } else {
        constexpr std::int64_t kMaxStepUs = 1000;
        const std::int64_t delta = target - clockOffsetUs_;
        if (delta > kMaxStepUs) {
            clockOffsetUs_ += kMaxStepUs;
        } else if (delta < -kMaxStepUs) {
            clockOffsetUs_ -= kMaxStepUs;
        } else {
            clockOffsetUs_ = target;
        }
        // RTT 展示保留真实样本，便于判断链路质量。
        rttBest = rtt;
    }
    clockRttUs_ = static_cast<std::uint64_t>(rttBest);
    clockSynced_ = true;
    listener_.onClockSynced(clockOffsetUs_, clockRttUs_);
}

void PlayerClient::handleError(const protocol::ErrorReply& error)
{
    listener_.onError(error.code, error.message);
    if (error.code == protocol::ErrorCode::Unauthorized ||
        error.code == protocol::ErrorCode::ProtocolError) {
        rejectHandshake();
    }
}

void PlayerClient::rejectHandshake()
{
    setState(ClientState::Closed);
    if (transport_ != nullptr) {
        transport_->close();
    }
}

void PlayerClient::setState(ClientState state)
{
    if (state_ == state) {
        return;
    }
    state_ = state;
    listener_.onStateChanged(state_);
}

protocol::AuthBlock PlayerClient::authBlock() const
{
    protocol::AuthBlock auth;
    auth.roomId = config_.roomId;
    auth.role = config_.role;
    auth.sessionId = config_.sessionId;
    auth.token = config_.token;
    return auth;
}

bool PlayerClient::canSend() const noexcept
{
    return state_ == ClientState::Handshaking || state_ == ClientState::Ready ||
        state_ == ClientState::Closing;
}

bool PlayerClient::sendMessage(const Message& message)
{
    if (transport_ == nullptr || !canSend()) {
        return false;
    }
    std::vector<std::uint8_t> frame;
    if (!protocol::encodeMessage(message, frame).ok()) {
        return false;
    }
    transport_->send(protocol::ByteView(frame));
    return true;
}

bool PlayerClient::requestClockSync()
{
    if (state_ != ClientState::Ready) {
        return false;
    }
    pendingClockT0_ = clock_();
    protocol::ClockSyncRequest request;
    request.t0 = pendingClockT0_;
    return sendMessage(request);
}

bool PlayerClient::sendReady(const protocol::Ready& ready)
{
    if (state_ != ClientState::Ready) {
        return false;
    }
    protocol::Ready message = ready;
    message.auth = authBlock();
    return sendMessage(message);
}

bool PlayerClient::sendStopped(const protocol::Stopped& stopped)
{
    if (state_ != ClientState::Ready) {
        return false;
    }
    protocol::Stopped message = stopped;
    message.auth = authBlock();
    return sendMessage(message);
}

bool PlayerClient::sendHostCommand(const protocol::HostCommand& command)
{
    if (state_ != ClientState::Ready || config_.role != protocol::Role::Host) {
        return false;
    }
    protocol::HostCommand message = command;
    message.auth = authBlock();
    return sendMessage(message);
}

bool PlayerClient::sendHostPlaybackSnapshot(const protocol::HostPlaybackSnapshot& snapshot)
{
    if (state_ != ClientState::Ready || config_.role != protocol::Role::Host) {
        return false;
    }
    protocol::HostPlaybackSnapshot message = snapshot;
    message.auth = authBlock();
    return sendMessage(message);
}

bool PlayerClient::sendPlaybackFinished(const protocol::PlaybackFinished& finished)
{
    if (state_ != ClientState::Ready || config_.role != protocol::Role::Host) {
        return false;
    }
    protocol::PlaybackFinished message = finished;
    message.auth = authBlock();
    return sendMessage(message);
}

bool PlayerClient::sendMaterialBegin(const protocol::MaterialBegin& begin)
{
    if (state_ != ClientState::Ready || config_.role != protocol::Role::Host) {
        return false;
    }
    protocol::MaterialBegin message = begin;
    message.auth = authBlock();
    return sendMessage(message);
}

bool PlayerClient::sendMaterialChunk(const protocol::MaterialChunk& chunk)
{
    if (state_ != ClientState::Ready || config_.role != protocol::Role::Host) {
        return false;
    }
    protocol::MaterialChunk message = chunk;
    message.auth = authBlock();
    return sendMessage(message);
}

bool PlayerClient::sendMaterialEnd(const protocol::MaterialEnd& end)
{
    if (state_ != ClientState::Ready || config_.role != protocol::Role::Host) {
        return false;
    }
    protocol::MaterialEnd message = end;
    message.auth = authBlock();
    return sendMessage(message);
}

bool PlayerClient::sendMaterialRequest(const protocol::MaterialRequest& request)
{
    if (state_ != ClientState::Ready) {
        return false;
    }
    protocol::MaterialRequest message = request;
    message.auth = authBlock();
    return sendMessage(message);
}

bool PlayerClient::sendMaterialRequest(const std::string& sha256,
                                       std::uint64_t offset,
                                       std::uint32_t maxBytes)
{
    protocol::MaterialRequest request;
    request.materialHash = sha256;
    request.offset = offset;
    request.maxBytes = maxBytes;
    return sendMaterialRequest(request);
}

bool PlayerClient::sendMaterialListRequest(std::uint32_t offset)
{
    if (state_ != ClientState::Ready) {
        return false;
    }
    protocol::MaterialListRequest request;
    request.offset = offset;
    request.auth = authBlock();
    return sendMessage(request);
}

bool PlayerClient::sendMaterialDelete(const std::string& sha256)
{
    if (state_ != ClientState::Ready || config_.role != protocol::Role::Host) {
        return false;
    }
    protocol::MaterialDelete request;
    request.materialHash = sha256;
    request.auth = authBlock();
    return sendMessage(request);
}

bool PlayerClient::sendMaterialSelect(const std::string& sha256, std::uint8_t kind,
                                      std::uint32_t playlistIndex)
{
    if (state_ != ClientState::Ready || config_.role != protocol::Role::Host) {
        return false;
    }
    protocol::MaterialSelect request;
    request.materialHash = sha256;
    request.kind = kind;
    request.playlistIndex = playlistIndex;
    request.auth = authBlock();
    return sendMessage(request);
}

bool PlayerClient::sendMaterialCancel(const std::string& sha256)
{
    if (state_ != ClientState::Ready || config_.role != protocol::Role::Host) {
        return false;
    }
    protocol::MaterialCancel request;
    request.materialHash = sha256;
    request.auth = authBlock();
    return sendMessage(request);
}

bool PlayerClient::sendTimecode(const protocol::Timecode& timecode)
{
    if (state_ != ClientState::Ready) {
        return false;
    }
    return sendMessage(timecode);
}

bool PlayerClient::sendResyncRequest()
{
    if (state_ != ClientState::Ready) {
        return false;
    }
    protocol::ResyncRequest request;
    request.auth = authBlock();
    request.epoch = config_.lastEpoch;
    request.lastControlRev = config_.lastControlRev;
    return sendMessage(request);
}

bool PlayerClient::sendPortVolumeReport(std::uint8_t volume, bool muted)
{
    if (state_ != ClientState::Ready) {
        return false;
    }
    protocol::PortVolumeReport report;
    report.auth = authBlock();
    report.volume = volume > protocol::kMaxVolume ? protocol::kMaxVolume : volume;
    report.muted = muted;
    return sendMessage(report);
}

bool PlayerClient::send(const protocol::Message& message)
{
    return sendMessage(message);
}

} // namespace syncplayer::sdk
