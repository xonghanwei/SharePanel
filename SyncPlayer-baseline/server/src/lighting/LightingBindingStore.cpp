#include "syncplayer/lighting/LightingBindingStore.h"

#include <cctype>
#include <cmath>
#include <string>
#include <utility>

#include "FileUtil.h"
#include "JsonUtil.h"
#include "syncplayer/lighting/LightingAssetStore.h"
#include "syncplayer/protocol/WireTypes.h"

namespace syncplayer::lighting {
namespace {

constexpr std::size_t kMaxItemIdBytes = 128;
constexpr const char* kFormatName = "SP-LIGHTING-MAP";
constexpr int kFormatVersion = 3;
constexpr const char* kMediaKindVideo = "video";
constexpr const char* kMediaKindAudio = "audio";

bool isSha256Hex(const std::string& value)
{
    if (value.size() != 64) {
        return false;
    }
    for (const char character : value) {
        if (std::isxdigit(static_cast<unsigned char>(character)) == 0) {
            return false;
        }
    }
    return true;
}

bool isSafeText(const std::string& value, std::size_t maxBytes)
{
    if (value.empty() || value.size() > maxBytes) {
        return false;
    }
    for (const char character : value) {
        const auto byte = static_cast<unsigned char>(character);
        if (byte < 0x20u || byte == 0x7Fu) {
            return false;
        }
    }
    return true;
}

bool validateBinding(const LightingBinding& binding, std::string& detail)
{
    if (!isSafeText(binding.itemId, kMaxItemIdBytes)) {
        detail = "itemId must be 1..128 bytes without control characters";
        return false;
    }
    if (!isSafeText(binding.materialId, protocol::kMaxMaterialIdBytes)) {
        detail = "materialId must be 1..256 bytes without control characters";
        return false;
    }
    if (!binding.materialHash.empty() && !isSha256Hex(binding.materialHash)) {
        detail = "materialHash must be empty or 64 hex characters";
        return false;
    }
    if (!isSafeText(binding.lightingId, protocol::kMaxLightingIdBytes)) {
        detail = "lightingId must be 1..128 bytes without control characters";
        return false;
    }
    if (!isSha256Hex(binding.lightingHash)) {
        detail = "lightingHash must be 64 hex characters";
        return false;
    }
    return true;
}

const std::string* stringField(const json::Value& object, const char* key)
{
    const json::Value* value = object.get(key);
    if (value == nullptr || value->type != json::Value::Type::String) {
        return nullptr;
    }
    return &value->text;
}

} // namespace

bool operator==(const LightingBinding& lhs, const LightingBinding& rhs)
{
    return lhs.itemId == rhs.itemId && lhs.materialId == rhs.materialId &&
        lhs.materialHash == rhs.materialHash && lhs.lightingId == rhs.lightingId &&
        lhs.lightingHash == rhs.lightingHash &&
        lhs.timecodeOffsetUs == rhs.timecodeOffsetUs &&
        lhs.mediaKind == rhs.mediaKind &&
        lhs.mediaFrameRateX100 == rhs.mediaFrameRateX100;
}

LightingBindingStore::LightingBindingStore(std::string filePath)
    : filePath_(std::move(filePath))
{
}

bool LightingBindingStore::load(std::string* detail,
                                std::vector<std::string>* rejected)
{
    if (filePath_.empty()) {
        entries_.clear();
        return true;
    }

    std::string text;
    bool missing = false;
    std::string error;
    if (!readWholeFile(filePath_, text, missing, error)) {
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
            *detail = "invalid binding JSON: " + error;
        }
        return false;
    }
    if (root.type != json::Value::Type::Object) {
        if (detail != nullptr) {
            *detail = "binding root must be an object";
        }
        return false;
    }
    const std::string* format = stringField(root, "format");
    if (format == nullptr || *format != kFormatName) {
        if (detail != nullptr) {
            *detail = "unsupported binding format";
        }
        return false;
    }
    const json::Value* version = root.get("version");
    if (version == nullptr || version->type != json::Value::Type::Number ||
        version->number != static_cast<double>(kFormatVersion)) {
        if (detail != nullptr) {
            *detail = "unsupported binding version";
        }
        return false;
    }
    const json::Value* entries = root.get("entries");
    if (entries == nullptr || entries->type != json::Value::Type::Array) {
        if (detail != nullptr) {
            *detail = "binding entries must be an array";
        }
        return false;
    }

