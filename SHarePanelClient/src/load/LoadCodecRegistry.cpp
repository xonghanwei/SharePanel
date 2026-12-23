#include "SharePanel/Load/LoadCodecRegistry.h"

#include <mutex>
#include <utility>

namespace sc::load {

CodecStatus LoadCodecRegistry::registerCodec(std::uint16_t protocolId, const std::string& name,
                                             std::shared_ptr<ILoadDataCodec> codec) {
    if (name.empty() || !codec) {
        return CodecStatus::InvalidArgument;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (byId_.find(protocolId) != byId_.end()) {
        return CodecStatus::InvalidArgument;
    }

    byId_.emplace(protocolId, Entry{name, std::move(codec)});
    return CodecStatus::Ok;
}

std::shared_ptr<ILoadDataCodec> LoadCodecRegistry::findCodec(std::uint16_t protocolId) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = byId_.find(protocolId);
    if (it == byId_.end()) {
        return nullptr;
    }
    return it->second.codec;
}

std::shared_ptr<ILoadDataCodec> LoadCodecRegistry::findCodec(const std::string& name) const {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& item : byId_) {
        if (item.second.name == name) {
            return item.second.codec;
        }
    }
    return nullptr;
}

bool LoadCodecRegistry::hasCodec(std::uint16_t protocolId) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return byId_.find(protocolId) != byId_.end();
}

std::vector<LoadCodecInfo> LoadCodecRegistry::listCodecs() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<LoadCodecInfo> result;
    result.reserve(byId_.size());
    for (const auto& item : byId_) {
        result.push_back(LoadCodecInfo{item.first, item.second.name});
    }
    return result;
}

} // namespace sc::load
