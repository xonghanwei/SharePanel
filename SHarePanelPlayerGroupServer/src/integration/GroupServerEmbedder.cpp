#include "integration/GroupServerEmbedder.h"

namespace spgs::integration {

sc::sdk::Result startEmbeddedGroupServer(
    const GroupServerEmbedOptions& options,
    sc::sdk::IntermediateServerHandle* out)
{
    sc::sdk::IntermediateServerOptions sdkOptions;
    sdkOptions.groupId = options.groupId;
    sdkOptions.clientPort = options.clientPort;
    sdkOptions.maxClientCount = options.maxClientCount;
    sdkOptions.dispatchToken = options.dispatchToken;

    sdkOptions.groupServer.enabled = true;
    sdkOptions.groupServer.databasePath = options.databasePath;
    sdkOptions.groupServer.databaseDriver = options.databaseDriver;
    sdkOptions.groupServer.postgres = options.postgres;

    sdkOptions.uplinkEnabled = options.uplinkEnabled;
    sdkOptions.centerHost = options.centerHost;
    sdkOptions.centerPort = options.centerPort;
    sdkOptions.centerAccount = options.centerAccount;
    sdkOptions.centerGuid = options.centerGuid;
    sdkOptions.centerName = options.centerName;
    sdkOptions.centerPassword = options.centerPassword;
    sdkOptions.centerClientHost = options.centerClientHost;
    // Empty role omits `role=group_server` so the upper server applies the
    // management-role + group_servers binding promotion rule.
    sdkOptions.centerAuthRole =
        options.managementPromotion ? std::string{} : std::string{"group_server"};

    return sc::sdk::SharePanelServerSdk::startIntermediateServer(sdkOptions, out);
}

} // namespace spgs::integration
