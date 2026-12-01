#pragma once

#include <map>

#include "SharePanel/Load/LoadCodec.h"

namespace sc::load {

class LoadSchemaRegistry final : public ILoadSchemaRegistry {
public:
    CodecStatus registerSchema(const LoadSchema& schema) override;
    bool hasSchema(std::uint32_t schemaId) const override;
    CodecStatus validate(std::uint32_t schemaId,
                         const LoadBlock& block) const override;

private:
    std::map<std::uint32_t, LoadSchema> schemas_;
};

} // namespace sc::load
