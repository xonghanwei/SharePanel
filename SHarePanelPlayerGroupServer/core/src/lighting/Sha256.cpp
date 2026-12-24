#include "Sha256.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdio>
#include <vector>

namespace syncplayer::lighting {
namespace {

constexpr std::array<std::uint32_t, 64> kRound = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u,
    0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u,
    0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u,
    0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
    0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au,
    0x5b9cca4fu, 0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

std::uint32_t rotr(std::uint32_t value, unsigned count)
{
    return (value >> count) | (value << (32u - count));
}

class Sha256 {
public:
    Sha256()
        : state_{0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
                 0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u}
    {
    }

    void update(const std::uint8_t* data, std::size_t size)
    {
        if (data == nullptr || size == 0) {
            return;
        }
        totalBytes_ += size;
        while (size > 0) {
            const std::size_t space = buffer_.size() - bufferSize_;
            const std::size_t take = std::min(space, size);
            std::copy(data, data + take,
                      buffer_.begin() + static_cast<std::ptrdiff_t>(bufferSize_));
            bufferSize_ += take;
            data += take;
            size -= take;
            if (bufferSize_ == buffer_.size()) {
                transform(buffer_.data());
                bufferSize_ = 0;
            }
        }
    }

    std::string hexDigest()
    {
        const std::uint64_t bitLength = totalBytes_ * 8;
        buffer_[bufferSize_++] = 0x80;
        if (bufferSize_ > 56) {
            while (bufferSize_ < 64) {
                buffer_[bufferSize_++] = 0;
            }
            transform(buffer_.data());
            bufferSize_ = 0;
        }
        while (bufferSize_ < 56) {
            buffer_[bufferSize_++] = 0;
        }
        for (int index = 0; index < 8; ++index) {
            buffer_[56 + index] = static_cast<std::uint8_t>(
                bitLength >> static_cast<unsigned>(56 - 8 * index));
        }
        transform(buffer_.data());

        static constexpr char kHex[] = "0123456789abcdef";
        std::string output;
        output.reserve(64);
        for (int index = 0; index < 8; ++index) {
            for (int shift = 24; shift >= 0; shift -= 8) {
                const auto byte =
                    static_cast<std::uint8_t>(state_[static_cast<std::size_t>(index)] >> shift);
                output.push_back(kHex[byte >> 4]);
                output.push_back(kHex[byte & 0x0Fu]);
            }
        }
        return output;
    }

private:
    void transform(const std::uint8_t* block)
    {
        std::uint32_t words[64];
        for (int index = 0; index < 16; ++index) {
            const std::size_t offset = static_cast<std::size_t>(index) * 4;
            words[index] = (static_cast<std::uint32_t>(block[offset]) << 24) |
                (static_cast<std::uint32_t>(block[offset + 1]) << 16) |
                (static_cast<std::uint32_t>(block[offset + 2]) << 8) |
                static_cast<std::uint32_t>(block[offset + 3]);
        }
        for (int index = 16; index < 64; ++index) {
            const std::uint32_t s0 = rotr(words[index - 15], 7) ^
                rotr(words[index - 15], 18) ^ (words[index - 15] >> 3);
            const std::uint32_t s1 = rotr(words[index - 2], 17) ^
                rotr(words[index - 2], 19) ^ (words[index - 2] >> 10);
            words[index] = words[index - 16] + s0 + words[index - 7] + s1;
        }

        std::uint32_t a = state_[0];
        std::uint32_t b = state_[1];
        std::uint32_t c = state_[2];
        std::uint32_t d = state_[3];
        std::uint32_t e = state_[4];
        std::uint32_t f = state_[5];
        std::uint32_t g = state_[6];
        std::uint32_t h = state_[7];

        for (int index = 0; index < 64; ++index) {
            const std::uint32_t s1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            const std::uint32_t choice = (e & f) ^ (~e & g);
            const std::uint32_t temp1 = h + s1 + choice + kRound[index] + words[index];
            const std::uint32_t s0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            const std::uint32_t majority = (a & b) ^ (a & c) ^ (b & c);
            const std::uint32_t temp2 = s0 + majority;

            h = g;
            g = f;
            f = e;
            e = d + temp1;
            d = c;
            c = b;
            b = a;
            a = temp1 + temp2;
        }

        state_[0] += a;
        state_[1] += b;
        state_[2] += c;
        state_[3] += d;
        state_[4] += e;
        state_[5] += f;
        state_[6] += g;
        state_[7] += h;
    }

    std::array<std::uint32_t, 8> state_;
    std::array<std::uint8_t, 64> buffer_{};
    std::size_t bufferSize_ = 0;
    std::uint64_t totalBytes_ = 0;
};

} // namespace

bool sha256File(const std::string& path, std::string& hexDigest, std::uint64_t& sizeBytes)
{
    std::FILE* file = std::fopen(path.c_str(), "rb");
    if (file == nullptr) {
        return false;
    }
    Sha256 hash;
    std::vector<std::uint8_t> buffer(64 * 1024);
    std::uint64_t total = 0;
    while (true) {
        const std::size_t read = std::fread(buffer.data(), 1, buffer.size(), file);
        if (read > 0) {
            hash.update(buffer.data(), read);
            total += static_cast<std::uint64_t>(read);
        }
        if (read < buffer.size()) {
            if (std::ferror(file) != 0) {
                std::fclose(file);
                return false;
            }
            break;
        }
    }
    std::fclose(file);
    hexDigest = hash.hexDigest();
    sizeBytes = total;
    return true;
}

} // namespace syncplayer::lighting
