#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#ifdef _WIN32
#  include <direct.h>
#else
#  include <sys/stat.h>
#  include <unistd.h>
#endif

#include "syncplayer/lighting/LightingAssetStore.h"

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

std::string readFile(const std::string& path)
{
    std::string content;
    std::FILE* file = std::fopen(path.c_str(), "rb");
    if (file == nullptr) {
        return content;
    }
    char buffer[4096];
    std::size_t read = 0;
    while ((read = std::fread(buffer, 1, sizeof(buffer), file)) > 0) {
        content.append(buffer, read);
    }
    std::fclose(file);
    return content;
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

void appendLe16(std::string& out, std::uint16_t value)
{
    out.push_back(static_cast<char>(value & 0xFFu));
    out.push_back(static_cast<char>((value >> 8) & 0xFFu));
}

void appendLe32(std::string& out, std::uint32_t value)
{
    for (int shift = 0; shift < 32; shift += 8) {
        out.push_back(static_cast<char>((value >> shift) & 0xFFu));
    }
}

void appendLe64(std::string& out, std::uint64_t value)
{
    for (int shift = 0; shift < 64; shift += 8) {
        out.push_back(static_cast<char>((value >> shift) & 0xFFu));
    }
}

struct Universe {
    std::uint8_t net = 0;
    std::uint8_t subNet = 0;
    std::uint8_t universe = 0;
    std::uint8_t channels = 0;
};

std::string buildArtRec(std::uint16_t frameRate,
                        std::uint32_t totalFrames,
                        std::uint64_t durationUs,
                        const std::string& mediaFileName,
                        const std::vector<Universe>& universes)
{
    std::string data;
    data.append("ARTREC", 6);
    data.append(2, '\0');
    appendLe16(data, 0x0100);
    appendLe16(data, frameRate);
    data.push_back(0); // timeCodeType
    data.push_back(0); // timeCodeFormat
    appendLe16(data, static_cast<std::uint16_t>(universes.size()));
    appendLe32(data, totalFrames);
    appendLe64(data, durationUs);
    appendLe64(data, 0); // createTimestamp
    const std::uint32_t mediaOffset =
        static_cast<std::uint32_t>(64 + universes.size() * 4);
    appendLe32(data, mediaOffset);
    appendLe32(data, static_cast<std::uint32_t>(mediaFileName.size()));
    data.append(20, '\0');
    for (const Universe& entry : universes) {
        data.push_back(static_cast<char>(entry.net));
        data.push_back(static_cast<char>(entry.subNet));
        data.push_back(static_cast<char>(entry.universe));
        data.push_back(static_cast<char>(entry.channels));
    }
    data += mediaFileName;
    // 追加一段伪帧数据，模拟真实文件体。
    data.append(32, '\0');
    return data;
}

std::string workspace()
{
    const std::string directory = joinPath(temporaryRoot(), "sp_lighting_asset_tests");
    const std::string root = joinPath(directory, "lighting");
    removeFile(joinPath(directory, "show.artrec"));
    removeFile(joinPath(directory, "show2.artrec"));
    removeFile(joinPath(directory, "bad.artrec"));
    removeFile(joinPath(root, "index.json"));
    removeFile(joinPath(root, "index.json.tmp"));
    removeDirectory(root);
    removeDirectory(directory);
    makeDirectory(directory);
    return root;
}

const std::vector<Universe> kUniverses = {
    Universe{0, 0, 1, 0},
    Universe{0, 0, 2, 0},
};

void importAndReload()
{
    const std::string root = workspace();
    const std::string source = joinPath(temporaryRoot(), "sp_lighting_asset_tests/show.artrec");
    const std::string content = buildArtRec(30, 90, 3000000, "show.mp4", kUniverses);
    writeFile(source, content);

    LightingAssetStore store(root);
    std::string detail;
    CHECK(store.load(&detail));
    CHECK(store.entries().empty());

    const LightingImportResult result = store.importFile(source);
    CHECK(result.ok);
    CHECK(!result.asset.lightingId.empty());
    CHECK(result.asset.lightingId.rfind("lg-", 0) == 0);
    CHECK(result.asset.sha256.size() == 64);
    CHECK(result.asset.sizeBytes == content.size());
    CHECK(result.asset.frameRateX100 == 3000);
    CHECK(result.asset.universeCount == 2);
    CHECK(result.asset.universes == std::vector<std::uint16_t>({1, 2}));
    CHECK(result.asset.totalFrames == 90);
    CHECK(result.asset.durationUs == 3000000);
    CHECK(result.asset.mediaFileName == "show.mp4");
    CHECK(result.asset.importedAtMs > 0);
    CHECK(fileExists(store.pathFor(result.asset.lightingId)));
    CHECK(readFile(store.pathFor(result.asset.lightingId)) == content);
    CHECK(fileExists(joinPath(root, "index.json")));

    LightingAssetStore reloaded(root);
    CHECK(reloaded.load(&detail));
    const LightingAsset* asset = reloaded.find(result.asset.lightingId);
    CHECK(asset != nullptr);
    CHECK(asset != nullptr && *asset == result.asset);
    CHECK(reloaded.entries().size() == 1);

    // 同一内容重复导入复用 lightingId。
    const LightingImportResult again = reloaded.importFile(source);
    CHECK(again.ok);
    CHECK(again.asset.lightingId == result.asset.lightingId);
    CHECK(reloaded.entries().size() == 1);
}

void replaceKeepsId()
{
    const std::string root = workspace();
    const std::string source = joinPath(temporaryRoot(), "sp_lighting_asset_tests/show.artrec");
    writeFile(source, buildArtRec(30, 90, 3000000, "show.mp4", kUniverses));

    LightingAssetStore store(root);
    CHECK(store.load());
    const LightingImportResult first = store.importFile(source);
    CHECK(first.ok);

    const std::string replacement = joinPath(temporaryRoot(),
                                             "sp_lighting_asset_tests/show2.artrec");
    const std::string replacementContent =
        buildArtRec(25, 75, 2500000, "show2.mp4",
                    std::vector<Universe>{Universe{0, 0, 3, 0}});
    writeFile(replacement, replacementContent);

    const LightingImportResult second =
        store.importFile(replacement, first.asset.lightingId);
    CHECK(second.ok);
    CHECK(second.asset.lightingId == first.asset.lightingId);
    CHECK(second.asset.sha256 != first.asset.sha256);
    CHECK(second.asset.frameRateX100 == 2500);
    CHECK(second.asset.universeCount == 1);
    CHECK(store.entries().size() == 1);
    CHECK(readFile(store.pathFor(first.asset.lightingId)) == replacementContent);
}

void rejectsInvalidFiles()
{
    const std::string root = workspace();
    const std::string directory = joinPath(temporaryRoot(), "sp_lighting_asset_tests");
    const std::string bad = joinPath(directory, "bad.artrec");
    LightingAssetStore store(root);
    CHECK(store.load());

    CHECK(!store.importFile(joinPath(directory, "missing.artrec")).ok);

    std::string content = buildArtRec(30, 10, 100000, "", kUniverses);
    content[0] = 'X';
    writeFile(bad, content);
    CHECK(!store.importFile(bad).ok);

    content = buildArtRec(30, 10, 100000, "", kUniverses);
    content[8] = 0x01;
    content[9] = 0x02; // version 0x0201
    writeFile(bad, content);
    CHECK(!store.importFile(bad).ok);

    writeFile(bad, buildArtRec(50, 10, 100000, "", kUniverses));
    CHECK(!store.importFile(bad).ok);

    writeFile(bad, buildArtRec(30, 10, 100000, "", {}));
    CHECK(!store.importFile(bad).ok);

    // Universe 表被截断（声明 2 个，仅 1 个条目）。
    content = buildArtRec(30, 10, 100000, "", kUniverses);
    content.resize(68);
    writeFile(bad, content);
    CHECK(!store.importFile(bad).ok);

    writeFile(bad, buildArtRec(30, 10, 100000, "", kUniverses));
    CHECK(!store.importFile(bad, "a/b").ok);
    CHECK(!store.importFile(bad, "..").ok);
    CHECK(store.entries().empty());
}

void rejectsInvalidIndex()
{
    const std::string root = workspace();
    makeDirectory(root);
    writeFile(joinPath(root, "index.json"), "{ not json");
    LightingAssetStore store(root);
    std::string detail;
    CHECK(!store.load(&detail));
    CHECK(!detail.empty());
}

void availabilityCheck()
{
    const std::string root = workspace();
    const std::string source = joinPath(temporaryRoot(), "sp_lighting_asset_tests/show.artrec");
    writeFile(source, buildArtRec(30, 30, 1000000, "", kUniverses));

    LightingAssetStore store(root);
    CHECK(store.load());
    const LightingImportResult result = store.importFile(source);
    CHECK(result.ok);
    CHECK(store.isAvailable(result.asset.lightingId));
    CHECK(!store.isAvailable("lg-missing"));

    removeFile(store.pathFor(result.asset.lightingId));
    CHECK(!store.isAvailable(result.asset.lightingId));
    CHECK(store.find(result.asset.lightingId) != nullptr);
}

} // namespace

int main()
{
    importAndReload();
    replaceKeepsId();
    rejectsInvalidFiles();
    rejectsInvalidIndex();
    availabilityCheck();

    if (g_failures != 0) {
        std::printf("%d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("lighting asset tests passed\n");
    return 0;
}
