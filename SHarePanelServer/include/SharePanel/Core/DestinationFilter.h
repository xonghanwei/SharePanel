#pragma once

#include "SharePanel/Core/Interfaces.h"

namespace sc {

class DestinationFilter final : public IDestinationFilter {
public:
    bool accepts(const MessageDestination& destination,
                 const ReceiverContext& receiver) const override;
};

} // namespace sc
