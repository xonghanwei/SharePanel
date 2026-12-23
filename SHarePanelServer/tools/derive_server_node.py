"""Derive the server-side sharepanel-node copy from the pristine upstream node.

The upstream node hosts four roles in a single translation unit:

  * server            -- group database plus TCP/UDP/MQTT/WebSocket listeners
  * client            -- TCP client plus file transfer console
  * broadcast-send    -- MQTT file broadcast publisher
  * broadcast-receive -- MQTT file broadcast subscriber

This script emits the server-only copy that links SharePanelServerSdk. The
three client roles are dropped because their entry points (connectTcpClient,
connectMqttClient) and the SharePanel/File/* module only exist in
SharePanelClientSdk; the upstream node keeps them untouched.

Run:  python tools/derive_server_node.py
"""

import os
import re

SRC = r'd:\CodeBudd\SHarePanel'
DST = r'd:\CodeBudd\SHarePanelServer'

UPSTREAM_NODE = os.path.join(SRC, 'apps', 'sharepanel-node', 'main.cpp')
SERVER_NODE = os.path.join(DST, 'apps', 'sharepanel-node', 'main.cpp')

# Client-only top level blocks, keyed by the exact opening line. Each block
# runs up to the next top level definition and is removed verbatim.
CLIENT_ONLY_BLOCKS = [
    'QString clientConfigPath() {',
    'class ServerConfigController : public QObject {',
    'class HttpProxyLink final : public QObject {',
    'class HttpReverseProxy final : public QTcpServer {',
    'bool isLocalUpstreamHost(const QString& value) {',
    'QString digestHex(const filetransfer::FileTransferDigest& digest) {',
    'quint16 optionPortAllowZero(QCommandLineParser& parser,',
    'GroupClientProfile makeGroupClient(const QString& account,',
    'QString defaultClientAccount(const QString& guid) {',
    'bool ensureClientAccount(GroupAdminHandle* admin,',
    'bool prepareClientLogin(QCommandLineParser& parser,',
    'int runClientFileOp(QCoreApplication& app, QCommandLineParser& parser) {',
    'int runClient(QCoreApplication& app, QCommandLineParser& parser) {',
    'int runBroadcastSend(QCoreApplication& app, QCommandLineParser& parser) {',
    'int runBroadcastReceive(QCoreApplication& app, QCommandLineParser& parser) {',
]

# Command line options that only the dropped client roles consumed.
CLIENT_ONLY_OPTIONS = [
    'client-account',
    'client-password',
    'group-id',
    'guid',
    'name',
    'file',
    'file-op',
    'target-guid',
    'local-name',
    'root',
    'sync-action',
    'remote-path',
    'incoming-dir',
    'outgoing-dir',
    'chunk-size',
    'web-proxy-port',
    'web-upstream-host',
    'web-upstream-port',
]


def read(path):
    with open(path, encoding='utf-8') as handle:
        return handle.read()


def write(path, text):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, 'w', encoding='utf-8', newline='\n') as handle:
        handle.write(text)


def block_end(lines, start):
    """Return the index just past the closing brace of the block at `start`.

    Brace counting is done on a sanitized copy of each line so that braces
    inside string or character literals never skew the depth.
    """
    depth = 0
    opened = False
    for index in range(start, len(lines)):
        for char in sanitize(lines[index]):
            if char == '{':
                depth += 1
                opened = True
            elif char == '}':
                depth -= 1
                if opened and depth == 0:
                    return index + 1
    raise AssertionError('unterminated block at line %d' % (start + 1))


def sanitize(line):
    """Blank out string and character literals so braces can be counted."""
    out = []
    quote = None
    escaped = False
    for char in line:
        if quote is not None:
            if escaped:
                escaped = False
                continue
            if char == '\\':
                escaped = True
                continue
            if char == quote:
                quote = None
            out.append(' ')
            continue
        if char in ('"', "'"):
            quote = char
            out.append(' ')
            continue
        out.append(char)
    return out


def drop_block(lines, opening):
    """Remove the top level block that starts with `opening`."""
    start = next(i for i, line in enumerate(lines) if line.startswith(opening))
    end = block_end(lines, start)
    # Trim the blank separator lines that surrounded the removed block.
    while end < len(lines) and lines[end] == '':
        end += 1
    while start > 0 and lines[start - 1] == '':
        start -= 1
    result = lines[:start] + lines[end:]
    # Keep exactly one blank line between the neighbouring definitions.
    if start > 0 and start < len(result) and result[start - 1] != '':
        result.insert(start, '')
    return result


