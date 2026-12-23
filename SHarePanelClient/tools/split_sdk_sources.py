r"""Split the upstream SharePanel SDK sources into client-side and server-side variants.

The script reads the pristine upstream tree (read-only) and regenerates:

  * d:\CodeBudd\SHarePanelClient\src\sdk\SharePanelClientSdk.cpp
  * d:\CodeBudd\SHarePanelServer\src\sdk\SharePanelServerSdk.cpp
  * d:\CodeBudd\SHarePanelClient\src\net\TcpControlChannel.cpp   (client channel only)
  * d:\CodeBudd\SHarePanelServer\src\net\TcpControlChannel.cpp   (server channel only)
  * d:\CodeBudd\SHarePanelClient\src\net\CloudTransports.cpp     (client transports)
  * d:\CodeBudd\SHarePanelServer\src\net\CloudTransports.cpp     (server transports)
  * d:\CodeBudd\SHarePanelClient\src\group\GroupProtocol.cpp     (client controller)

Run:  python tools/split_sdk_sources.py
"""

import os

SRC = r'd:\CodeBudd\SHarePanel'
CLI = r'd:\CodeBudd\SHarePanelClient'
SRV = r'd:\CodeBudd\SHarePanelServer'


def read(path):
    with open(path, encoding='utf-8') as handle:
        return handle.read()


def write(path, text):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, 'w', encoding='utf-8', newline='\n') as handle:
        handle.write(text)


def block(text, start, end=None):
    begin = text.index(start)
    finish = text.index(end, begin + len(start)) if end else len(text)
    return text[begin:finish]


def cut(text, start, end=None):
    piece = block(text, start, end)
    assert piece in text
    return text.replace(piece, '', 1)


def sub1(text, old, new):
    assert old in text, 'MISSING: ' + old[:70]
    return text.replace(old, new, 1)


