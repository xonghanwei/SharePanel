#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>

#include "SharePanel/File/FileTransferProtocol.h"
#include "SharePanel/File/FileTransferService.h"
#include "SharePanel/SDK/SharePanelClientSdk.h"

namespace sc {
namespace filetransfer {

inline constexpr char kMqttFileBroadcastControl[] = "control";
inline constexpr char kMqttFileBroadcastData[] = "data";

using MqttFilePublishHandler = std::function<sdk::Result(
    const std::string& topic, const Bytes& frame)>;
using MqttFileBroadcastGroupState = std::function<sdk::GroupAuthState()>;
using MqttFileBroadcastMembershipChecker = std::function<bool(
    std::uint32_t groupId, const std::string& senderGuid, std::string* error)>;

struct MqttFileBroadcastOptions {
    std::string selfGuid;
    std::uint32_t groupId = 0;
    std::string topicPrefix = "sharepanel/mqtt";
    std::filesystem::path incomingDirectory = "sharepanel_incoming";
    std::uint32_t chunkSize = static_cast<std::uint32_t>(kDefaultChunkBytes);
    bool overwrite = true;
    MqttFileBroadcastGroupState groupState;
    MqttFileBroadcastMembershipChecker membershipChecker;
};

struct MqttFileBroadcastStats {
    std::uint64_t broadcasts = 0;
    std::uint64_t completed = 0;
    std::uint64_t failed = 0;
    std::uint64_t cancelled = 0;
    std::uint64_t sentFrames = 0;
    std::uint64_t receivedFrames = 0;
    std::uint64_t bytesSent = 0;
    std::uint64_t bytesReceived = 0;
};

class MqttFileBroadcast final {
public:
    static std::string groupTopicPrefix(const std::string& topicPrefix,
                                        std::uint32_t groupId);
    static std::string subscriptionTopic(const std::string& topicPrefix,
                                         std::uint32_t groupId);
    static std::string controlTopic(const std::string& topicPrefix,
                                    std::uint32_t groupId,
                                    const std::string& distributionId);
    static std::string dataTopic(const std::string& topicPrefix,
                                 std::uint32_t groupId,
                                 const std::string& distributionId);
    static bool parseTopic(const std::string& topic,
                           const std::string& topicPrefix,
                           std::uint32_t* groupId,
                           std::string* distributionId,
                           std::string* channel);

    MqttFileBroadcast(MqttFileBroadcastOptions options,
                      MqttFilePublishHandler publishHandler);
    ~MqttFileBroadcast();

    MqttFileBroadcast(const MqttFileBroadcast&) = delete;
    MqttFileBroadcast& operator=(const MqttFileBroadcast&) = delete;

    sdk::Result broadcastFile(const std::filesystem::path& sourcePath,
                              const std::string& remotePath,
                              std::string* distributionId = nullptr);
    sdk::Result cancel(const std::string& distributionId,
                       const std::string& reason = {});

    bool handleFrame(const std::string& topic,
                     const Bytes& frame,
                     std::string* error = nullptr);

    void setGroupId(std::uint32_t groupId);
    void setEventHandler(FileTransferEventHandler handler);
    MqttFileBroadcastStats stats() const;
    std::size_t activeDistributionCount() const;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace filetransfer
} // namespace sc