def drop_option(lines, name):
    """Remove the QCommandLineOption entry that declares `name`.

    The option name must be matched in the first argument position. A plain
    substring search would also hit value names such as the "name" value of
    the --group-name option, which declares QStringLiteral("name") as well.
    """
    pattern = re.compile(r'QCommandLineOption\(QStringList\(\)\s*<<\s*QStringLiteral\("([^"]+)"\)')
    start = None
    for i, line in enumerate(lines):
        match = pattern.search(line)
        if match and match.group(1) == name:
            start = i
            break
    if start is None:
        raise AssertionError('option not found: ' + name)
    # The declaration spans from the opening parenthesis to its closing one.
    depth = 0
    end = start
    while end < len(lines):
        depth += lines[end].count('(') - lines[end].count(')')
        if depth <= 0 and end > start:
            break
        end += 1
    del lines[start:end + 1]
    # The removed option may have left a double blank line behind.
    index = start
    while index < len(lines) - 1 and lines[index] == '' and lines[index + 1] == '':
        del lines[index]
    return lines


def rewrite_mqtt_options(lines):
    """The server SDK exposes groupServer only, so drop the client profile."""
    start = next(i for i, line in enumerate(lines)
                 if line.startswith('MqttOptions makeMqttOptions(const QString& broker,'))
    end = start
    while not lines[end].startswith('}'):
        end += 1
    block = lines[start:end + 1]
    out = []
    for line in block:
        if 'const GroupClientProfile& profile,' in line:
            continue
        if 'const GroupServerOptions& groupServer = {})' in line:
            out.append('                            const GroupServerOptions& groupServer) {')
            continue
        if 'options.groupClient = profile;' in line:
            continue
        out.append(line)
    lines[start:end + 1] = out
    return lines


def rewrite_call_site(lines):
    """runServer used to pass an empty client profile to makeMqttOptions."""
    out = []
    for line in lines:
        if 'makeMqttOptions(broker, mqttTopic, mqttSubscribe, {}, groupOptions)' in line:
            out.append('            makeMqttOptions(broker, mqttTopic, mqttSubscribe, groupOptions);')
            continue
        out.append(line)
    return out


def rewrite_mode_switch(lines):
    """Only the server role survives; unknown modes report the removal."""
    out = []
    skip = False
    for line in lines:
        if 'if (mode == QStringLiteral("client")) {' in line:
            skip = True
            continue
        if skip:
            if line == '    }':
                skip = False
            continue
        if 'if (mode == QStringLiteral("broadcast-send")) {' in line:
            skip = True
            continue
        if skip:
            if line == '    }':
                skip = False
            continue
        if 'if (mode == QStringLiteral("broadcast-receive")) {' in line:
            skip = True
            continue
        if skip:
            if line == '    }':
                skip = False
            continue
        out.append(line)
    return out


def rewrite_unknown_mode(lines):
    out = []
    for line in lines:
        if 'qCritical().noquote() << "unknown mode:" << mode;' in line:
            out.append('    qCritical().noquote() << "unsupported mode:" << mode')
            out.append('                      << "(this node only serves the server role)";')
            continue
        out.append(line)
    return out


def rewrite_description(lines):
    out = []
    skip_next = False
    for line in lines:
        if 'QStringLiteral("SharePanel cross-platform SDK host and standalone node")' in line:
            out.append('        QStringLiteral("SharePanel server node (group database and '
                       'transport listeners)"));')
            continue
        if 'QStringLiteral("server, client, broadcast-send or "' in line:
            out.append('                           QStringLiteral("server"),')
            skip_next = True
            continue
        if skip_next and '"broadcast-receive"' in line:
            skip_next = False
            continue
        out.append(line)
    return out


def rewrite_includes(lines):
    out = []
    for line in lines:
        if line.strip() == '#include "SharePanel/File/FileTransferService.h"':
            continue
        if line.strip() == '#include "SharePanel/File/MqttFileBroadcast.h"':
            continue
        if line.strip() == '#include "SharePanel/SDK/SharePanelSdk.h"':
            out.append('#include "SharePanel/SDK/SharePanelServerSdk.h"')
            continue
        out.append(line)
    return out


def rename_sdk(lines):
    out = []
    for line in lines:
        out.append(line.replace('SharePanelSdk::', 'SharePanelServerSdk::'))
    return out


def prune_unused_includes(lines):
    """Drop Qt includes whose type no longer appears in the trimmed source."""
    body = '\n'.join(line for line in lines
                     if not line.strip().startswith('#include <Q'))
    pruned = []
    for line in lines:
        stripped = line.strip()
        if stripped.startswith('#include <Q'):
            name = stripped[len('#include <'):-1]
            if not re.search(r'\b%s\b' % re.escape(name), body):
                continue
        pruned.append(line)
    return pruned


def main():
    text = read(UPSTREAM_NODE)
    lines = text.split('\n')

    lines = rewrite_includes(lines)
    for opening in CLIENT_ONLY_BLOCKS:
        lines = drop_block(lines, opening)
    for name in CLIENT_ONLY_OPTIONS:
        lines = drop_option(lines, name)
    lines = rewrite_mqtt_options(lines)
    lines = rewrite_call_site(lines)
    lines = rewrite_mode_switch(lines)
    lines = rewrite_unknown_mode(lines)
    lines = rewrite_description(lines)
    lines = rename_sdk(lines)
    lines = prune_unused_includes(lines)

    write(SERVER_NODE, '\n'.join(lines))
    print('derived %s' % SERVER_NODE)


if __name__ == '__main__':
    main()
