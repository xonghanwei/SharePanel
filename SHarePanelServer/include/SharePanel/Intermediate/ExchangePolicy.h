#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace sc::intermediate {

// Target selectors understood by the central exchange hub.
//
// Members never submit target group ids or member guids: they only pick one
// of these whitelisted selectors and the center resolves the concrete
// targets.
inline constexpr const char* kExchangeSelectorPrimary = "primary";
inline constexpr const char* kExchangeSelectorSecondary = "secondary";
inline constexpr const char* kExchangeSelectorAllOnline = "all_online";
inline constexpr const char* kExchangeSelectorRoleIdPrefix = "role_id:";
inline constexpr const char* kExchangeSelectorRoleNamePrefix = "role_name:";

// True when the selector is one of the whitelisted values.
bool isKnownExchangeSelector(const std::string& selector);

// Parses the role based selectors. Both helpers return false when the prefix
// is absent or the value is empty.
bool parseExchangeRoleIdSelector(const std::string& selector,
                                 std::uint32_t* roleId);
bool parseExchangeRoleNameSelector(const std::string& selector,
                                   std::string* roleName);

// One uplink channel as cached by the intermediate server.
struct ExchangeChannel {
    std::string exchangeId;
    bool enabled = true;
    // Payload types accepted by the channel. An empty list accepts every
    // payload type.
    std::vector<std::string> allowedTypes;
    std::size_t maxPayloadBytes = 262144;
    std::string defaultSelector = kExchangeSelectorPrimary;
    std::uint32_t rateLimitPerMin = 60;
};

// Local cache of the uplink channels.
//
// The authoritative configuration lives in the center (a super administrator
// maintains it in the admin UI). The intermediate server keeps a local copy
// so that it
// can reject obviously invalid requests before they reach the center and so
// that the intermediate server keeps validating while the center is
// unreachable.
class ExchangePolicyCache final {
public:
    // Adds or replaces a channel.
    void upsert(const ExchangeChannel& channel);

    // Removes a channel. Returns false when it was unknown.
    bool remove(const std::string& exchangeId);

    void clear();

    // Looks a channel up. Returns false when the channel is unknown.
    bool find(const std::string& exchangeId, ExchangeChannel* out) const;

    std::vector<ExchangeChannel> channels() const;
    std::size_t size() const;

private:
    std::vector<ExchangeChannel> channels_;
};

} // namespace sc::intermediate
