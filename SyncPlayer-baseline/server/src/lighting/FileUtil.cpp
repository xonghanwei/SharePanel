#include "FileUtil.h"

#include <cerrno>
#include <cstdio>

#ifdef _WIN32
#  include <direct.h>
#else
#  include <sys/stat.h>
#endif

namespace syncplayer::lighting {
namespace {

int createDirectory(const std::string& path)
{
#ifdef _WIN32
    return _mkdir(path.c_str());
#else
    return ::mkdir(path.c_str(), 0755);
#endif
}

bool isSeparator(char character)
{
    return character == '/' || character == '\\';
}

} // namespace

std::string parentDirectory(const std::string& path)
{
    const std::size_t position = path.find_last_of("/\\");
    if (position == std::string::npos) {
        return {};
    }
    return path.substr(0, position);
}

void ensureDirectories(const std::string& directory)
{
    if (directory.empty()) {
        return;
    }
    std::string current;
    std::size_t index = 0;
    if (isSeparator(directory[0])) {
        current.push_back(directory[0]);
        index = 1;
    } else if (directory.size() >= 2 && directory[1] == ':') {
        current = directory.substr(0, 2);
        index = 2;
    } else {
        current = ".";
    }

    while (index < directory.size()) {
        while (index < directory.size() && isSeparator(directory[index])) {
            ++index;
        }
        const std::size_t start = index;
        while (index < directory.size() && !isSeparator(directory[index])) {
            ++index;
        }
        if (index == start) {
            break;
        }
        current.push_back('/');
        current.append(directory, start, index - start);
        (void)createDirectory(current);
    }
}

bool readWholeFile(const std::string& path,
                   std::string& content,
                   bool& missing,
                   std::string& detail)
{
    missing = false;
    std::FILE* file = std::fopen(path.c_str(), "rb");
    if (file == nullptr) {
        if (errno == ENOENT) {
            missing = true;
            return false;
        }
        detail = "cannot open file";
        return false;
    }
    content.clear();
    char buffer[8192];
    while (true) {
        const std::size_t read = std::fread(buffer, 1, sizeof(buffer), file);
        if (read > 0) {
            content.append(buffer, read);
        }
        if (read < sizeof(buffer)) {
            if (std::ferror(file) != 0) {
                detail = "cannot read file";
                std::fclose(file);
                return false;
            }
            break;
        }
    }
    std::fclose(file);
    return true;
}

bool writeWholeFile(const std::string& path, const std::string& content, std::string& detail)
{
    std::FILE* file = std::fopen(path.c_str(), "wb");
    if (file == nullptr) {
        detail = "cannot open temporary file";
        return false;
    }
    const std::size_t written =
        content.empty() ? 0 : std::fwrite(content.data(), 1, content.size(), file);
    const bool writeOk = written == content.size() && std::fflush(file) == 0;
    const bool closeOk = std::fclose(file) == 0;
    if (!writeOk || !closeOk) {
        detail = "cannot write file";
        return false;
    }
    return true;
}

bool copyFile(const std::string& source,
              const std::string& target,
              std::uint64_t& sizeBytes,
              std::string& detail)
{
    sizeBytes = 0;
    std::FILE* input = std::fopen(source.c_str(), "rb");
    if (input == nullptr) {
        detail = "cannot open source file";
        return false;
    }
    std::FILE* output = std::fopen(target.c_str(), "wb");
    if (output == nullptr) {
        detail = "cannot open target file";
        std::fclose(input);
        return false;
    }
    char buffer[64 * 1024];
    bool ok = true;
    while (true) {
        const std::size_t read = std::fread(buffer, 1, sizeof(buffer), input);
        if (read > 0) {
            if (std::fwrite(buffer, 1, read, output) != read) {
                detail = "cannot write target file";
                ok = false;
                break;
            }
            sizeBytes += static_cast<std::uint64_t>(read);
        }
        if (read < sizeof(buffer)) {
            if (std::ferror(input) != 0) {
                detail = "cannot read source file";
                ok = false;
            }
            break;
        }
    }
    if (std::fflush(output) != 0) {
        detail = "cannot flush target file";
        ok = false;
    }
    if (std::fclose(output) != 0) {
        detail = "cannot close target file";
        ok = false;
    }
    std::fclose(input);
    return ok;
}

bool publishFile(const std::string& temporaryPath,
                 const std::string& targetPath,
                 std::string& detail)
{
    if (std::rename(temporaryPath.c_str(), targetPath.c_str()) == 0) {
        return true;
    }
    // Windows 上 rename 不能覆盖已有文件：退化为先删除再重命名。
    (void)std::remove(targetPath.c_str());
    if (std::rename(temporaryPath.c_str(), targetPath.c_str()) != 0) {
        detail = "cannot publish file";
        (void)std::remove(temporaryPath.c_str());
        return false;
    }
    return true;
}

bool removeFile(const std::string& path)
{
    return std::remove(path.c_str()) == 0;
}

bool pathExists(const std::string& path)
{
    std::FILE* file = std::fopen(path.c_str(), "rb");
    if (file == nullptr) {
        return false;
    }
    std::fclose(file);
    return true;
}

} // namespace syncplayer::lighting
