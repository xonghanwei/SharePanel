#include "syncplayer/lighting/LightingAssetStore.h"

#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <utility>

#include "FileUtil.h"
#include "JsonUtil.h"
#include "Sha256.h"

namespace syncplayer::lighting {
namespace {

constexpr std::size_t kHeaderBytes = 64;
constexpr std::size_t kUniverseEntryBytes = 4;
constexpr std::uint16_t kFormatVersion = 0x0100;
constexpr std::uint16_t kMaxUniverseCount = 4096;
constexpr std::size_t kMaxMediaNameBytes = 512;
constexpr const char* kIndexFormat = "SP-LIGHTING-INDEX";
constexpr int kIndexVersion = 1;
const char kMagic[8] = {'A', 'R', 'T', 'R', 'E', 'C', '\0', '\0'};

struct ArtRecMetadata {
    std::uint64_t fileSize = 0;
    std::uint16_t frameRateX100 = 0;
    std::vector<std::uint16_t> universes;
    std::uint32_t totalFrames = 0;
    std::uint64_t durationUs = 0;
    std::string mediaFileName;
};

std::uint16_t readLe16(const std::uint8_t* data)
{
    return static_cast<std::uint16_t>(data[0]) |
        static_cast<std::uint16_t>(static_cast<std::uint16_t>(data[1]) << 8);
}

std::uint32_t readLe32(const std::uint8_t* data)
{
    std::uint32_t value = 0;
    for (int index = 0; index < 4; ++index) {
        value |= static_cast<std::uint32_t>(data[index]) << (index * 8);
    }
    return value;
}

std::uint64_t readLe64(const std::uint8_t* data)
{
    std::uint64_t value = 0;
    for (int index = 0; index < 8; ++index) {
        value |= static_cast<std::uint64_t>(data[index]) << (index * 8);
    }
    return value;
}

bool normalizeFrameRate(std::uint16_t raw, std::uint16_t& x100)
{
    switch (raw) {
    case 24:
    case 2400:
        x100 = 2400;
        return true;
    case 25:
    case 2500:
        x100 = 2500;
        return true;
    case 2997:
        x100 = 2997;
        return true;
    case 30:
    case 3000:
        x100 = 3000;
        return true;
    case 60:
    case 6000:
        x100 = 6000;
        return true;
    default:
        return false;
    }
}

bool isSafeLightingId(const std::string& value)
{
    if (value.empty() || value.size() > 128) {
        return false;
    }
    for (const char character : value) {
        const auto byte = static_cast<unsigned char>(character);
        const bool alpha = (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z');
        const bool digit = byte >= '0' && byte <= '9';
        if (!alpha && !digit && character != '-' && character != '_') {
            return false;
        }
    }
    return true;
}

bool isSha256Hex(const std::string& value)
{
    if (value.size() != 64) {
        return false;
    }
    for (const char character : value) {
        const auto byte = static_cast<unsigned char>(character);
        const bool digit = byte >= '0' && byte <= '9';
        const bool lower = byte >= 'a' && byte <= 'f';
        const bool upper = byte >= 'A' && byte <= 'F';
        if (!digit && !lower && !upper) {
            return false;
        }
    }
    return true;
}

bool readArtRecMetadata(const std::string& path, ArtRecMetadata& metadata, std::string& detail)
{
    std::FILE* file = std::fopen(path.c_str(), "rb");
    if (file == nullptr) {
        detail = "cannot open artrec file";
        return false;
    }
    if (std::fseek(file, 0, SEEK_END) != 0) {
        detail = "cannot seek artrec file";
        std::fclose(file);
        return false;
    }
    const long fileSize = std::ftell(file);
    if (fileSize < static_cast<long>(kHeaderBytes) || std::fseek(file, 0, SEEK_SET) != 0) {
        detail = "artrec file too small";
        std::fclose(file);
        return false;
    }
    metadata.fileSize = static_cast<std::uint64_t>(fileSize);

    std::uint8_t header[kHeaderBytes];
    if (std::fread(header, 1, sizeof(header), file) != sizeof(header)) {
        detail = "cannot read artrec header";
        std::fclose(file);
        return false;
    }
    if (std::memcmp(header, kMagic, sizeof(kMagic)) != 0) {
        detail = "artrec magic mismatch";
        std::fclose(file);
        return false;
    }
    if (readLe16(header + 8) != kFormatVersion) {
        detail = "unsupported artrec version";
        std::fclose(file);
        return false;
    }
    if (!normalizeFrameRate(readLe16(header + 10), metadata.frameRateX100)) {
        detail = "unsupported artrec frame rate";
        std::fclose(file);
        return false;
    }
    const std::uint16_t universeCount = readLe16(header + 14);
    metadata.totalFrames = readLe32(header + 16);
    metadata.durationUs = readLe64(header + 20);
    const std::uint32_t mediaOffset = readLe32(header + 36);
    const std::uint32_t mediaLength = readLe32(header + 40);

    if (universeCount == 0 || universeCount > kMaxUniverseCount) {
        detail = "invalid artrec universe count";
        std::fclose(file);
        return false;
    }
    const std::uint64_t tableBytes =
        static_cast<std::uint64_t>(universeCount) * kUniverseEntryBytes;
    if (kHeaderBytes + tableBytes > metadata.fileSize) {
        detail = "artrec universe table truncated";
        std::fclose(file);
        return false;
    }

    metadata.universes.reserve(universeCount);
    for (std::uint16_t index = 0; index < universeCount; ++index) {
        std::uint8_t entry[kUniverseEntryBytes];
        if (std::fread(entry, 1, sizeof(entry), file) != sizeof(entry)) {
            detail = "cannot read artrec universe table";
            std::fclose(file);
            return false;
        }
        if (entry[0] > 127 || entry[1] > 15 || entry[2] > 15) {
            detail = "invalid artrec universe entry";
            std::fclose(file);
            return false;
        }
        metadata.universes.push_back(static_cast<std::uint16_t>(
            (static_cast<std::uint16_t>(entry[0]) << 8) |
            (static_cast<std::uint16_t>(entry[1]) << 4) | entry[2]));
    }

    if (mediaLength > 0) {
        const std::uint64_t end =
            static_cast<std::uint64_t>(mediaOffset) + static_cast<std::uint64_t>(mediaLength);
        if (mediaLength > kMaxMediaNameBytes || end > metadata.fileSize ||
            std::fseek(file, static_cast<long>(mediaOffset), SEEK_SET) != 0) {
            detail = "invalid artrec media name range";
            std::fclose(file);
            return false;
        }
        std::string name(mediaLength, '\0');
        if (std::fread(&name[0], 1, mediaLength, file) != mediaLength) {
            detail = "cannot read artrec media name";
            std::fclose(file);
            return false;
        }
        while (!name.empty() && name.back() == '\0') {
            name.pop_back();
        }
        for (const char character : name) {
            const auto byte = static_cast<unsigned char>(character);
            if (byte < 0x20u || byte == 0x7Fu) {
                detail = "invalid artrec media name";
                std::fclose(file);
                return false;
            }
        }
        metadata.mediaFileName = std::move(name);
    }

    std::fclose(file);
    return true;
}

std::int64_t nowUnixMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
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

const std::string* stringField(const json::Value& object, const char* key)
{
    const json::Value* value = object.get(key);
    if (value == nullptr || value->type != json::Value::Type::String) {
        return nullptr;
    }
    return &value->text;
}

bool unsignedField(const json::Value& object, const char* key, std::uint64_t& out)
{
    const json::Value* value = object.get(key);
    if (value == nullptr || value->type != json::Value::Type::Number ||
        value->number < 0.0 || std::floor(value->number) != value->number) {
        return false;
    }
    out = static_cast<std::uint64_t>(value->number);
    return true;
}

bool validateAsset(const LightingAsset& asset, std::string& detail)
{
    if (!isSafeLightingId(asset.lightingId)) {
        detail = "invalid lightingId";
        return false;
    }
    if (!isSha256Hex(asset.sha256)) {
        detail = "invalid sha256";
        return false;
    }
    if (asset.universeCount == 0 || asset.universeCount != asset.universes.size()) {
        detail = "invalid universe metadata";
        return false;
    }
    return true;
}

} // namespace

bool operator==(const LightingAsset& lhs, const LightingAsset& rhs)
{
    return lhs.lightingId == rhs.lightingId && lhs.sha256 == rhs.sha256 &&
        lhs.sizeBytes == rhs.sizeBytes && lhs.frameRateX100 == rhs.frameRateX100 &&
        lhs.universeCount == rhs.universeCount && lhs.universes == rhs.universes &&
        lhs.totalFrames == rhs.totalFrames && lhs.durationUs == rhs.durationUs &&
        lhs.mediaFileName == rhs.mediaFileName && lhs.sourcePath == rhs.sourcePath &&
        lhs.importedAtMs == rhs.importedAtMs;
}

LightingAssetStore::LightingAssetStore(std::string rootDirectory)
    : root_(std::move(rootDirectory))
{
}

std::string LightingAssetStore::pathFor(const std::string& lightingId) const
{
    return joinPath(root_, lightingId + ".artrec");
}

const LightingAsset* LightingAssetStore::find(const std::string& lightingId) const
{
    for (const LightingAsset& asset : assets_) {
        if (asset.lightingId == lightingId) {
            return &asset;
        }
    }
    return nullptr;
}

bool LightingAssetStore::isAvailable(const std::string& lightingId) const
{
    return find(lightingId) != nullptr && pathExists(pathFor(lightingId));
}

bool LightingAssetStore::upsertAsset(LightingAsset asset)
{
    for (LightingAsset& existing : assets_) {
        if (existing.lightingId == asset.lightingId) {
            existing = std::move(asset);
            return true;
        }
    }
    assets_.push_back(std::move(asset));
    return true;
}

std::string LightingAssetStore::allocateId(const std::string& sha256) const
{
    const std::string base = "lg-" + sha256.substr(0, 12);
    std::string candidate = base;
    int suffix = 1;
    while (const LightingAsset* existing = find(candidate)) {
        if (existing->sha256 == sha256) {
            return candidate;
        }
        candidate = base + "-" + std::to_string(suffix++);
    }
    return candidate;
}

LightingImportResult LightingAssetStore::importFile(const std::string& sourcePath,
                                                    const std::string& lightingId)
{
    LightingImportResult result;
    if (root_.empty()) {
        result.detail = "lighting root directory is empty";
        return result;
    }
    ensureDirectories(root_);

    ArtRecMetadata metadata;
    if (!readArtRecMetadata(sourcePath, metadata, result.detail)) {
        return result;
    }

    std::string sourceHash;
    std::uint64_t sourceSize = 0;
    if (!sha256File(sourcePath, sourceHash, sourceSize)) {
        result.detail = "cannot hash artrec file";
        return result;
    }

    const std::string finalId =
        lightingId.empty() ? allocateId(sourceHash) : lightingId;
    if (!isSafeLightingId(finalId)) {
        result.detail = "invalid lightingId";
        return result;
    }

    const std::string targetPath = pathFor(finalId);
    const std::string temporaryPath = targetPath + ".tmp";
    std::uint64_t copied = 0;
    if (!copyFile(sourcePath, temporaryPath, copied, result.detail)) {
        removeFile(temporaryPath);
        return result;
    }

    // 校验临时文件，防止导入过程中源文件被改写。
    std::string copiedHash;
    std::uint64_t copiedSize = 0;
    if (!sha256File(temporaryPath, copiedHash, copiedSize) ||
        copiedHash != sourceHash || copiedSize != sourceSize) {
        result.detail = "source changed during import";
        removeFile(temporaryPath);
        return result;
    }
    if (!publishFile(temporaryPath, targetPath, result.detail)) {
        return result;
    }

    LightingAsset asset;
    asset.lightingId = finalId;
    asset.sha256 = sourceHash;
    asset.sizeBytes = sourceSize;
    asset.frameRateX100 = metadata.frameRateX100;
    asset.universeCount = static_cast<std::uint16_t>(metadata.universes.size());
    asset.universes = std::move(metadata.universes);
    asset.totalFrames = metadata.totalFrames;
    asset.durationUs = metadata.durationUs;
    asset.mediaFileName = std::move(metadata.mediaFileName);
    asset.sourcePath = sourcePath;
    asset.importedAtMs = nowUnixMs();

    upsertAsset(asset);
    std::string indexDetail;
    if (!saveIndex(&indexDetail)) {
        result.detail = "imported but index save failed: " + indexDetail;
        return result;
    }

    result.ok = true;
    result.asset = std::move(asset);
    return result;
}

bool LightingAssetStore::removeAsset(const std::string& lightingId, std::string* detail)
{
    for (auto iterator = assets_.begin(); iterator != assets_.end(); ++iterator) {
        if (iterator->lightingId == lightingId) {
            removeFile(pathFor(lightingId));
            assets_.erase(iterator);
            return saveIndex(detail);
        }
    }
    return true;
}

bool LightingAssetStore::load(std::string* detail)
{
    if (root_.empty()) {
        if (detail != nullptr) {
            *detail = "lighting root directory is empty";
        }
        return false;
    }

    std::string text;
    bool missing = false;
    std::string error;
    if (!readWholeFile(joinPath(root_, "index.json"), text, missing, error)) {
        if (missing) {
            assets_.clear();
            return true;
        }
        if (detail != nullptr) {
            *detail = error;
        }
        return false;
    }

    json::Value root;
    if (!json::parse(text, root, error)) {
        if (detail != nullptr) {
            *detail = "invalid lighting index JSON: " + error;
        }
        return false;
    }
    const std::string* format = stringField(root, "format");
    if (format == nullptr || *format != kIndexFormat) {
        if (detail != nullptr) {
            *detail = "unsupported lighting index format";
        }
        return false;
    }
    std::uint64_t version = 0;
    if (!unsignedField(root, "version", version) || version != kIndexVersion) {
        if (detail != nullptr) {
            *detail = "unsupported lighting index version";
        }
        return false;
    }
    const json::Value* list = root.get("assets");
    if (list == nullptr || list->type != json::Value::Type::Array) {
        if (detail != nullptr) {
            *detail = "lighting index assets must be an array";
        }
        return false;
    }

    std::vector<LightingAsset> parsed;
    parsed.reserve(list->array.size());
    for (const json::Value& item : list->array) {
        if (item.type != json::Value::Type::Object) {
            if (detail != nullptr) {
                *detail = "lighting asset must be an object";
            }
            return false;
        }
        LightingAsset asset;
        if (const std::string* value = stringField(item, "lightingId")) {
            asset.lightingId = *value;
        }
        if (const std::string* value = stringField(item, "sha256")) {
            asset.sha256 = *value;
        }
        if (const std::string* value = stringField(item, "mediaFileName")) {
            asset.mediaFileName = *value;
        }
        if (const std::string* value = stringField(item, "sourcePath")) {
            asset.sourcePath = *value;
        }

        std::uint64_t number = 0;
        if (!unsignedField(item, "sizeBytes", number)) {
            if (detail != nullptr) {
                *detail = "invalid lighting asset sizeBytes";
            }
            return false;
        }
        asset.sizeBytes = number;
        if (!unsignedField(item, "frameRateX100", number) || number > 0xFFFFu) {
            if (detail != nullptr) {
                *detail = "invalid lighting asset frameRateX100";
            }
            return false;
        }
        asset.frameRateX100 = static_cast<std::uint16_t>(number);
        if (!unsignedField(item, "totalFrames", number) || number > 0xFFFFFFFFu) {
            if (detail != nullptr) {
                *detail = "invalid lighting asset totalFrames";
            }
            return false;
        }
        asset.totalFrames = static_cast<std::uint32_t>(number);
        if (!unsignedField(item, "durationUs", number)) {
            if (detail != nullptr) {
                *detail = "invalid lighting asset durationUs";
            }
            return false;
        }
        asset.durationUs = number;
        if (!unsignedField(item, "importedAt", number)) {
            if (detail != nullptr) {
                *detail = "invalid lighting asset importedAt";
            }
            return false;
        }
        asset.importedAtMs = static_cast<std::int64_t>(number);

        const json::Value* universes = item.get("universes");
        if (universes == nullptr || universes->type != json::Value::Type::Array) {
            if (detail != nullptr) {
                *detail = "lighting asset universes must be an array";
            }
            return false;
        }
        for (const json::Value& entry : universes->array) {
            if (entry.type != json::Value::Type::Number || entry.number < 0.0 ||
                entry.number > 0x7FFFu || std::floor(entry.number) != entry.number) {
                if (detail != nullptr) {
                    *detail = "invalid lighting asset universe value";
                }
                return false;
            }
            asset.universes.push_back(static_cast<std::uint16_t>(entry.number));
        }
        asset.universeCount = static_cast<std::uint16_t>(asset.universes.size());

        std::string validation;
        if (!validateAsset(asset, validation)) {
            if (detail != nullptr) {
                *detail = validation;
            }
            return false;
        }
        for (const LightingAsset& existing : parsed) {
            if (existing.lightingId == asset.lightingId) {
                if (detail != nullptr) {
                    *detail = "duplicate lighting asset: " + asset.lightingId;
                }
                return false;
            }
        }
        parsed.push_back(std::move(asset));
    }

    assets_.swap(parsed);
    return true;
}

bool LightingAssetStore::saveIndex(std::string* detail) const
{
    if (root_.empty()) {
        if (detail != nullptr) {
            *detail = "lighting root directory is empty";
        }
        return false;
    }
    ensureDirectories(root_);

    std::string text;
    text.reserve(assets_.size() * 320 + 128);
    text += "{\n  \"format\": \"";
    text += kIndexFormat;
    text += "\",\n  \"version\": ";
    text += std::to_string(kIndexVersion);
    text += ",\n  \"assets\": [";
    for (std::size_t index = 0; index < assets_.size(); ++index) {
        const LightingAsset& asset = assets_[index];
        text += index == 0 ? "\n" : ",\n";
        text += "    {\n      \"lightingId\": \"";
        text += json::escape(asset.lightingId);
        text += "\",\n      \"sha256\": \"";
        text += json::escape(asset.sha256);
        text += "\",\n      \"sizeBytes\": ";
        text += std::to_string(asset.sizeBytes);
        text += ",\n      \"frameRateX100\": ";
        text += std::to_string(asset.frameRateX100);
        text += ",\n      \"totalFrames\": ";
        text += std::to_string(asset.totalFrames);
        text += ",\n      \"durationUs\": ";
        text += std::to_string(asset.durationUs);
        text += ",\n      \"universes\": [";
        for (std::size_t universe = 0; universe < asset.universes.size(); ++universe) {
            if (universe != 0) {
                text += ", ";
            }
            text += std::to_string(asset.universes[universe]);
        }
        text += "],\n      \"mediaFileName\": \"";
        text += json::escape(asset.mediaFileName);
        text += "\",\n      \"sourcePath\": \"";
        text += json::escape(asset.sourcePath);
        text += "\",\n      \"importedAt\": ";
        text += std::to_string(asset.importedAtMs);
        text += "\n    }";
    }
    text += assets_.empty() ? "]\n}\n" : "\n  ]\n}\n";

    const std::string indexPath = joinPath(root_, "index.json");
    const std::string temporaryPath = indexPath + ".tmp";
    std::string error;
    if (!writeWholeFile(temporaryPath, text, error)) {
        removeFile(temporaryPath);
        if (detail != nullptr) {
            *detail = error;
        }
        return false;
    }
    if (!publishFile(temporaryPath, indexPath, error)) {
        if (detail != nullptr) {
            *detail = error;
        }
        return false;
    }
    return true;
}

} // namespace syncplayer::lighting
