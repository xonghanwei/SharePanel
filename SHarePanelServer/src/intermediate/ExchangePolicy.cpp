#include "SharePanel/Intermediate/ExchangePolicy.h"

#include <algorithm>
#include <limits>

namespace sc::intermediate {
namespace {

bool parseRoleId(const std::string& text, std::uint32_t* roleId) {
    if (text.empty()) {
        return false;
    }
    std::uint64_t value = 0;
    for (const char c : text) {
        if (c < '0' || c > '9') {
            return false;
        }
        value = value * 10u + static_cast<std::uint64_t>(c - '0');
        if (value > std::numeric_limits<std::uint32_t>::max()) {
            return false;
        }
    }
    if (value == 0) {
        return false;
    }
    if (roleId) {
        *roleId = static_cast<std::uint32_t>(value);
    }
    return true;
}

bool hasPrefix(const std::string& value, const char* prefix) {
    const std::string marker(prefix);
    return value.size() > marker.size() &&
           value.compare(0, marker.size(), marker) == 0;
}

} // namespace

bool isKnownExchangeSelector(const std::string& selector) {
    std::uint32_t roleId = 0;
    return selector == kExchangeSelectorPrimary ||
           selector == kExchangeSelectorSecondary ||
           selector == kExchangeSelectorAllOnline ||
           parseExchangeRoleIdSelector(selector, &roleId) ||
           parseExchangeRoleNameSelector(selector, nullptr);
}

bool parseExchangeRoleIdSelector(const std::string& selector,
                                 std::uint32_t* roleId) {
    if (!hasPrefix(selector, kExchangeSelectorRoleIdPrefix)) {
        return false;
    }
    return parseRoleId(
        selector.substr(std::string(kExchangeSelectorRoleIdPrefix).size()),
        roleId);
}

bool parseExchangeRoleNameSelector(const std::string& selector,
                                   std::string* roleName) {
    if (!hasPrefix(selector, kExchangeSelectorRoleNamePrefix)) {
        return false;
    }
    const std::string name =
        selector.substr(std::string(kExchangeSelectorRoleNamePrefix).size());
    if (name.empty()) {
        return false;
    }
    if (roleName) {
        *roleName = name;
    }
    return true;
}

void ExchangePolicyCache::upsert(const ExchangeChannel& channel) {
    if (channel.exchangeId.empty()) {
        return;
    }
    for (auto& existing : channels_) {
        if (existing.exchangeId == channel.exchangeId) {
            existing = channel;
            return;
        }
    }
    channels_.push_back(channel);
}

bool ExchangePolicyCache::remove(const std::string& exchangeId) {
    const auto it = std::find_if(
        channels_.begin(), channels_.end(),
        [&exchangeId](const ExchangeChannel& channel) {
            return channel.exchangeId == exchangeId;
        });
    if (it == channels_.end()) {
        return false;
    }
    channels_.erase(it);
    return true;
}

void ExchangePolicyCache::clear() {
    channels_.clear();
}

bool ExchangePolicyCache::find(const std::string& exchangeId,
                               ExchangeChannel* out) const {
    if (exchangeId.empty()) {
        return false;
    }
    for (const auto& channel : channels_) {
        if (channel.exchangeId == exchangeId) {
            if (out) {
                *out = channel;
            }
            return true;
        }
    }
    return false;
}

std::vector<ExchangeChannel> ExchangePolicyCache::channels() const {
    return channels_;
}

std::size_t ExchangePolicyCache::size() const {
    return channels_.size();
}

} // namespace sc::intermediate
