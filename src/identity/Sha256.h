#pragma once

#include <array>
#include <cstdint>
#include <string>

namespace sc::identity::detail {

using Sha256Digest = std::array<std::uint8_t, 32>;

Sha256Digest sha256(const std::string& input);
std::string sha256Hex(const std::string& input);

} // namespace sc::identity::detail