def split_sdk_facade():
    sdk = read(os.path.join(SRC, 'src', 'sdk', 'SharePanelSdk.cpp'))
    head = sdk[:sdk.index('namespace sc {')]

    h1 = block(sdk, 'namespace sc {', 'const char* statusName(Status status) {')
    h2 = block(sdk, 'const char* statusName(Status status) {', 'class GroupAdminServiceImpl final {')
    admin = block(sdk, 'class GroupAdminServiceImpl final {',
                  'ServerHandle::ServerHandle(std::shared_ptr<LocalServer> impl)')
    srv_udp = block(sdk, 'ServerHandle::ServerHandle(std::shared_ptr<LocalServer> impl)',
                     'ClientHandle::ClientHandle(std::shared_ptr<LocalClient> impl,')
    cli_udp = block(sdk, 'ClientHandle::ClientHandle(std::shared_ptr<LocalClient> impl,',
                     'TcpServerHandle::TcpServerHandle(std::shared_ptr<TcpServerChannel> impl)')
    srv_tcp = block(sdk, 'TcpServerHandle::TcpServerHandle(std::shared_ptr<TcpServerChannel> impl)',
                     'TcpClientHandle::TcpClientHandle(')
    cli_tcp = block(sdk, 'TcpClientHandle::TcpClientHandle(', 'struct MqttHandle::State {')
    mqtt_a = block(sdk, 'struct MqttHandle::State {', 'MqttHandle::MqttHandle(')
    mqtt_b = block(sdk, 'MqttHandle::MqttHandle(', 'Result SharePanelSdk::startMqttServer(')
    mqtt_srv = block(sdk, 'Result SharePanelSdk::startMqttServer(',
                     'Result SharePanelSdk::connectMqttClient(')
    mqtt_cli = block(sdk, 'Result SharePanelSdk::connectMqttClient(',
                     'struct WebSocketHandle::State {')
    ws_a = block(sdk, 'struct WebSocketHandle::State {', 'WebSocketHandle::WebSocketHandle(')
    ws_b = block(sdk, 'WebSocketHandle::WebSocketHandle(',
                 'Result SharePanelSdk::startWebSocketServer(')
    ws_srv = block(sdk, 'Result SharePanelSdk::startWebSocketServer(',
                   'Result SharePanelSdk::connectWebSocketClient(')
    ws_cli = block(sdk, 'Result SharePanelSdk::connectWebSocketClient(',
                   'const char* SharePanelSdk::version() {')
    version = block(sdk, 'const char* SharePanelSdk::version() {',
                    'Result SharePanelSdk::openGroupDatabase(')
    database = block(sdk, 'Result SharePanelSdk::openGroupDatabase(',
                     'Result SharePanelSdk::startUdpServer(')
    srv_udp_factory = block(sdk, 'Result SharePanelSdk::startUdpServer(',
                             'Result SharePanelSdk::connectUdpClient(')
    cli_udp_factory = block(sdk, 'Result SharePanelSdk::connectUdpClient(',
                             'Result SharePanelSdk::startTcpServer(')
    srv_tcp_factory = block(sdk, 'Result SharePanelSdk::startTcpServer(',
                             'Result SharePanelSdk::connectTcpClient(')
    cli_tcp_factory = block(sdk, 'Result SharePanelSdk::connectTcpClient(',
                             'std::shared_ptr<PayloadDatasetCodec>')
    codec = 'std::shared_ptr<PayloadDatasetCodec>\n' + \
        block(sdk, 'SharePanelSdk::makeDefaultPayloadDatasetCodec() {')

    # ---- client variant -------------------------------------------------
    head_c = head.replace('#include "SharePanel/SDK/SharePanelSdk.h"',
                          '#include "SharePanel/SDK/SharePanelClientSdk.h"')
    head_c = head_c.replace('#include "SharePanel/Group/GroupDirectory.h"\n', '')
    head_c = head_c.replace('#include "SharePanel/Net/LocalServer.h"\n', '')
    # The client starts no group server, so it never verifies credentials.
    head_c = head_c.replace('#include "SharePanel/Group/GroupAuthExecutor.h"\n', '')

    h1_c = cut(h1, 'std::shared_ptr<GroupDirectory> openGroupDirectory(',
               'std::shared_ptr<GroupClientController> makeGroupClientController(')
    publish_old = block(h1_c, 'Result publishCloudControl(ICloudTransport* client,',
                         '} // namespace')
    publish_new = '''Result publishCloudControl(ICloudTransport* client,
                           const std::string& topic,
                           TransportType transport,
                           const Bytes& payload) {
    (void)topic;
    Bytes wire;
    std::string error;
    std::string envelopeId;
    if (!encodeCloudMessage(payload, transport, &wire, &error, &envelopeId)) {
        return failure("GroupControl", Status::InternalError, error);
    }

    if (!client) {
        return failure("GroupControl", Status::NotStarted,
                       "cloud transport is not started");
    }

    const auto published = client->publish(envelopeId, wire);
    if (!published.ok()) {
        const auto status = published.error == ErrorCode::RateLimited
                                ? Status::Busy
                                : Status::SendFailed;
        return failure("GroupControl", status, published.message);
    }
    return {};
}

'''
    h1_c = h1_c.replace(publish_old, publish_new, 1)

    mqtt_b_c = mqtt_b
    mqtt_b_c = sub1(mqtt_b_c, '    std::shared_ptr<GroupDirectory> groupDirectory,\n', '')
    mqtt_b_c = cut(mqtt_b_c, '    if (groupDirectory) {', '    auto state = state_;')
    mqtt_b_c = cut(mqtt_b_c, '    auto* groupServer = groupServer_.get();\n', '    auto* groupClientPtr')
    mqtt_b_c = sub1(mqtt_b_c, '[state, groupServer, groupClientPtr, serverTopic]',
                    '[state, groupClientPtr, serverTopic]')
    mqtt_b_c = cut(mqtt_b_c, '                        if (groupServer &&',
                   '                        if (groupClientPtr &&')
    mqtt_b_c = mqtt_b_c.replace('publishCloudControl(impl_.get(), nullptr,',
                                'publishCloudControl(impl_.get(),')

    mqtt_cli_c = sub1(
        mqtt_cli,
        'MqttHandle(std::move(transport), options.topic,\n'
        '                             mqttSubscribeTopic(options), nullptr,\n'
        '                             std::move(groupClient))',
        'MqttHandle(std::move(transport), options.topic,\n'
        '                             mqttSubscribeTopic(options),\n'
        '                             std::move(groupClient))')
    mqtt_cli_c = mqtt_cli_c.replace('publishCloudControl(handle.impl_.get(), nullptr,',
                                    'publishCloudControl(handle.impl_.get(),')

    ws_b_c = ws_b
    ws_b_c = sub1(ws_b_c, '    std::shared_ptr<WebSocketCloudServer> server,\n', '')
    ws_b_c = sub1(ws_b_c, '    std::shared_ptr<GroupDirectory> groupDirectory,\n', '')
    ws_b_c = sub1(ws_b_c, '      server_(std::move(server)),\n', '')
    ws_b_c = cut(ws_b_c,
                 '    auto* groupServerPtr = static_cast<GroupServerController*>(nullptr);\n',
                 '    auto* groupClientPtr')
    ws_b_c = sub1(ws_b_c, '[state, groupServerPtr, groupClientPtr, processTopic]',
                  '[state, groupClientPtr, processTopic]')
    ws_b_c = cut(ws_b_c, '            if (groupServerPtr &&\n', '            if (groupClientPtr &&')
    ws_b_c = cut(ws_b_c, '    if (server_) {',
                 'void WebSocketHandle::setDataHandler(WebSocketDataHandler handler) {')
    ws_b_c = sub1(ws_b_c, 'void WebSocketHandle::setDataHandler(WebSocketDataHandler handler) {',
                  '}\n\nvoid WebSocketHandle::setDataHandler(WebSocketDataHandler handler) {')
    ws_b_c = sub1(ws_b_c, '    if (!client_ && !server_) {', '    if (!client_) {')
    ws_b_c = sub1(
        ws_b_c,
        '''    CloudPublishResult published;
    if (client_) {
        published = client_->publish(envelopeId, wire);
    } else {
        if (server_->publish(publishTopic_, wire)) {
            published.accepted = true;
            published.error = ErrorCode::Ok;
        } else {
            published.error = ErrorCode::InternalError;
            published.message = "websocket publish failed";
        }
    }
''',
        '''    const auto published = client_->publish(envelopeId, wire);
''')
    ws_b_c = sub1(
        ws_b_c,
        '''    } else if (server_) {
        const auto transport = server_->stats();
        stats.accepted = transport.accepted;
        stats.rejected = transport.rejected;
        stats.rateLimited = transport.rateLimited;
        stats.published = transport.published;
        stats.received = transport.received;
        stats.clientCount = server_->clientCount();
        stats.healthy = transport.healthy;
        stats.latencyMs = transport.latencyMs;
    }
''',
        '    }\n')
    ws_b_c = sub1(ws_b_c,
                  '    return client_ ? client_->healthy() : (server_ && server_->healthy());',
                  '    return client_ && client_->healthy();')
    ws_b_c = cut(ws_b_c, 'int WebSocketHandle::clientCount() const {',
                 'Result WebSocketHandle::close() {')
    ws_b_c = sub1(
        ws_b_c,
        '''    if (client_) {
        client_->close();
        return {};
    }
    if (server_) {
        server_->close();
        return {};
    }
    return failure("WebSocketHandle", Status::NotStarted,
                   "websocket handle is empty");
''',
        '''    if (client_) {
        client_->close();
        return {};
    }
    return failure("WebSocketHandle", Status::NotStarted,
                   "websocket handle is empty");
''')

    ws_cli_c = sub1(
        ws_cli,
        'WebSocketHandle(client, nullptr, options.topic,\n'
        '                                  webSocketSubscribeTopic(options), nullptr,\n'
        '                                  std::move(groupClient))',
        'WebSocketHandle(client, options.topic,\n'
        '                                  webSocketSubscribeTopic(options),\n'
        '                                  std::move(groupClient))')
    ws_cli_c = ws_cli_c.replace('publishCloudControl(handle.client_.get(), nullptr,',
                                'publishCloudControl(handle.client_.get(),')

    client = (head_c + h1_c + h2 + cli_udp + cli_tcp + mqtt_a + mqtt_b_c + mqtt_cli_c +
              ws_a + ws_b_c + ws_cli_c + version + cli_udp_factory + cli_tcp_factory + codec)
    client = client.replace('publishCloudControl(client_.get(), server_.get(),',
                            'publishCloudControl(client_.get(),')
    client = client.replace('SharePanelSdk::', 'SharePanelClientSdk::')
    client = client.replace('"SharePanelSdk"', '"SharePanelClientSdk"')
    write(os.path.join(CLI, 'src', 'sdk', 'SharePanelClientSdk.cpp'), client)

    # ---- server variant -------------------------------------------------
    head_s = head.replace('#include "SharePanel/SDK/SharePanelSdk.h"',
                          '#include "SharePanel/SDK/SharePanelServerSdk.h"')
    head_s = head_s.replace('#include "SharePanel/Net/LocalClient.h"\n', '')

    h1_s = cut(h1, 'ClientRejectHandler makeRejectHandler(ClientRejectHandler userHandler) {',
               'LocalClient::HeartbeatOptions toLocalHeartbeat(')
    h1_s = cut(h1_s, 'LocalClient::HeartbeatOptions toLocalHeartbeat(',
               'HeartbeatOptions toSdkHeartbeat(const TcpHeartbeatOptions& options) {')
    h1_s = cut(h1_s, 'RejectReason toSdkReject(LocalClient::ConnectionRejectReason reason) {',
               'MetricsSnapshot toSnapshot(MetricsCollector& collector) {')
    h1_s = cut(h1_s, 'std::shared_ptr<GroupClientController> makeGroupClientController(',
               'bool sendUdpGroupControl(LocalClient* client, const Bytes& payload) {')
    h1_s = cut(h1_s, 'bool sendUdpGroupControl(LocalClient* client, const Bytes& payload) {',
               'Result publishCloudControl(ICloudTransport* client,')

    mqtt_b_s = mqtt_b
    mqtt_b_s = sub1(mqtt_b_s,
                    '    std::shared_ptr<GroupDirectory> groupDirectory,\n'
                    '    std::shared_ptr<GroupClientController> groupClient)\n',
                    '    std::shared_ptr<GroupDirectory> groupDirectory)\n')
    mqtt_b_s = sub1(mqtt_b_s, ',\n      groupClient_(std::move(groupClient))', '')
    mqtt_b_s = cut(mqtt_b_s, 'Result MqttHandle::requestGroupClients() {',
                   'MqttStats MqttHandle::stats() const {')
    mqtt_b_s = sub1(mqtt_b_s, '[state, groupServer, groupClientPtr, serverTopic]',
                    '[state, groupServer, serverTopic]')
    mqtt_b_s = sub1(mqtt_b_s, '    auto* groupClientPtr = groupClient_.get();\n', '')
    mqtt_b_s = cut(mqtt_b_s, '                        if (groupClientPtr &&',
                   '                        if (state->dataHandler) {')

    ws_b_s = ws_b
    ws_b_s = sub1(ws_b_s, '    std::shared_ptr<ICloudTransport> client,\n', '')
    ws_b_s = sub1(ws_b_s,
                   '    std::shared_ptr<GroupDirectory> groupDirectory,\n'
                   '    std::shared_ptr<GroupClientController> groupClient)\n',
                   '    std::shared_ptr<GroupDirectory> groupDirectory)\n')
    ws_b_s = sub1(ws_b_s, '    : client_(std::move(client)),\n      server_(std::move(server)),',
                  '    : server_(std::move(server)),')
    ws_b_s = sub1(ws_b_s, ',\n      groupClient_(std::move(groupClient))', '')
    ws_b_s = cut(ws_b_s, '    if (client_) {\n        client_->subscribe(', '    if (server_) {')
    ws_b_s = sub1(ws_b_s, '[state, groupServerPtr, groupClientPtr, processTopic]',
                  '[state, groupServerPtr, processTopic]')
    ws_b_s = sub1(ws_b_s, '    auto* groupClientPtr = groupClient_.get();\n', '')
    ws_b_s = cut(ws_b_s, '            if (groupClientPtr &&', '            if (state->dataHandler) {')
    ws_b_s = cut(ws_b_s, 'Result WebSocketHandle::requestGroupClients() {',
                 'WebSocketStats WebSocketHandle::stats() const {')
    ws_b_s = sub1(ws_b_s, '    if (!client_ && !server_) {', '    if (!server_) {')
    ws_b_s = sub1(
        ws_b_s,
        '''    CloudPublishResult published;
    if (client_) {
        published = client_->publish(envelopeId, wire);
    } else {
        if (server_->publish(publishTopic_, wire)) {
            published.accepted = true;
            published.error = ErrorCode::Ok;
        } else {
            published.error = ErrorCode::InternalError;
            published.message = "websocket publish failed";
        }
    }
''',
        '''    CloudPublishResult published;
    if (server_->publish(publishTopic_, wire)) {
        published.accepted = true;
        published.error = ErrorCode::Ok;
    } else {
        published.error = ErrorCode::InternalError;
        published.message = "websocket publish failed";
    }
''')
    ws_b_s = sub1(
        ws_b_s,
        '''    if (client_) {
        const auto transport = client_->stats();
        stats.accepted = transport.accepted;
        stats.rejected = transport.rejected;
        stats.rateLimited = transport.rateLimited;
        stats.published = transport.published;
        stats.received = transport.received;
        stats.healthy = transport.healthy;
        stats.latencyMs = transport.latencyMs;
    } else if (server_) {
        const auto transport = server_->stats();
''',
        '''    if (server_) {
        const auto transport = server_->stats();
''')
    ws_b_s = sub1(ws_b_s,
                  '    return client_ ? client_->healthy() : (server_ && server_->healthy());',
                  '    return server_ && server_->healthy();')
    ws_b_s = sub1(
        ws_b_s,
        '''    if (client_) {
        client_->close();
        return {};
    }
    if (server_) {
        server_->close();
        return {};
    }
''',
        '''    if (server_) {
        server_->close();
        return {};
    }
''')

    ws_srv_s = sub1(
        ws_srv,
        'WebSocketHandle(nullptr, server, options.topic,\n'
        '                           webSocketSubscribeTopic(options),\n'
        '                           std::move(directory))',
        'WebSocketHandle(server, options.topic,\n'
        '                           webSocketSubscribeTopic(options),\n'
        '                           std::move(directory))')

    server = (head_s + h1_s + h2 + admin + srv_udp + srv_tcp + mqtt_a + mqtt_b_s + mqtt_srv +
              ws_a + ws_b_s + ws_srv_s + version + database + srv_udp_factory +
              codec)
    # The TCP group server of the upper server only exists in the server
    # project: it registers the group servers and routes the cross group
    # traffic. It is implemented in src/sdk/SharePanelServerTcpServer.cpp,
    # which this script never touches.
    server = server.replace('SharePanelSdk::', 'SharePanelServerSdk::')
    server = server.replace('"SharePanelSdk"', '"SharePanelServerSdk"')
    server = server.replace('    return LocalClient::clientIdFromGuid(guid);',
                            '    return identity::deriveProtocolClientId(guid);')
    write(os.path.join(SRV, 'src', 'sdk', 'SharePanelServerSdk.cpp'), server)


