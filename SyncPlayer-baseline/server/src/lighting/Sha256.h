#pragma once

#include <cstdint>
#include <string>

namespace syncplayer::lighting {

// 流式计算文件 SHA-256 并返回字节数。
bool sha256File(const std::string& path, std::string& hexDigest, std::uint64_t& sizeBytes);

} // namespace syncplayer::lighting
