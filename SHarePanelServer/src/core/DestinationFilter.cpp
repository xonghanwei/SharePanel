#include "SharePanel/Core/DestinationFilter.h"

#include <algorithm>

namespace sc {

bool DestinationFilter::accepts(const MessageDestination& destination,
                                const ReceiverContext& receiver) const {
    if (destination.destinationId == kAllReceivers) {
        return true;
    }
    return std::find(receiver.scopeIds.begin(),
                     receiver.scopeIds.end(),
                     destination.destinationId) != receiver.scopeIds.end();
}

} // namespace sc
