#include "SharePanel/Core/DataTransform.h"

#include <utility>

namespace sc {
namespace {

TransformBytesResult passthrough(const Bytes& input) {
    TransformBytesResult result;
    result.status = TransformStatus::Ok;
    result.value = input;
    return result;
}

TransformBytesResult fail(TransformStatus status) {
    TransformBytesResult result;
    result.status = status;
    return result;
}

} // namespace

TransformBytesResult PassthroughTransform::encode(const Bytes& input) const {
    return passthrough(input);
}

TransformBytesResult PassthroughTransform::decode(const Bytes& input) const {
    return passthrough(input);
}

RleTransform::RleTransform(std::size_t maxInputBytes)
    : maxInputBytes_(maxInputBytes) {}

TransformBytesResult RleTransform::encode(const Bytes& input) const {
    if (input.size() > maxInputBytes_) return fail(TransformStatus::InvalidArgument);
    Bytes out;
    out.reserve(input.size() * 2);
    std::size_t i = 0;
    while (i < input.size()) {
        const std::uint8_t value = input[i];
        std::size_t run = 1;
        while (i + run < input.size() && input[i + run] == value && run < 255u) ++run;
        out.push_back(value);
        out.push_back(static_cast<std::uint8_t>(run));
        i += run;
    }
    TransformBytesResult result;
    result.status = TransformStatus::Ok;
    result.value = std::move(out);
    return result;
}

TransformBytesResult RleTransform::decode(const Bytes& input) const {
    if (input.size() > maxInputBytes_) return fail(TransformStatus::InvalidArgument);
    if (input.size() % 2 != 0) return fail(TransformStatus::InvalidData);
    Bytes out;
    for (std::size_t i = 0; i < input.size(); i += 2) {
        const std::uint8_t value = input[i];
        const std::uint8_t count = input[i + 1];
        if (count == 0) return fail(TransformStatus::InvalidData);
        if (out.size() + count > maxInputBytes_) {
            return fail(TransformStatus::InvalidArgument);
        }
        out.insert(out.end(), count, value);
    }
    TransformBytesResult result;
    result.status = TransformStatus::Ok;
    result.value = std::move(out);
    return result;
}

void DataTransformChain::add(std::shared_ptr<const IDataTransform> transform) {
    if (transform) transforms_.push_back(std::move(transform));
}

void DataTransformChain::clear() { transforms_.clear(); }

TransformBytesResult DataTransformChain::encode(const Bytes& input) const {
    Bytes current = input;
    for (const auto& transform : transforms_) {
        auto step = transform->encode(current);
        if (!step.ok()) return fail(step.status);
        current = std::move(step.value);
    }
    TransformBytesResult result;
    result.status = TransformStatus::Ok;
    result.value = std::move(current);
    return result;
}

TransformBytesResult DataTransformChain::decode(const Bytes& input) const {
    Bytes current = input;
    for (auto it = transforms_.rbegin(); it != transforms_.rend(); ++it) {
        auto step = (*it)->decode(current);
        if (!step.ok()) return fail(step.status);
        current = std::move(step.value);
    }
    TransformBytesResult result;
    result.status = TransformStatus::Ok;
    result.value = std::move(current);
    return result;
}

TransformType DataTransformChain::type() const {
    for (const auto& transform : transforms_) {
        const TransformType t = transform->type();
        if (t != TransformType::None) return t;
    }
    return TransformType::None;
}

TransformBytesResult NullCipher::encrypt(const Bytes& input) const {
    return passthrough(input);
}

TransformBytesResult NullCipher::decrypt(const Bytes& input) const {
    return passthrough(input);
}

} // namespace sc
