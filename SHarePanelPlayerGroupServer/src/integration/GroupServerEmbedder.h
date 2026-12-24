#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

#include "SharePanel/SDK/SharePanelServerSdk.h"

namespace spgs::integration {

// Options for embedding the SharePanel group server in the player group server.
// Registration mirrors the gateway management platform: the process uplinks as
// a management-role client and the upper server promotes it through
// group_servers when (groupId, account, guid) matches the binding.
struct GroupServerEmbedOptions {
    std::uint32_t groupId = 0;
    std::uint16_t clientPort = 19100;
    std::size_t maxClientCount = 35;
    std::string dispatchToken;
    std::string databasePath;
    std::string databaseDriver = "sqlite";
    sc::PostgresStoreOptions postgres;

    bool uplinkEnabled = false;
    std::string centerHost;
    std::uint16_t centerPort = 0;
    std::string centerAccount;
    std::string centerGuid;
    std::string centerName;
    std::string centerPassword;
    std::string centerClientHost = "127.0.0.1";
    bool managementPromotion = true;
};

sc::sdk::Result startEmbeddedGroupServer(
    const GroupServerEmbedOptions& options,
    sc::sdk::IntermediateServerHandle* out);

} // namespace spgs::integration
