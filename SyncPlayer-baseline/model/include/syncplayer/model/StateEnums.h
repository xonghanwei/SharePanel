#pragma once

#include <string_view>

namespace syncplayer::model {

enum class Source : unsigned char {
    Server = 0,
    Client = 1,
};

enum class Phase : unsigned char {
    Idle = 0,
    Loaded = 1,
    Playing = 2,
    Paused = 3,
    Preparing = 4,
    Scheduled = 5,
    Stopping = 6,
};

enum class Role : unsigned char {
    Host = 0,
    Replica = 1,
};

enum class MediaKind : unsigned char {
    Video = 0,
    Audio = 1,
};

enum class LoopMode : unsigned char {
    Sequential = 0,
    List = 1,
    Single = 2,
};

enum class ControlMode : unsigned char {
    Follow = 0,
    SyncLock = 1,
};

enum class ActionType : unsigned char {
    None = 0,
    Previous = 1,
    Next = 2,
    Play = 3,
    Pause = 4,
    Stop = 5,
    Seek = 6,
    Mute = 7,
    Volume = 8,
    PlaylistLoop = 9,
};

enum class ActionResult : unsigned char {
    None = 255,
    Committed = 0,
    DuplicateCommitted = 1,
    Rejected = 2,
    NotLeader = 3,
    TimeoutUnknown = 4,
    Aborted = 5,
};

enum class ClientState : unsigned char {
    Idle = 0,
    Connecting = 1,
    Handshaking = 2,
    Connected = 3,
    Ready = 4,
    Closing = 5,
    Closed = 6,
};

enum class TransferKind : unsigned char {
    Idle = 0,
    Checking = 1,
    Syncing = 2,
    Uploading = 3,
    Ready = 4,
    Error = 5,
};

const char* toString(Source value) noexcept;
const char* toString(Phase value) noexcept;
const char* toString(Role value) noexcept;
const char* toString(MediaKind value) noexcept;
const char* toString(LoopMode value) noexcept;
const char* toString(ControlMode value) noexcept;
const char* toString(ActionType value) noexcept;
const char* toString(ActionResult value) noexcept;
const char* toString(ClientState value) noexcept;
const char* toString(TransferKind value) noexcept;

bool parseEnum(std::string_view text, Source& value) noexcept;
bool parseEnum(std::string_view text, Phase& value) noexcept;
bool parseEnum(std::string_view text, Role& value) noexcept;
bool parseEnum(std::string_view text, MediaKind& value) noexcept;
bool parseEnum(std::string_view text, LoopMode& value) noexcept;
bool parseEnum(std::string_view text, ControlMode& value) noexcept;
bool parseEnum(std::string_view text, ActionType& value) noexcept;
bool parseEnum(std::string_view text, ActionResult& value) noexcept;
bool parseEnum(std::string_view text, ClientState& value) noexcept;
bool parseEnum(std::string_view text, TransferKind& value) noexcept;

} // namespace syncplayer::model