    std::vector<LightingBinding> parsed;
    parsed.reserve(entries->array.size());
    for (const json::Value& item : entries->array) {
        if (item.type != json::Value::Type::Object) {
            if (detail != nullptr) {
                *detail = "binding entry must be an object";
            }
            return false;
        }
        LightingBinding binding;
        if (const std::string* value = stringField(item, "itemId")) {
            binding.itemId = *value;
        }
        if (const std::string* value = stringField(item, "materialId")) {
            binding.materialId = *value;
        }
        if (const std::string* value = stringField(item, "materialHash")) {
            binding.materialHash = *value;
        }
        if (const std::string* value = stringField(item, "lightingId")) {
            binding.lightingId = *value;
        }
        if (const std::string* value = stringField(item, "lightingHash")) {
            binding.lightingHash = *value;
        }
        if (const json::Value* offset = item.get("timecodeOffsetUs")) {
            if (offset->type != json::Value::Type::Number || offset->number < 0.0 ||
                std::floor(offset->number) != offset->number) {
                if (detail != nullptr) {
                    *detail = "timecodeOffsetUs must be a non-negative integer";
                }
                return false;
            }
            binding.timecodeOffsetUs = static_cast<std::uint64_t>(offset->number);
        }
        if (const std::string* kind = stringField(item, "mediaKind")) {
            if (*kind == kMediaKindAudio) {
                binding.mediaKind = MediaKind::Audio;
            } else if (*kind == kMediaKindVideo) {
                binding.mediaKind = MediaKind::Video;
            } else {
                if (detail != nullptr) {
                    *detail = "mediaKind must be video or audio";
                }
                return false;
            }
        }
        if (const json::Value* rate = item.get("mediaFrameRateX100")) {
            if (rate->type != json::Value::Type::Number || rate->number < 0.0 ||
                rate->number > 65535.0 || std::floor(rate->number) != rate->number) {
                if (detail != nullptr) {
                    *detail = "mediaFrameRateX100 must be an integer 0..65535";
                }
                return false;
            }
            binding.mediaFrameRateX100 = static_cast<std::uint16_t>(rate->number);
        }
        std::string validation;
        if (!validateBinding(binding, validation)) {
            if (detail != nullptr) {
                *detail = validation;
            }
            return false;
        }
        if (!validateFrameRate(binding, validation)) {
            if (rejected == nullptr) {
                // 旧行为：没有收集器时保持加载失败。
                if (detail != nullptr) {
                    *detail = validation;
                }
                return false;
            }
            // 保留绑定，Prepare 时硬拒绝；这样客户端不会因为配置被丢弃而按名字绕过。
            rejected->push_back(binding.itemId + ": " + validation);
        }
        for (const LightingBinding& existing : parsed) {
            if (existing.itemId == binding.itemId) {
                if (detail != nullptr) {
                    *detail = "duplicate binding itemId: " + binding.itemId;
                }
                return false;
            }
        }
        parsed.push_back(std::move(binding));
    }

    entries_.swap(parsed);
    return true;
}

bool LightingBindingStore::save(std::string* detail) const
{
    if (filePath_.empty()) {
        return true;
    }
    ensureDirectories(parentDirectory(filePath_));

    std::string text;
    text.reserve(entries_.size() * 256 + 128);
    text += "{\n  \"format\": \"";
    text += kFormatName;
    text += "\",\n  \"version\": ";
    text += std::to_string(kFormatVersion);
    text += ",\n  \"entries\": [";
    for (std::size_t index = 0; index < entries_.size(); ++index) {
        const LightingBinding& binding = entries_[index];
        text += index == 0 ? "\n" : ",\n";
        text += "    {\n      \"itemId\": \"";
        text += json::escape(binding.itemId);
        text += "\",\n      \"materialId\": \"";
        text += json::escape(binding.materialId);
        text += "\",\n      \"materialHash\": \"";
        text += json::escape(binding.materialHash);
        text += "\",\n      \"lightingId\": \"";
        text += json::escape(binding.lightingId);
        text += "\",\n      \"lightingHash\": \"";
        text += json::escape(binding.lightingHash);
        text += "\",\n      \"timecodeOffsetUs\": ";
        text += std::to_string(binding.timecodeOffsetUs);
        text += ",\n      \"mediaKind\": \"";
        text += binding.mediaKind == MediaKind::Audio ? kMediaKindAudio : kMediaKindVideo;
        text += "\",\n      \"mediaFrameRateX100\": ";
        text += std::to_string(binding.mediaFrameRateX100);
        text += "\n    }";
    }
    text += entries_.empty() ? "]\n}\n" : "\n  ]\n}\n";

    const std::string temporaryPath = filePath_ + ".tmp";
    std::string error;
    if (!writeWholeFile(temporaryPath, text, error)) {
        removeFile(temporaryPath);
        if (detail != nullptr) {
            *detail = error;
        }
        return false;
    }
    if (!publishFile(temporaryPath, filePath_, error)) {
        if (detail != nullptr) {
            *detail = error;
        }
        return false;
    }
    return true;
}

