#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "SharePanel/Core/Types.h"

namespace sc {

enum class TransformType { None, Rle };

inline const char* transformTypeName(TransformType type) {
    switch (type) {
    case TransformType::None: return "None";
    case TransformType::Rle: return "Rle";
    }
    return "Unknown";
}

enum class TransformStatus { Ok, InvalidArgument, InvalidData, InternalError };

inline const char* transformStatusName(TransformStatus status) {
    switch (status) {
    case TransformStatus::Ok: return "Ok";
    case TransformStatus::InvalidArgument: return "InvalidArgument";
    case TransformStatus::InvalidData: return "InvalidData";
    case TransformStatus::InternalError: return "InternalError";
    }
    return "Unknown";
}

template <typename T>
struct TransformResult {
    TransformStatus status = TransformStatus::InternalError;
    T value{};
    bool ok() const { return status == TransformStatus::Ok; }
};

using TransformBytesResult = TransformResult<Bytes>;

class IDataTransform {
public:
    virtual ~IDataTransform() = default;
    virtual TransformBytesResult encode(const Bytes& input) const = 0;
    virtual TransformBytesResult decode(const Bytes& input) const = 0;
    virtual TransformType type() const = 0;
};

class PassthroughTransform final : public IDataTransform {
public:
    TransformBytesResult encode(const Bytes& input) const override;
    TransformBytesResult decode(const Bytes& input) const override;
    TransformType type() const override { return TransformType::None; }
};

class RleTransform final : public IDataTransform {
public:
    explicit RleTransform(std::size_t maxInputBytes = 64u * 1024u);
    TransformBytesResult encode(const Bytes& input) const override;
    TransformBytesResult decode(const Bytes& input) const override;
    TransformType type() const override { return TransformType::Rle; }
    std::size_t maxInputBytes() const { return maxInputBytes_; }

private:
    std::size_t maxInputBytes_;
};

class DataTransformChain final : public IDataTransform {
public:
    void add(std::shared_ptr<const IDataTransform> transform);
    void clear();
    std::size_t size() const { return transforms_.size(); }
    TransformBytesResult encode(const Bytes& input) const override;
    TransformBytesResult decode(const Bytes& input) const override;
    TransformType type() const override;

private:
    std::vector<std::shared_ptr<const IDataTransform>> transforms_;
};

class IDataCipher {
public:
    virtual ~IDataCipher() = default;
    virtual TransformBytesResult encrypt(const Bytes& input) const = 0;
    virtual TransformBytesResult decrypt(const Bytes& input) const = 0;
};

class NullCipher final : public IDataCipher {
public:
    TransformBytesResult encrypt(const Bytes& input) const override;
    TransformBytesResult decrypt(const Bytes& input) const override;
};

} // namespace sc
