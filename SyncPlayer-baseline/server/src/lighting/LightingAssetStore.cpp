#include "syncplayer/lighting/LightingAssetStore.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <random>
#include <utility>

#if defined(_WIN32)
#  include <windows.h>
#endif

#include "FileUtil.h"
#include "JsonUtil.h"
#include "Sha256.h"

namespace syncplayer::lighting {
namespace {

constexpr std::size_t kHeaderBytes = 64;
constexpr std::size_t kUniverseEntryBytes = 4;
// 帧记录头 15 字节（u32 frameIndex | u64 timestampUs | u8 flags | u16 blockCount）。
constexpr std::size_t kFrameRecordHeaderBytes = 15;
// Universe 数据块头 4 字节（u8 universeIndex | u8 dataType | u16 dataLength）。
constexpr std::size_t kBlockHeaderBytes = 4;
constexpr std::uint16_t kFormatVersion = 0x0100;
constexpr std::uint16_t kMaxUniverseCount = 4096;
constexpr std::size_t kMaxMediaNameBytes = 512;
constexpr const char* kIndexFormat = "SP-LIGHTING-INDEX";
constexpr int kIndexVersion = 2;
const char kMagic[8] = {'A', 'R', 'T', 'R', 'E', 'C', '\0', '\0'};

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

bool isSafeEntryId(const std::string& value)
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

bool isSafeFileName(const std::string& value)
{
    if (value.empty() || value.size() > 255) {
        return false;
    }
    if (value == "." || value == "..") {
        return false;
    }
    for (const char character : value) {
        if (character == '/' || character == '\\' || character == ':' ||
            character == '*' || character == '?' || character == '"' ||
            character == '<' || character == '>' || character == '|') {
            return false;
        }
    }
    return true;
}

bool readArtRecMetadata(const std::string& path, ArtRecInfo& info, std::string& detail)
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
    info.fileSizeBytes = static_cast<std::uint64_t>(fileSize);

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
    if (!normalizeFrameRate(readLe16(header + 10), info.frameRateX100)) {
        detail = "unsupported artrec frame rate";
        std::fclose(file);
        return false;
    }
    const std::uint16_t universeCount = readLe16(header + 14);
    info.totalFrames = readLe32(header + 16);
    info.durationUs = readLe64(header + 20);
    const std::uint32_t mediaOffset = readLe32(header + 36);
    const std::uint32_t mediaLength = readLe32(header + 40);

    if (universeCount == 0 || universeCount > kMaxUniverseCount) {
        detail = "invalid artrec universe count";
        std::fclose(file);
        return false;
    }
    const std::uint64_t tableBytes =
        static_cast<std::uint64_t>(universeCount) * kUniverseEntryBytes;
    if (kHeaderBytes + tableBytes > info.fileSizeBytes) {
        detail = "artrec universe table truncated";
        std::fclose(file);
        return false;
    }

    info.universes.clear();
    info.universes.reserve(universeCount);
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
        info.universes.push_back(static_cast<std::uint16_t>(
            (static_cast<std::uint16_t>(entry[0]) << 8) |
            (static_cast<std::uint16_t>(entry[1]) << 4) | entry[2]));
    }

    info.mediaFileName.clear();

