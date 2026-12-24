#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace syncplayer::sdk {

// 无外部依赖的 SHA-256；用于素材整文件校验。
class Sha256 {
public:
    Sha256();

    void update(const std::uint8_t* data, std::size_t size);
    void update(std::string_view data);
    std::array<std::uint8_t, 32> finish();
    std::string hexDigest();

    static std::string toHex(const std::array<std::uint8_t, 32>& digest);
    static bool equalsHex(const std::array<std::uint8_t, 32>& digest,
                          std::string_view expectedHex);

private:
    void transform(const std::uint8_t* block);

    std::array<std::uint32_t, 8> state_;
    std::array<std::uint8_t, 64> buffer_{};
    std::size_t bufferSize_ = 0;
    std::uint64_t totalBytes_ = 0;
    bool finished_ = false;
};

std::string sha256Hex(std::string_view data);

// 是否为 64 位十六进制 SHA-256（大小写均可）。
bool isSha256Hex(std::string_view value);

// 读取文件并输出十六进制摘要与字节数。
bool sha256File(const std::string& path, std::string& hexDigest, std::uint64_t& sizeBytes);

// 校验文件 SHA-256；expectedSize 为 0 时不校验大小。
bool verifyFileSha256(const std::string& path,
                      std::string_view expectedHex,
                      std::uint64_t expectedSize = 0);

} // namespace syncplayer::sdk
