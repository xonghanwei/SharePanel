#pragma once

#include <chrono>
#include <cstdint>

#include "syncplayer/protocol/WireTypes.h"

namespace syncplayer::sdk {

inline protocol::MonoUs steadyNowMonoUs() noexcept
{
    return static_cast<protocol::MonoUs>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

} // namespace syncplayer::sdk