def split_tcp_control_channel():
    text = read(os.path.join(SRC, 'src', 'net', 'TcpControlChannel.cpp'))
    head = text[:text.index('namespace sc {')]
    common = block(text, 'namespace sc {',
                   'class TcpServerChannelPrivate final : public QObject {')
    server = block(text, 'class TcpServerChannelPrivate final : public QObject {',
                   'class TcpClientChannelPrivate final : public QObject {')
    client = block(text, 'class TcpClientChannelPrivate final : public QObject {',
                   '} // namespace sc')
    write(os.path.join(CLI, 'src', 'net', 'TcpControlChannel.cpp'),
          head + common + client + '} // namespace sc\n')
    write(os.path.join(SRV, 'src', 'net', 'TcpControlChannel.cpp'),
          head + common + server + '} // namespace sc\n')


def split_cloud_transports():
    text = read(os.path.join(SRC, 'src', 'net', 'CloudTransports.cpp'))
    head = text[:text.index('namespace sc {')]
    common = block(text, 'namespace sc {',
                   'class MqttCloudTransportPrivate final : public QObject {')
    mqtt = block(text, 'class MqttCloudTransportPrivate final : public QObject {',
                 'class WebSocketCloudTransportPrivate final : public QObject {')
    ws_client = block(text, 'class WebSocketCloudTransportPrivate final : public QObject {',
                      'class WebSocketCloudServerPrivate final : public QObject {')
    ws_server = block(text, 'class WebSocketCloudServerPrivate final : public QObject {',
                      'UnsupportedCloudTransport::UnsupportedCloudTransport(')
    tail = block(text, 'UnsupportedCloudTransport::UnsupportedCloudTransport(',
                 '} // namespace sc')
    write(os.path.join(CLI, 'src', 'net', 'CloudTransports.cpp'),
          head + common + mqtt + ws_client + tail + '} // namespace sc\n')
    server = head + common + mqtt + ws_server + tail + '} // namespace sc\n'
    server = sub1(server,
                  '''    case CloudProtocol::WebSocket:
        return std::make_shared<WebSocketCloudTransport>(config);''',
                  '''    case CloudProtocol::WebSocket:
        return std::make_shared<UnsupportedCloudTransport>(config.type);''')
    write(os.path.join(SRV, 'src', 'net', 'CloudTransports.cpp'), server)


