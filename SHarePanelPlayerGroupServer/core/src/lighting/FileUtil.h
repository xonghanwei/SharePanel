#pragma once

#include <cstdint>
#include <string>

namespace syncplayer::lighting {

std::string parentDirectory(const std::string& path);

// 逐级创建目录；已存在时忽略错误。
void ensureDirectories(const std::string& directory);

// 读取整文件；missing=true 表示文件不存在（返回 false 且 detail 为空）。
bool readWholeFile(const std::string& path,
                   std::string& content,
                   bool& missing,
                   std::string& detail);

bool writeWholeFile(const std::string& path, const std::string& content, std::string& detail);

// 流式复制并返回写入字节数。
bool copyFile(const std::string& source,
              const std::string& target,
              std::uint64_t& sizeBytes,
              std::string& detail);

// 原子发布：优先 rename，Windows 覆盖失败时先删除目标再 rename。
bool publishFile(const std::string& temporaryPath,
                 const std::string& targetPath,
                 std::string& detail);

bool removeFile(const std::string& path);
bool pathExists(const std::string& path);

} // namespace syncplayer::lighting
