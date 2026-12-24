#include <cstdio>
#include <cstdlib>
#include <string>

#ifdef _WIN32
#  include <direct.h>
#else
#  include <sys/stat.h>
#  include <unistd.h>
#endif

#include "syncplayer/lighting/LightingBindingStore.h"

using namespace syncplayer::lighting;

namespace {

int g_failures = 0;

void check(bool condition, const char* expression, int line)
{
    if (!condition) {
        std::printf("FAIL line %d: %s\n", line, expression);
        ++g_failures;
    }
}

#define CHECK(expr) check((expr), #expr, __LINE__)

std::string hashOf(char character)
{
    return std::string(64, character);
}

std::string joinPath(const std::string& directory, const std::string& name)
{
    if (directory.empty()) {
        return name;
    }
    const char last = directory.back();
    if (last == '/' || last == '\\') {
        return directory + name;
    }
    return directory + "/" + name;
}

std::string temporaryRoot()
{
#ifdef _WIN32
    const char* value = std::getenv("TEMP");
    return value != nullptr ? value : ".";
#else
    return "/tmp";
#endif
}

void makeDirectory(const std::string& path)
{
#ifdef _WIN32
    (void)_mkdir(path.c_str());
#else
    (void)::mkdir(path.c_str(), 0755);
#endif
}

void removeDirectory(const std::string& path)
{
#ifdef _WIN32
    (void)_rmdir(path.c_str());
#else
    (void)::rmdir(path.c_str());
#endif
}

void removeFile(const std::string& path)
{
    (void)std::remove(path.c_str());
}

bool fileExists(const std::string& path)
{
    std::FILE* file = std::fopen(path.c_str(), "rb");
    if (file == nullptr) {
        return false;
    }
    std::fclose(file);
    return true;
}

void writeFile(const std::string& path, const std::string& content)
{
    std::FILE* file = std::fopen(path.c_str(), "wb");
    if (file == nullptr) {
        return;
    }
    if (!content.empty()) {
        (void)std::fwrite(content.data(), 1, content.size(), file);
    }
    std::fclose(file);
}

std::string workspace()
{
    const std::string directory = joinPath(temporaryRoot(), "sp_lighting_binding_tests");
    removeFile(joinPath(directory, "bindings.json"));
    removeFile(joinPath(directory, "bindings.json.tmp"));
    removeFile(joinPath(joinPath(directory, "lighting"), "bindings.json"));
    removeFile(joinPath(joinPath(directory, "lighting"), "bindings.json.tmp"));
    removeDirectory(joinPath(directory, "lighting"));
    removeDirectory(directory);
    makeDirectory(directory);
    return directory;
}

void roundTripPersistence()
{
    const std::string directory = workspace();
    const std::string lightingDirectory = joinPath(directory, "lighting");
    const std::string path = joinPath(lightingDirectory, "bindings.json");

    {
        LightingBindingStore store(path);
        CHECK(store.load());
        CHECK(store.upsert(
            LightingBinding{"cue-1", "opening.mp4", hashOf('a'), "lg-1", hashOf('b'), 0,
                            MediaKind::Video, 3000}));
        CHECK(fileExists(path));
        CHECK(store.upsert(
            LightingBinding{"cue-2", "opening.mp4", hashOf('a'), "lg-2", hashOf('c'), 0,
                            MediaKind::Video, 3000}));
        CHECK(store.entries().size() == 2);
    }

    LightingBindingStore reloaded(path);
    CHECK(reloaded.load());
    CHECK(reloaded.entries().size() == 2);
    const LightingBinding* first = reloaded.find("cue-1");
    CHECK(first != nullptr);
    CHECK(first != nullptr && first->lightingId == "lg-1");
    CHECK(first != nullptr && first->lightingHash == hashOf('b'));

    // 同一素材在不同 cue 绑定不同灯光：Prepare 无法区分，保守返回 nullptr。
    CHECK(reloaded.findForPrepare("opening.mp4", hashOf('a')) == nullptr);

    CHECK(reloaded.removeItem("cue-2"));
    const LightingBinding* resolved = reloaded.findForPrepare("opening.mp4", hashOf('a'));
    CHECK(resolved != nullptr);
    CHECK(resolved != nullptr && resolved->lightingId == "lg-1");

    // 哈希不一致时不匹配。
    CHECK(reloaded.findForPrepare("opening.mp4", hashOf('f')) == nullptr);

    // 同一 itemId 覆盖更新。
    CHECK(reloaded.upsert(
        LightingBinding{"cue-1", "opening.mp4", hashOf('a'), "lg-9", hashOf('d'), 0,
                        MediaKind::Video, 3000}));
    CHECK(reloaded.find("cue-1") != nullptr);
    CHECK(reloaded.find("cue-1")->lightingId == "lg-9");
    CHECK(reloaded.entries().size() == 1);

    // 重新加载确认落盘内容。
    LightingBindingStore again(path);
    CHECK(again.load());
    CHECK(again.find("cue-1") != nullptr);
    CHECK(again.find("cue-1")->lightingHash == hashOf('d'));

    removeFile(path);
    removeFile(path + ".tmp");
    removeDirectory(lightingDirectory);
    removeDirectory(directory);
}

void memoryOnlyAndOffsets()
{
    LightingBindingStore store;
    CHECK(store.upsert(
        LightingBinding{"cue-1", "mat-1", hashOf('a'), "lg-1", hashOf('b'), 0,
                        MediaKind::Video, 3000}));
    CHECK(store.findForPrepare("mat-1", hashOf('a')) != nullptr);
    // 绑定未记录素材哈希时按素材 ID 通配。
    CHECK(store.upsert(LightingBinding{"cue-2", "mat-2", "", "lg-2", hashOf('c'), 0,
                                       MediaKind::Video, 3000}));
    CHECK(store.findForPrepare("mat-2", hashOf('f')) != nullptr);

    // 非零时间码偏移的条目在 P0 不参与 Prepare 解析。
    CHECK(store.upsert(
        LightingBinding{"cue-3", "mat-3", hashOf('a'), "lg-3", hashOf('b'), 5000,
                        MediaKind::Video, 3000}));
    CHECK(store.findForPrepare("mat-3", hashOf('a')) == nullptr);

    // 非法条目被拒绝。
    CHECK(!store.upsert(LightingBinding{"", "mat-1", "", "lg-1", hashOf('b'), 0,
                                        MediaKind::Video, 3000}));
    CHECK(!store.upsert(LightingBinding{"cue-4", "mat-1", "", "lg-1", "bad", 0,
                                        MediaKind::Video, 3000}));
    CHECK(!store.upsert(LightingBinding{"cue-4", "mat-1", "bad", "lg-1", hashOf('b'), 0,
                                        MediaKind::Video, 3000}));
    CHECK(!store.upsert(LightingBinding{"cue-4", "mat-1", "", "", hashOf('b'), 0,
                                        MediaKind::Video, 3000}));
}

void rejectsMalformedFiles()
{
    const std::string directory = workspace();
    const std::string path = joinPath(directory, "bindings.json");

    writeFile(path, "{ not json");
    LightingBindingStore broken(path);
    std::string detail;
    CHECK(!broken.load(&detail));
    CHECK(!detail.empty());

    writeFile(path, "{\"format\":\"OTHER\",\"version\":3,\"entries\":[]}");
    CHECK(!broken.load(&detail));

    // v1/v2 旧格式缺少 mediaKind/mediaFrameRateX100，直接拒绝。
    writeFile(path, "{\"format\":\"SP-LIGHTING-MAP\",\"version\":1,\"entries\":[]}");
    CHECK(!broken.load(&detail));

    writeFile(path, "{\"format\":\"SP-LIGHTING-MAP\",\"version\":2,\"entries\":[]}");
    CHECK(!broken.load(&detail));

    // 空表合法。
    writeFile(path, "{\"format\":\"SP-LIGHTING-MAP\",\"version\":3,\"entries\":[]}");
    CHECK(broken.load(&detail));
    CHECK(broken.entries().empty());

    // 重复 itemId 视为非法文件。
    writeFile(path,
              "{\"format\":\"SP-LIGHTING-MAP\",\"version\":3,\"entries\":["
              "{\"itemId\":\"cue-1\",\"materialId\":\"m\",\"materialHash\":\"\","
              "\"lightingId\":\"lg-1\",\"lightingHash\":\"" + hashOf('a') +
                  "\",\"timecodeOffsetUs\":0,"
                  "\"mediaKind\":\"video\",\"mediaFrameRateX100\":3000},"
                  "{\"itemId\":\"cue-1\",\"materialId\":\"m2\",\"materialHash\":\"\","
                  "\"lightingId\":\"lg-2\",\"lightingHash\":\"" + hashOf('b') +
                  "\",\"timecodeOffsetUs\":0,"
                  "\"mediaKind\":\"video\",\"mediaFrameRateX100\":3000}]}");
    CHECK(!broken.load(&detail));

    writeFile(path,
              "{\"format\":\"SP-LIGHTING-MAP\",\"version\":3,\"entries\":"
              "[{\"itemId\":\"cue-1\",\"materialId\":\"m\",\"materialHash\":\"\","
              "\"lightingId\":\"lg\",\"lightingHash\":\"bad\","
              "\"timecodeOffsetUs\":0,"
              "\"mediaKind\":\"video\",\"mediaFrameRateX100\":3000}]}");
    CHECK(!broken.load(&detail));

    // 视频绑定缺少帧率视为非法。
    writeFile(path,
              "{\"format\":\"SP-LIGHTING-MAP\",\"version\":3,\"entries\":"
              "[{\"itemId\":\"cue-1\",\"materialId\":\"m\",\"materialHash\":\"\","
              "\"lightingId\":\"lg\",\"lightingHash\":\"" + hashOf('a') +
                  "\",\"timecodeOffsetUs\":0,\"mediaKind\":\"video\"}]}");
    CHECK(!broken.load(&detail));

    // 音频绑定不要求帧率。
    writeFile(path,
              "{\"format\":\"SP-LIGHTING-MAP\",\"version\":3,\"entries\":"
              "[{\"itemId\":\"cue-1\",\"materialId\":\"m\",\"materialHash\":\"\","
              "\"lightingId\":\"lg\",\"lightingHash\":\"" + hashOf('a') +
                  "\",\"timecodeOffsetUs\":0,\"mediaKind\":\"audio\"}]}");
    CHECK(broken.load(&detail));

    writeFile(path,
              "{\"format\":\"SP-LIGHTING-MAP\",\"version\":3,\"entries\":"
              "[{\"itemId\":\"cue-1\",\"materialId\":\"m\",\"materialHash\":\"\","
              "\"lightingId\":\"lg\",\"lightingHash\":\"" + hashOf('a') +
                  "\",\"timecodeOffsetUs\":0,"
                  "\"mediaKind\":\"video\",\"mediaFrameRateX100\":3000}]}");
    CHECK(broken.load(&detail));

    removeFile(path);
    removeDirectory(directory);
}

} // namespace

int main()
{
    roundTripPersistence();
    memoryOnlyAndOffsets();
    rejectsMalformedFiles();

    if (g_failures != 0) {
        std::printf("%d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("lighting binding tests passed\n");
    return 0;
}
