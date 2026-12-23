#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

namespace sc::identity::detail {

using Sha256Digest = std::array<std::uint8_t, 32>;

class Sha256Stream {
public:
    Sha256Stream();

    void update(const std::uint8_t* data, std::size_t size);
    void update(const std::string& input);
    Sha256Digest finish();

private:
    void compress(const std::uint8_t* block);

    std::array<std::uint32_t, 8> h_{};
    std::array<std::uint8_t, 64> buffer_{};
    std::size_t buffered_ = 0;
    std::uint64_t totalBytes_ = 0;
    bool finished_ = false;
};

Sha256Digest sha256(const std::string& input);
std::string sha256Hex(const std::string& input);

} // namespace sc::identity::detail