def split_group_protocol():
    text = read(os.path.join(SRC, 'src', 'group', 'GroupProtocol.cpp'))
    head = text[:text.index('namespace sc {')]
    common = block(text, 'namespace sc {', 'GroupServerController::GroupServerController(')
    client = block(text, 'GroupClientController::GroupClientController(',
                   '} // namespace sc')
    # The client keeps no group server, so it neither authenticates clients
    # nor keeps the shared runtime state.
    head_client = head.replace('#include "SharePanel/Group/GroupAuthExecutor.h"\n', '')
    write(os.path.join(CLI, 'src', 'group', 'GroupProtocol.cpp'),
          head_client + common + client + '} // namespace sc\n')
    # The server owns the group server controller, so it takes the file as is.
    write(os.path.join(SRV, 'src', 'group', 'GroupProtocol.cpp'), text)


def copy_group_runtime():
    """Copies the group runtime that only the server needs.

    The shared state and the authentication executor are server side: the
    client never registers a group session and never verifies credentials.
    """
    for relative in (('include', 'SharePanel', 'Group', 'GroupSharedState.h'),
                     ('include', 'SharePanel', 'Group', 'GroupAuthExecutor.h'),
                     ('src', 'group', 'GroupSharedState.cpp'),
                     ('src', 'group', 'GroupAuthExecutor.cpp')):
        source = os.path.join(SRC, *relative)
        target = os.path.join(SRV, *relative)
        write(target, read(source))


