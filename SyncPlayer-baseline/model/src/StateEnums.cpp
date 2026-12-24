#include "syncplayer/model/StateEnums.h"

namespace syncplayer::model {

const char* toString(Source value) noexcept {
    switch (value) {
    case Source::Server: return "server";
    case Source::Client: return "client";
    }
    return "server";
}

const char* toString(Phase value) noexcept {
    switch (value) {
    case Phase::Idle: return "idle";
    case Phase::Loaded: return "loaded";
    case Phase::Playing: return "playing";
    case Phase::Paused: return "paused";
    case Phase::Preparing: return "preparing";
    case Phase::Scheduled: return "scheduled";
    case Phase::Stopping: return "stopping";
    }
    return "idle";
}

const char* toString(Role value) noexcept {
    switch (value) {
    case Role::Host: return "host";
    case Role::Replica: return "replica";
    }
    return "replica";
}

const char* toString(MediaKind value) noexcept {
    switch (value) {
    case MediaKind::Video: return "video";
    case MediaKind::Audio: return "audio";
    }
    return "video";
}

const char* toString(LoopMode value) noexcept {
    switch (value) {
    case LoopMode::Sequential: return "sequential";
    case LoopMode::List: return "list";
    case LoopMode::Single: return "single";
    }
    return "list";
}

const char* toString(ControlMode value) noexcept {
    switch (value) {
    case ControlMode::Follow: return "follow";
    case ControlMode::SyncLock: return "syncLock";
    }
    return "syncLock";
}

const char* toString(ActionType value) noexcept {
    switch (value) {
    case ActionType::None: return "none";
    case ActionType::Previous: return "previous";
    case ActionType::Next: return "next";
    case ActionType::Play: return "play";
    case ActionType::Pause: return "pause";
    case ActionType::Stop: return "stop";
    case ActionType::Seek: return "seek";
    case ActionType::Mute: return "mute";
    case ActionType::Volume: return "volume";
    case ActionType::PlaylistLoop: return "playlistLoop";
    }
    return "none";
}

const char* toString(ActionResult value) noexcept {
    switch (value) {
    case ActionResult::None: return "none";
    case ActionResult::Committed: return "committed";
    case ActionResult::DuplicateCommitted: return "duplicateCommitted";
    case ActionResult::Rejected: return "rejected";
    case ActionResult::NotLeader: return "notLeader";
    case ActionResult::TimeoutUnknown: return "timeoutUnknown";
    case ActionResult::Aborted: return "aborted";
    }
    return "none";
}

const char* toString(ClientState value) noexcept {
    switch (value) {
    case ClientState::Idle: return "idle";
    case ClientState::Connecting: return "connecting";
    case ClientState::Handshaking: return "handshaking";
    case ClientState::Connected: return "connected";
    case ClientState::Ready: return "ready";
    case ClientState::Closing: return "closing";
    case ClientState::Closed: return "closed";
    }
    return "idle";
}

const char* toString(TransferKind value) noexcept {
    switch (value) {
    case TransferKind::Idle: return "idle";
    case TransferKind::Checking: return "checking";
    case TransferKind::Syncing: return "syncing";
    case TransferKind::Uploading: return "uploading";
    case TransferKind::Ready: return "ready";
    case TransferKind::Error: return "error";
    }
    return "idle";
}

bool parseEnum(std::string_view text, Source& value) noexcept {
    if (text == "server") { value = Source::Server; return true; }
    if (text == "client") { value = Source::Client; return true; }
    return false;
}

bool parseEnum(std::string_view text, Phase& value) noexcept {
    if (text == "idle") { value = Phase::Idle; return true; }
    if (text == "loaded") { value = Phase::Loaded; return true; }
    if (text == "playing") { value = Phase::Playing; return true; }
    if (text == "paused") { value = Phase::Paused; return true; }
    if (text == "preparing") { value = Phase::Preparing; return true; }
    if (text == "scheduled") { value = Phase::Scheduled; return true; }
    if (text == "stopping") { value = Phase::Stopping; return true; }
    return false;
}

bool parseEnum(std::string_view text, Role& value) noexcept {
    if (text == "host") { value = Role::Host; return true; }
    if (text == "replica") { value = Role::Replica; return true; }
    return false;
}

bool parseEnum(std::string_view text, MediaKind& value) noexcept {
    if (text == "video") { value = MediaKind::Video; return true; }
    if (text == "audio") { value = MediaKind::Audio; return true; }
    return false;
}

bool parseEnum(std::string_view text, LoopMode& value) noexcept {
    if (text == "sequential") { value = LoopMode::Sequential; return true; }
    if (text == "list") { value = LoopMode::List; return true; }
    if (text == "single") { value = LoopMode::Single; return true; }
    return false;
}

bool parseEnum(std::string_view text, ControlMode& value) noexcept {
    if (text == "follow") { value = ControlMode::Follow; return true; }
    if (text == "syncLock") { value = ControlMode::SyncLock; return true; }
    return false;
}

bool parseEnum(std::string_view text, ActionType& value) noexcept {
    if (text == "none") { value = ActionType::None; return true; }
    if (text == "previous") { value = ActionType::Previous; return true; }
    if (text == "next") { value = ActionType::Next; return true; }
    if (text == "play") { value = ActionType::Play; return true; }
    if (text == "pause") { value = ActionType::Pause; return true; }
    if (text == "stop") { value = ActionType::Stop; return true; }
    if (text == "seek") { value = ActionType::Seek; return true; }
    if (text == "mute") { value = ActionType::Mute; return true; }
    if (text == "volume") { value = ActionType::Volume; return true; }
    if (text == "playlistLoop") { value = ActionType::PlaylistLoop; return true; }
    return false;
}

bool parseEnum(std::string_view text, ActionResult& value) noexcept {
    if (text == "none") { value = ActionResult::None; return true; }
    if (text == "committed") { value = ActionResult::Committed; return true; }
    if (text == "duplicateCommitted") { value = ActionResult::DuplicateCommitted; return true; }
    if (text == "rejected") { value = ActionResult::Rejected; return true; }
    if (text == "notLeader") { value = ActionResult::NotLeader; return true; }
    if (text == "timeoutUnknown") { value = ActionResult::TimeoutUnknown; return true; }
    if (text == "aborted") { value = ActionResult::Aborted; return true; }
    return false;
}

bool parseEnum(std::string_view text, ClientState& value) noexcept {
    if (text == "idle") { value = ClientState::Idle; return true; }
    if (text == "connecting") { value = ClientState::Connecting; return true; }
    if (text == "handshaking") { value = ClientState::Handshaking; return true; }
    if (text == "connected") { value = ClientState::Connected; return true; }
    if (text == "ready") { value = ClientState::Ready; return true; }
    if (text == "closing") { value = ClientState::Closing; return true; }
    if (text == "closed") { value = ClientState::Closed; return true; }
    return false;
}

bool parseEnum(std::string_view text, TransferKind& value) noexcept {
    if (text == "idle") { value = TransferKind::Idle; return true; }
    if (text == "checking") { value = TransferKind::Checking; return true; }
    if (text == "syncing") { value = TransferKind::Syncing; return true; }
    if (text == "uploading") { value = TransferKind::Uploading; return true; }
    if (text == "ready") { value = TransferKind::Ready; return true; }
    if (text == "error") { value = TransferKind::Error; return true; }
    return false;
}

} // namespace syncplayer::model