    // 帧记录区：头 64 字节 + Universe 表之后。每条记录 = 15 字节帧头 + N 个数据块。
    // 帧头布局：u32 frameIndex | u64 timestampUs | u8 flags | u16 blockCount。
    // 起播点取首帧 timestampUs，停止点取末帧 timestampUs。
    info.firstFrameTimestampUs = 0;
    info.lastFrameTimestampUs = 0;
    if (info.totalFrames > 0 &&
        std::fseek(file, static_cast<long>(kHeaderBytes + tableBytes), SEEK_SET) == 0) {
        bool framesParsed = true;
        const std::uint32_t maxBlocks = static_cast<std::uint32_t>(universeCount) + 1;
        for (std::uint32_t index = 0; index < info.totalFrames; ++index) {
            std::uint8_t record[kFrameRecordHeaderBytes];
            if (std::fread(record, 1, sizeof(record), file) != sizeof(record)) {
                framesParsed = false;
                break;
            }
            const std::uint64_t timestampUs = readLe64(record + 4);
            const std::uint16_t blockCount = readLe16(record + 13);
            if (blockCount > maxBlocks) {
                framesParsed = false;
                break;
            }
            if (index == 0) {
                info.firstFrameTimestampUs = static_cast<std::int64_t>(timestampUs);
            }
            info.lastFrameTimestampUs = static_cast<std::int64_t>(timestampUs);
            for (std::uint16_t block = 0; block < blockCount; ++block) {
                std::uint8_t blockHeader[kBlockHeaderBytes];
                if (std::fread(blockHeader, 1, sizeof(blockHeader), file) != sizeof(blockHeader)) {
                    framesParsed = false;
                    break;
                }
                const std::uint16_t dataLength = readLe16(blockHeader + 2);
                if (std::fseek(file, static_cast<long>(dataLength), SEEK_CUR) != 0) {
                    framesParsed = false;
                    break;
                }
            }
            if (!framesParsed) {
                break;
            }
        }
        if (!framesParsed) {
            // 记录不完整时不展示可疑值，避免“编造”起止点。
            info.firstFrameTimestampUs = 0;
            info.lastFrameTimestampUs = 0;
        }
    }