def copy_shared_types():
    """Copies the group types that both sides need unchanged."""
    relative = ('include', 'SharePanel', 'Group', 'GroupTypes.h')
    text = read(os.path.join(SRC, *relative))
    write(os.path.join(CLI, *relative), text)
    write(os.path.join(SRV, *relative), text)


def split_public_headers():
    """Trim the shared public headers down to the classes each side owns."""
    group = read(os.path.join(SRC, 'include', 'SharePanel', 'Group', 'GroupProtocol.h'))
    group_client = group.replace('#include "SharePanel/Group/GroupDirectory.h"\n', '')
    # The client has no group server controller, so it does not need the
    # shared runtime state either.
    group_client = group_client.replace(
        '#include "SharePanel/Group/GroupSharedState.h"\n', '')
    server_class = block(group_client, 'class GroupServerController final {',
                          'class GroupClientController final {')
    group_client = group_client.replace(server_class, '', 1)
    write(os.path.join(CLI, 'include', 'SharePanel', 'Group', 'GroupProtocol.h'),
          group_client)
    # The server owns the group server controller and takes the header as is.
    write(os.path.join(SRV, 'include', 'SharePanel', 'Group', 'GroupProtocol.h'),
          group)

    transports = read(os.path.join(SRC, 'include', 'SharePanel', 'Net', 'CloudTransports.h'))
    ws_server = block(transports, 'class WebSocketCloudServerPrivate;',
                      'class UnsupportedCloudTransport final : public ICloudTransport {')
    ws_client = block(transports, 'class WebSocketCloudTransportPrivate;',
                      'class WebSocketCloudServerPrivate;')
    write(os.path.join(CLI, 'include', 'SharePanel', 'Net', 'CloudTransports.h'),
          transports.replace(ws_server, '', 1))
    write(os.path.join(SRV, 'include', 'SharePanel', 'Net', 'CloudTransports.h'),
          transports.replace(ws_client, '', 1))

    tcp = read(os.path.join(SRC, 'include', 'SharePanel', 'Net', 'TcpControlChannel.h'))
    tcp_server = block(tcp, 'class TcpServerChannelPrivate;',
                       'class TcpClientChannelPrivate;')
    tcp_client = block(tcp, 'class TcpClientChannelPrivate;', '} // namespace sc')
    write(os.path.join(CLI, 'include', 'SharePanel', 'Net', 'TcpControlChannel.h'),
          tcp.replace(tcp_server, '', 1))
    write(os.path.join(SRV, 'include', 'SharePanel', 'Net', 'TcpControlChannel.h'),
          tcp.replace(tcp_client, '', 1))

    types = read(os.path.join(CLI, 'include', 'SharePanel', 'SDK', 'SharePanelSdkTypes.h'))
    write(os.path.join(SRV, 'include', 'SharePanel', 'SDK', 'SharePanelSdkTypes.h'),
          types)


def rename_references():
    """Point every copied source at the role specific SDK header and facade."""
    for base, header in ((CLI, 'SharePanelClientSdk'), (SRV, 'SharePanelServerSdk')):
        for root, dirs, files in os.walk(base):
            dirs[:] = [d for d in dirs
                       if d not in ('third_party', 'build', 'build-mingw', '.git')]
            for name in files:
                if not name.endswith(('.h', '.cpp')):
                    continue
                path = os.path.join(root, name)
                text = read(path)
                updated = text.replace('SharePanel/SDK/SharePanelSdk.h',
                                       'SharePanel/SDK/%s.h' % header)
                updated = updated.replace('SharePanelSdk::', '%s::' % header)
                if updated != text:
                    write(path, updated)


def main():
    split_sdk_facade()
    split_tcp_control_channel()
    split_cloud_transports()
    split_group_protocol()
    copy_group_runtime()
    copy_shared_types()
    split_public_headers()
    rename_references()
    print('split complete')


if __name__ == '__main__':
    main()