bool LightingBindingStore::validateFrameRate(const LightingBinding& binding,
                                             std::string& detail) const
{
    // 纯音频素材不校验帧率：灯光位置按音频播放位置（微秒）推进，
    // 实际帧粒度由灯光文件自身帧率决定。
    if (binding.mediaKind == MediaKind::Audio) {
        return true;
    }
    if (binding.mediaFrameRateX100 == 0) {
        detail = "video binding requires mediaFrameRateX100 (>0)";
        return false;
    }
    if (assets_ != nullptr) {
        const LightingEntry* entry = assets_->findByEntryId(binding.lightingId);
        if (entry != nullptr && entry->artrecFrameRateX100 != 0 &&
            entry->artrecFrameRateX100 != binding.mediaFrameRateX100) {
            detail = "frame rate mismatch: video=" +
                std::to_string(binding.mediaFrameRateX100) +
                " lighting=" + std::to_string(entry->artrecFrameRateX100);
            return false;
        }
    } else if (frameRates_) {
        std::uint16_t lightingRate = 0;
        if (frameRates_(binding.lightingId, lightingRate) && lightingRate != 0 &&
            lightingRate != binding.mediaFrameRateX100) {
            detail = "frame rate mismatch: video=" +
                std::to_string(binding.mediaFrameRateX100) +
                " lighting=" + std::to_string(lightingRate);
            return false;
        }
    }
    return true;
}

bool LightingBindingStore::checkMaterial(const std::string& materialId,
                                         const std::string& materialHash,
                                         std::string* detail) const
{
    for (const LightingBinding& binding : entries_) {
        if (binding.materialId != materialId) {
            continue;
        }
        // 同一素材的任一绑定（含非 cue-0）不一致都拒绝：客户端只按素材名选灯，
        // 留任何一条坏绑定都可能被名字路径绕过。
        (void)materialHash;
        std::string validation;
        if (!validateFrameRate(binding, validation)) {
            if (detail != nullptr) {
                *detail = "lighting binding rejected: " + validation;
            }
            return false;
        }
    }
    return true;
}

bool LightingBindingStore::upsert(LightingBinding binding, std::string* detail)
{
    std::string validation;
    if (!validateBinding(binding, validation) ||
        !validateFrameRate(binding, validation)) {
        if (detail != nullptr) {
            *detail = validation;
        }
        return false;
    }
    for (LightingBinding& existing : entries_) {
        if (existing.itemId == binding.itemId) {
            existing = std::move(binding);
            return save(detail);
        }
    }
    entries_.push_back(std::move(binding));
    return save(detail);
}

bool LightingBindingStore::removeItem(const std::string& itemId, std::string* detail)
{
    for (auto iterator = entries_.begin(); iterator != entries_.end(); ++iterator) {
        if (iterator->itemId == itemId) {
            entries_.erase(iterator);
            return save(detail);
        }
    }
    return true;
}

const LightingBinding* LightingBindingStore::find(const std::string& itemId) const
{
    for (const LightingBinding& binding : entries_) {
        if (binding.itemId == itemId) {
            return &binding;
        }
    }
    return nullptr;
}

const LightingBinding* LightingBindingStore::findForPrepare(
    const std::string& materialId,
    const std::string& materialHash) const
{
    if (materialId.empty()) {
        return nullptr;
    }
    const LightingBinding* match = nullptr;
    for (const LightingBinding& binding : entries_) {
        if (binding.materialId != materialId) {
            continue;
        }
        if (!materialHash.empty() && !binding.materialHash.empty() &&
            binding.materialHash != materialHash) {
            continue;
        }
        // P0 只支持灯光第 0 帧对齐素材起点；非零偏移的条目暂不解析。
        if (binding.timecodeOffsetUs != 0) {
            continue;
        }
        if (match == nullptr) {
            match = &binding;
            continue;
        }
        if (match->lightingId != binding.lightingId ||
            match->lightingHash != binding.lightingHash) {
            // 同一素材在不同 cue 绑定了不同灯光：Prepare 无法区分，保守跳过。
            return nullptr;
        }
    }
    return match;
}

} // namespace syncplayer::lighting