    if (mediaLength > 0) {
        const std::uint64_t end =
            static_cast<std::uint64_t>(mediaOffset) + static_cast<std::uint64_t>(mediaLength);
        if (mediaLength > kMaxMediaNameBytes || end > info.fileSizeBytes ||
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
        info.mediaFileName = std::move(name);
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

std::string fileStem(const std::string& path)
{
    std::string name = path;
    const std::size_t slash = name.find_last_of("/\\");
    if (slash != std::string::npos) {
        name = name.substr(slash + 1);
    }
    const std::size_t dot = name.find_last_of('.');
    if (dot != std::string::npos && dot > 0) {
        name = name.substr(0, dot);
    }
    return name;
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

std::string jsonString(const std::string& value)
{
    return "\"" + json::escape(value) + "\"";
}

std::string encodeCrockford(std::uint64_t value, int chars)
{
    static const char* alphabet = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";
    std::string out(static_cast<std::size_t>(chars), '0');
    for (int index = chars - 1; index >= 0; --index) {
        out[static_cast<std::size_t>(index)] = alphabet[value & 0x1F];
        value >>= 5;
    }
    return out;
}

std::mt19937_64& randomEngine()
{
    static std::mt19937_64 engine([] {
        std::random_device device;
        const auto now = static_cast<std::uint64_t>(nowUnixMs());
        std::seed_seq seed{device(), device(), static_cast<unsigned>(now),
                           static_cast<unsigned>(now >> 32)};
        return std::mt19937_64(seed);
    }());
    return engine;
}

std::string makeEntryId()
{
    const std::uint64_t timestamp =
        static_cast<std::uint64_t>(nowUnixMs()) & 0xFFFFFFFFFFFFULL; // 48 bit
    const std::uint64_t highRandom = randomEngine()() & 0xFFFFFFFFFFULL; // 40 bit
    const std::uint64_t lowRandom = randomEngine()() & 0xFFFFFFFFFFULL;  // 40 bit
    return "le_" + encodeCrockford(timestamp, 10) +
        encodeCrockford(highRandom, 8) + encodeCrockford(lowRandom, 8);
}

bool isAudioKind(LightingMediaKind kind)
{
    return kind == LightingMediaKind::Audio;
}

bool parseMediaKind(const std::string& value, LightingMediaKind& kind)
{
    if (value == "audio") {
        kind = LightingMediaKind::Audio;
        return true;
    }
    if (value == "video") {
        kind = LightingMediaKind::Video;
        return true;
    }
    return false;
}

#if defined(_WIN32)
std::wstring utf8ToWide(const std::string& value)
{
    if (value.empty()) {
        return {};
    }
    const int length = MultiByteToWideChar(CP_UTF8, 0, value.data(),
                                           static_cast<int>(value.size()), nullptr, 0);
    if (length <= 0) {
        return {};
    }
    std::wstring result(static_cast<std::size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, value.data(), static_cast<int>(value.size()),
                        &result[0], length);
    return result;
}

std::string wideToUtf8(const std::wstring& value)
{
    if (value.empty()) {
        return {};
    }
    const int length = WideCharToMultiByte(CP_UTF8, 0, value.data(),
                                           static_cast<int>(value.size()), nullptr, 0,
                                           nullptr, nullptr);
    if (length <= 0) {
        return {};
    }
    std::string result(static_cast<std::size_t>(length), '\0');
    WideCharToMultiByte(CP_UTF8, 0, value.data(), static_cast<int>(value.size()),
                        &result[0], length, nullptr, nullptr);
    return result;
}
#endif

} // namespace

bool readArtRecFrameRateX100(const std::string& path,
                             std::uint16_t& frameRateX100,
                             std::string& detail)
{
    ArtRecInfo info;
    if (!readArtRecMetadata(path, info, detail)) {
        return false;
    }
    frameRateX100 = info.frameRateX100;
    return true;
}

bool LightingAssetStore::readArtRecInfo(const std::string& path,
                                        ArtRecInfo& info,
                                        std::string* detail)
{
    std::string error;
    if (!readArtRecMetadata(path, info, error)) {
        if (detail != nullptr) {
            *detail = error;
        }
        return false;
    }
    return true;
}

LightingAssetStore::LightingAssetStore(std::string rootDirectory)
    : root_(std::move(rootDirectory))
{
}

std::string LightingAssetStore::filesDirectory() const
{
    return joinPath(root_, "files");
}

std::string LightingAssetStore::pathFor(const LightingEntry& entry) const
{
    return joinPath(filesDirectory(), entry.fileName);
}

std::string LightingAssetStore::allocateEntryId()
{
    for (;;) {
        const std::string candidate = makeEntryId();
        if (findByEntryId(candidate) == nullptr) {
            return candidate;
        }
    }
}

const LightingEntry* LightingAssetStore::findByEntryId(const std::string& entryId) const
{
    for (const LightingEntry& entry : entries_) {
        if (entry.entryId == entryId) {
            return &entry;
        }
    }
    return nullptr;
}

const LightingEntry* LightingAssetStore::findByFileName(const std::string& fileName) const
{
    for (const LightingEntry& entry : entries_) {
        if (entry.fileName == fileName) {
            return &entry;
        }
    }
    return nullptr;
}

const LightingEntry* LightingAssetStore::findByMaterial(const std::string& mediaMaterialId) const
{
    if (mediaMaterialId.empty()) {
        return nullptr;
    }
    for (const LightingEntry& entry : entries_) {
        if (entry.mediaMaterialId == mediaMaterialId) {
            return &entry;
        }
    }
    return nullptr;
}

std::vector<LightingFileInfo> LightingAssetStore::scanFiles(std::string* detail) const
{
    std::vector<LightingFileInfo> files;
    const std::string directory = filesDirectory();

#if defined(_WIN32)
    const std::wstring pattern = utf8ToWide(directory + "\\*.artrec");
    WIN32_FIND_DATAW data;
    HANDLE handle = FindFirstFileW(pattern.c_str(), &data);
    if (handle == INVALID_HANDLE_VALUE) {
        return files;
    }
    do {
        if ((data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            continue;
        }
        LightingFileInfo info;
        info.fileName = wideToUtf8(data.cFileName);
        if (info.fileName.empty()) {
            continue;
        }
        info.filePath = joinPath(directory, info.fileName);
        std::string fileDetail;
        info.valid = readArtRecMetadata(info.filePath, info.artrec, fileDetail);
        info.sizeBytes = info.artrec.fileSizeBytes;
        info.detail = fileDetail;
        sha256File(info.filePath, info.sha256, info.sizeBytes);
        files.push_back(std::move(info));
    } while (FindNextFileW(handle, &data) != 0);
    FindClose(handle);
#else
    if (detail != nullptr) {
        *detail = "lighting library scan is only implemented on Windows";
    }
#endif

    std::sort(files.begin(), files.end(), [](const LightingFileInfo& lhs,
                                             const LightingFileInfo& rhs) {
        return lhs.fileName < rhs.fileName;
    });
    return files;
}

LightingEntryResult LightingAssetStore::associateFile(const std::string& fileName,
                                                      const std::string& name,
                                                      const std::string& mediaMaterialId,
                                                      const std::string& mediaMaterialHash,
                                                      std::uint16_t mediaFrameRateX100,
                                                      LightingMediaKind mediaKind,
                                                      std::int64_t timecodeOffsetUs,
                                                      const std::string& legacyItemId)
{
    LightingEntryResult result;
    if (!isSafeFileName(fileName) || mediaMaterialId.empty()) {
        result.status = LightingEntryStatus::InvalidArgument;
        result.detail = "file name and material id are required";
        return result;
    }
    if (timecodeOffsetUs < 0) {
        result.status = LightingEntryStatus::InvalidArgument;
        result.detail = "timecode offset must not be negative";
        return result;
    }

    const std::string filePath = joinPath(filesDirectory(), fileName);
    ArtRecInfo info;
    std::string error;
    if (!readArtRecMetadata(filePath, info, error)) {
        result.status = LightingEntryStatus::InvalidFile;
        result.detail = error;
        return result;
    }

    if (const LightingEntry* existing = findByMaterial(mediaMaterialId)) {
        result.status = LightingEntryStatus::MaterialTaken;
        result.detail = "material already has a lighting entry";
        result.existingEntryId = existing->entryId;
        result.existingName = existing->name;
        result.existingMaterialId = existing->mediaMaterialId;
        return result;
    }
    if (const LightingEntry* existing = findByFileName(fileName)) {
        result.status = LightingEntryStatus::FileTaken;
        result.detail = "lighting file already linked to a material";
        result.existingEntryId = existing->entryId;
        result.existingName = existing->name;
        result.existingMaterialId = existing->mediaMaterialId;
        return result;
    }

    std::string sha256;
    std::uint64_t sizeBytes = 0;
    sha256File(filePath, sha256, sizeBytes);

    LightingEntry entry;
    entry.entryId = allocateEntryId();
    entry.name = name.empty() ? fileStem(fileName) : name;
    entry.fileName = fileName;
    entry.fileSha256 = std::move(sha256);
    entry.fileSizeBytes = sizeBytes;
    entry.artrecFrameRateX100 = info.frameRateX100;
    entry.universes = std::move(info.universes);
    entry.totalFrames = info.totalFrames;
    entry.durationUs = info.durationUs;
    entry.mediaMaterialId = mediaMaterialId;
    entry.mediaMaterialHash = mediaMaterialHash;
    entry.mediaFrameRateX100 = mediaFrameRateX100;
    entry.mediaKind = mediaKind;
    entry.timecodeOffsetUs = timecodeOffsetUs;
    entry.stopPointUs = timecodeOffsetUs + static_cast<std::int64_t>(info.durationUs);
    entry.mediaFileNameInArtRec = std::move(info.mediaFileName);
    entry.legacyItemId = legacyItemId;
    entry.createdAtMs = nowUnixMs();
    entry.updatedAtMs = entry.createdAtMs;

    if (!appendEntry(entry, &error)) {
        result.status = LightingEntryStatus::IoError;
        result.detail = error;
        return result;
    }

    result.ok = true;
    result.status = LightingEntryStatus::Ok;
    result.entry = std::move(entry);
    return result;
}

bool LightingAssetStore::appendEntry(LightingEntry entry, std::string* detail)
{
    entries_.push_back(std::move(entry));
    std::string error;
    if (!saveIndex(&error)) {
        entries_.pop_back();
        if (detail != nullptr) {
            *detail = error;
        }
        return false;
    }
    return true;
}

bool LightingAssetStore::updateEntry(const std::string& entryId,
                                     const std::string& name,
                                     std::int64_t timecodeOffsetUs,
                                     std::string* detail)
{
    if (timecodeOffsetUs < 0) {
        if (detail != nullptr) {
            *detail = "timecode offset must not be negative";
        }
        return false;
    }
    for (LightingEntry& entry : entries_) {
        if (entry.entryId != entryId) {
            continue;
        }
        if (!name.empty()) {
            entry.name = name;
        }
        entry.timecodeOffsetUs = timecodeOffsetUs;
        entry.updatedAtMs = nowUnixMs();
        return saveIndex(detail);
    }
    if (detail != nullptr) {
        *detail = "lighting entry not found";
    }
    return false;
}

bool LightingAssetStore::removeEntry(const std::string& entryId, std::string* detail)
{
    for (auto iterator = entries_.begin(); iterator != entries_.end(); ++iterator) {
        if (iterator->entryId != entryId) {
            continue;
        }
        LightingEntry removed = *iterator;
        entries_.erase(iterator);
        std::string error;
        if (!saveIndex(&error)) {
            entries_.insert(entries_.begin(), std::move(removed));
            if (detail != nullptr) {
                *detail = error;
            }
            return false;
        }
        return true;
    }
    if (detail != nullptr) {
        *detail = "lighting entry not found";
    }
    return false;
}

bool LightingAssetStore::deleteFile(const std::string& fileName, std::string* detail)
{
    if (!isSafeFileName(fileName)) {
        if (detail != nullptr) {
            *detail = "invalid file name";
        }
        return false;
    }
    const std::string filePath = joinPath(filesDirectory(), fileName);
    if (pathExists(filePath) && !removeFile(filePath)) {
        if (detail != nullptr) {
            *detail = "cannot remove lighting file";
        }
        return false;
    }
    for (auto iterator = entries_.begin(); iterator != entries_.end(); ++iterator) {
        if (iterator->fileName == fileName) {
            entries_.erase(iterator);
            break;
        }
    }
    return saveIndex(detail);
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
            entries_.clear();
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
    const json::Value* list = root.get("entries");
    if (list == nullptr || list->type != json::Value::Type::Array) {
        if (detail != nullptr) {
            *detail = "lighting index entries must be an array";
        }
        return false;
    }

    std::vector<LightingEntry> parsed;
    parsed.reserve(list->array.size());
    for (const json::Value& item : list->array) {
        if (item.type != json::Value::Type::Object) {
            if (detail != nullptr) {
                *detail = "lighting entry must be an object";
            }
            return false;
        }
        LightingEntry entry;
        if (const std::string* value = stringField(item, "entryId")) {
            entry.entryId = *value;
        }
        if (const std::string* value = stringField(item, "name")) {
            entry.name = *value;
        }
        if (const std::string* value = stringField(item, "fileName")) {
            entry.fileName = *value;
        }
        if (const std::string* value = stringField(item, "sha256")) {
            entry.fileSha256 = *value;
        }
        if (const std::string* value = stringField(item, "mediaMaterialId")) {
            entry.mediaMaterialId = *value;
        }
        if (const std::string* value = stringField(item, "mediaMaterialHash")) {
            entry.mediaMaterialHash = *value;
        }
        if (const std::string* value = stringField(item, "mediaKind")) {
            if (!parseMediaKind(*value, entry.mediaKind)) {
                if (detail != nullptr) {
                    *detail = "invalid mediaKind";
                }
                return false;
            }
        }
        if (const std::string* value = stringField(item, "mediaFileNameInArtRec")) {
            entry.mediaFileNameInArtRec = *value;
        }
        if (const std::string* value = stringField(item, "legacyItemId")) {
            entry.legacyItemId = *value;
        }

        std::uint64_t number = 0;
        if (!unsignedField(item, "sizeBytes", number)) {
            if (detail != nullptr) {
                *detail = "invalid entry sizeBytes";
            }
            return false;
        }
        entry.fileSizeBytes = number;
        if (unsignedField(item, "frameRateX100", number) && number <= 0xFFFFu) {
            entry.artrecFrameRateX100 = static_cast<std::uint16_t>(number);
        }
        if (unsignedField(item, "totalFrames", number) && number <= 0xFFFFFFFFu) {
            entry.totalFrames = static_cast<std::uint32_t>(number);
        }
        if (unsignedField(item, "durationUs", number)) {
            entry.durationUs = number;
        }
        if (unsignedField(item, "mediaFrameRateX100", number) && number <= 0xFFFFu) {
            entry.mediaFrameRateX100 = static_cast<std::uint16_t>(number);
        }
        if (unsignedField(item, "timecodeOffsetUs", number)) {
            entry.timecodeOffsetUs = static_cast<std::int64_t>(number);
        }
        if (unsignedField(item, "stopPointUs", number)) {
            entry.stopPointUs = static_cast<std::int64_t>(number);
        }
        // 旧索引没有 stopPointUs：按“起播点 + 时长”补齐（起播点为 0 也成立）。
        if (entry.durationUs > 0 && entry.stopPointUs <= entry.timecodeOffsetUs) {
            entry.stopPointUs = entry.timecodeOffsetUs +
                static_cast<std::int64_t>(entry.durationUs);
        }
        if (unsignedField(item, "createdAtMs", number)) {
            entry.createdAtMs = static_cast<std::int64_t>(number);
        }
        if (unsignedField(item, "updatedAtMs", number)) {
            entry.updatedAtMs = static_cast<std::int64_t>(number);
        }
        if (const json::Value* universes = item.get("universes")) {
            if (universes->type != json::Value::Type::Array) {
                if (detail != nullptr) {
                    *detail = "invalid universes";
                }
                return false;
            }
            for (const json::Value& value : universes->array) {
                if (value.type != json::Value::Type::Number || value.number < 0.0 ||
                    value.number > 65535.0 || std::floor(value.number) != value.number) {
                    if (detail != nullptr) {
                        *detail = "invalid universe value";
                    }
                    return false;
                }
                entry.universes.push_back(static_cast<std::uint16_t>(value.number));
            }
        }
        if (!isSafeEntryId(entry.entryId) || !isSafeFileName(entry.fileName) ||
            entry.mediaMaterialId.empty()) {
            if (detail != nullptr) {
                *detail = "invalid lighting entry";
            }
            return false;
        }
        parsed.push_back(std::move(entry));
    }

    entries_ = std::move(parsed);
    if (const json::Value* migration = root.get("migration")) {
        std::uint64_t importedAt = 0;
        if (unsignedField(*migration, "bindingsImportedAtMs", importedAt)) {
            bindingsImportedAtMs_ = static_cast<std::int64_t>(importedAt);
        }
    }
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
    text += "{\n  \"format\": ";
    text += jsonString(kIndexFormat);
    text += ",\n  \"version\": ";
    text += std::to_string(kIndexVersion);
    text += ",\n  \"entries\": [";
    for (std::size_t index = 0; index < entries_.size(); ++index) {
        const LightingEntry& entry = entries_[index];
        if (index > 0) {
            text += ",";
        }
        text += "\n    {\n      \"entryId\": ";
        text += jsonString(entry.entryId);
        text += ",\n      \"name\": ";
        text += jsonString(entry.name);
        text += ",\n      \"fileName\": ";
        text += jsonString(entry.fileName);
        text += ",\n      \"sha256\": ";
        text += jsonString(entry.fileSha256);
        text += ",\n      \"sizeBytes\": ";
        text += std::to_string(entry.fileSizeBytes);
        text += ",\n      \"frameRateX100\": ";
        text += std::to_string(entry.artrecFrameRateX100);
        text += ",\n      \"universes\": [";
        for (std::size_t universe = 0; universe < entry.universes.size(); ++universe) {
            if (universe > 0) {
                text += ", ";
            }
            text += std::to_string(entry.universes[universe]);
        }
        text += "],\n      \"totalFrames\": ";
        text += std::to_string(entry.totalFrames);
        text += ",\n      \"durationUs\": ";
        text += std::to_string(entry.durationUs);
        text += ",\n      \"stopPointUs\": ";
        text += std::to_string(entry.stopPointUs);
        text += ",\n      \"mediaMaterialId\": ";
        text += jsonString(entry.mediaMaterialId);
        text += ",\n      \"mediaMaterialHash\": ";
        text += jsonString(entry.mediaMaterialHash);
        text += ",\n      \"mediaFrameRateX100\": ";
        text += std::to_string(entry.mediaFrameRateX100);
        text += ",\n      \"mediaKind\": ";
        text += jsonString(isAudioKind(entry.mediaKind) ? "audio" : "video");
        text += ",\n      \"timecodeOffsetUs\": ";
        text += std::to_string(entry.timecodeOffsetUs);
        text += ",\n      \"mediaFileNameInArtRec\": ";
        text += jsonString(entry.mediaFileNameInArtRec);
        text += ",\n      \"legacyItemId\": ";
        text += jsonString(entry.legacyItemId);
        text += ",\n      \"createdAtMs\": ";
        text += std::to_string(entry.createdAtMs);
        text += ",\n      \"updatedAtMs\": ";
        text += std::to_string(entry.updatedAtMs);
        text += "\n    }";
    }
    text += "\n  ],\n  \"migration\": {\n    \"bindingsImportedAtMs\": ";
    text += std::to_string(bindingsImportedAtMs_);
    text += "\n  }\n}\n";

    const std::string target = joinPath(root_, "index.json");
    const std::string temporary = target + ".tmp";
    std::string error;
    if (!writeWholeFile(temporary, text, error)) {
        removeFile(temporary);
        if (detail != nullptr) {
            *detail = error;
        }
        return false;
    }
    if (!publishFile(temporary, target, error)) {
        removeFile(temporary);
        if (detail != nullptr) {
            *detail = error;
        }
        return false;
    }
    return true;
}

bool LightingAssetStore::migrateBindings(const std::string& bindingsPath, std::string* detail)
{
    if (bindingsImportedAtMs_ != 0) {
        return true;
    }

    std::string text;
    bool missing = false;
    std::string error;
    if (!readWholeFile(bindingsPath, text, missing, error)) {
        if (missing) {
            bindingsImportedAtMs_ = nowUnixMs();
            return saveIndex(detail);
        }
        if (detail != nullptr) {
            *detail = error;
        }
        return false;
    }

    json::Value root;
    if (!json::parse(text, root, error)) {
        if (detail != nullptr) {
            *detail = "invalid bindings JSON: " + error;
        }
        return false;
    }
    const json::Value* entries = root.get("entries");
    if (entries == nullptr || entries->type != json::Value::Type::Array) {
        if (detail != nullptr) {
            *detail = "bindings entries must be an array";
        }
        return false;
    }

    migrationReport_.clear();
    std::size_t imported = 0;
    std::size_t skipped = 0;
    for (const json::Value& item : entries->array) {
        if (item.type != json::Value::Type::Object) {
            continue;
        }
        const std::string* itemId = stringField(item, "itemId");
        const std::string* materialId = stringField(item, "materialId");
        const std::string* materialHash = stringField(item, "materialHash");
        const std::string* lightingId = stringField(item, "lightingId");
        if (itemId == nullptr || materialId == nullptr || lightingId == nullptr) {
            continue;
        }
        bool already = false;
        for (const LightingEntry& entry : entries_) {
            if (entry.legacyItemId == *itemId) {
                already = true;
                break;
            }
        }
        if (already) {
            continue;
        }

        std::string fileName = *lightingId;
        if (fileName.size() < 7 ||
            fileName.compare(fileName.size() - 7, 7, ".artrec") != 0) {
            fileName += ".artrec";
        }
        std::string filePath = joinPath(filesDirectory(), fileName);
        if (!pathExists(filePath)) {
            filePath = joinPath(root_, fileName);
            if (!pathExists(filePath)) {
                migrationReport_ += "missing lighting file: " + fileName + "\n";
                ++skipped;
                continue;
            }
        }

        std::uint16_t mediaFrameRate = 0;
        std::uint64_t number = 0;
        if (unsignedField(item, "mediaFrameRateX100", number) && number <= 0xFFFFu) {
            mediaFrameRate = static_cast<std::uint16_t>(number);
        }
        LightingMediaKind kind = LightingMediaKind::Video;
        if (const std::string* kindText = stringField(item, "mediaKind")) {
            parseMediaKind(*kindText, kind);
        }
        std::int64_t offset = 0;
        if (unsignedField(item, "timecodeOffsetUs", number)) {
            offset = static_cast<std::int64_t>(number);
        }

        LightingEntryResult result = associateFile(fileName,
                                                   fileStem(fileName),
                                                   *materialId,
                                                   materialHash != nullptr ? *materialHash : std::string(),
                                                   mediaFrameRate,
                                                   kind,
                                                   offset,
                                                   *itemId);
        if (result.ok) {
            ++imported;
        } else {
            migrationReport_ += "skip " + *itemId + ": " + result.detail + "\n";
            ++skipped;
        }
    }

    bindingsImportedAtMs_ = nowUnixMs();
    if (!saveIndex(detail)) {
        return false;
    }

    const std::string archived = bindingsPath + ".migrated." + std::to_string(bindingsImportedAtMs_);
    std::rename(bindingsPath.c_str(), archived.c_str());

    if (detail != nullptr) {
        *detail = "imported " + std::to_string(imported) + ", skipped " +
            std::to_string(skipped);
    }
    return true;
}

} // namespace syncplayer::lighting
