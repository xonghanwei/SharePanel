#pragma once

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "SharePanel/Load/LoadCodec.h"

namespace sc::load {

struct LoadCodecInfo {
    std::uint16_t protocolId = 0;
    std::string name;
};

class ILoadCodecRegistry {
public:
    virtual ~ILoadCodecRegistry() = default;

    virtual CodecStatus registerCodec(std::uint16_t protocolId, const std::string& name,
                                      std::shared_ptr<ILoadDataCodec> codec) = 0;
    virtual std::shared_ptr<ILoadDataCodec> findCodec(std::uint16_t protocolId) const = 0;
    virtual std::shared_ptr<ILoadDataCodec> findCodec(const std::string& name) const = 0;
    virtual bool hasCodec(std::uint16_t protocolId) const = 0;
    virtual std::vector<LoadCodecInfo> listCodecs() const = 0;
};

class LoadCodecRegistry final : public ILoadCodecRegistry {
public:
    CodecStatus registerCodec(std::uint16_t protocolId, const std::string& name,
                             std::shared_ptr<ILoadDataCodec> codec) override;
    std::shared_ptr<ILoadDataCodec> findCodec(std::uint16_t protocolId) const override;
    std::shared_ptr<ILoadDataCodec> findCodec(const std::string& name) const override;
    bool hasCodec(std::uint16_t protocolId) const override;
    std::vector<LoadCodecInfo> listCodecs() const override;

private:
    struct Entry {
        std::string name;
        std::shared_ptr<ILoadDataCodec> codec;
    };

    mutable std::mutex mutex_;
    std::map<std::uint16_t, Entry> byId_;
};

} // namespace sc::load
