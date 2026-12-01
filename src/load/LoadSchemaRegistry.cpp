#include "SharePanel/Load/LoadSchemaRegistry.h"

#include <algorithm>
#include <set>

namespace sc::load {
namespace {

std::uint64_t readUnsigned(const sc::Bytes& value) {
    std::uint64_t result = 0;
    for (std::size_t i = 0; i < value.size() && i < 8; ++i) {
        result |= static_cast<std::uint64_t>(value[i]) << (i * 8);
    }
    return result;
}

} // namespace

CodecStatus LoadSchemaRegistry::registerSchema(const LoadSchema& schema) {
    if (schema.schemaId == 0 || schema.fields.empty()) {
        return CodecStatus::InvalidArgument;
    }
    if (schemas_.find(schema.schemaId) != schemas_.end()) {
        return CodecStatus::InvalidArgument;
    }

    std::set<std::uint16_t> ids;
    for (const auto& field : schema.fields) {
        if (field.id == 0 || !ids.insert(field.id).second) {
            return CodecStatus::InvalidArgument;
        }
    }

    schemas_.emplace(schema.schemaId, schema);
    return CodecStatus::Ok;
}

bool LoadSchemaRegistry::hasSchema(std::uint32_t schemaId) const {
    return schemas_.find(schemaId) != schemas_.end();
}

CodecStatus LoadSchemaRegistry::validate(std::uint32_t schemaId,
                                         const LoadBlock& block) const {
    const auto it = schemas_.find(schemaId);
    if (it == schemas_.end()) {
        return CodecStatus::SchemaMismatch;
    }

    const LoadSchema& schema = it->second;
    std::set<std::uint16_t> seen;

    for (const auto& field : block.fields) {
        auto definition = std::find_if(schema.fields.begin(), schema.fields.end(),
                                       [&](const FieldDefinition& item) {
                                           return item.id == field.id;
                                       });
        if (definition == schema.fields.end()) {
            return CodecStatus::UnknownField;
        }
        if (definition->type != field.type) {
            return CodecStatus::SchemaMismatch;
        }
        if (definition->maxBytes != 0 && field.value.size() > definition->maxBytes) {
            return CodecStatus::FieldTooLarge;
        }

        const bool hasRange = definition->maxValue >= definition->minValue;
        if (hasRange) {
            switch (field.type) {
            case LoadFieldType::U8:
            case LoadFieldType::U16:
            case LoadFieldType::U32:
            case LoadFieldType::U64:
            case LoadFieldType::TimestampUs: {
                const std::uint64_t value = readUnsigned(field.value);
                if (value < definition->minValue || value > definition->maxValue) {
                    return CodecStatus::ValueOutOfRange;
                }
                break;
            }
            default:
                break;
            }
        }

        seen.insert(field.id);
    }

    for (const auto& definition : schema.fields) {
        if (definition.critical && seen.find(definition.id) == seen.end()) {
            return CodecStatus::SchemaMismatch;
        }
    }

    return CodecStatus::Ok;
}

} // namespace sc::load
