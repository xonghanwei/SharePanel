#pragma once

#include <QByteArray>

#include "syncplayer/protocol/Discovery.h"

namespace syncplayer::sdk::discovery {

// 三端统一的预共享密钥：默认取 protocol::kDiscoverySharedKey，
// 环境变量 SP_DISCOVERY_KEY 非空时覆盖（服务端与客户端必须一致）。
QByteArray sharedKey();

// 32 位十六进制随机 nonce，用于请求与应答配对、防止重放。
QByteArray randomNonceHex();

// JSON 信封：tag + version + type + nonce + payload(加密后 hex) + signature(HMAC)。
QByteArray makeRequest(const protocol::DiscoveryRequest& request,
                       const QByteArray& key);
bool parseRequest(const QByteArray& datagram, const QByteArray& key,
                  protocol::DiscoveryRequest* request);

QByteArray makeReply(const protocol::DiscoveryReply& reply,
                     const QByteArray& key);
bool parseReply(const QByteArray& datagram, const QByteArray& key,
                protocol::DiscoveryReply* reply);

// 服务端定期广播的房间状态（type=state）；每次生成新的随机 nonce。
QByteArray makeState(const protocol::DiscoveryState& state,
                     const QByteArray& key);
bool parseState(const QByteArray& datagram, const QByteArray& key,
                protocol::DiscoveryState* state);

} // namespace syncplayer::sdk::discovery
