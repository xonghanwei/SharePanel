#include "cloudconfig.h"

#include <QStringList>

namespace {

bool readValue(const QStringList &args, int *index, const QString &name, QString *out,
               CloudConfig *config)
{
    const QString &current = args.at(*index);
    if (current == name) {
        if (*index + 1 >= args.size()) {
            config->error = QStringLiteral("参数 %1 缺少取值").arg(name);
            return false;
        }
        *out = args.at(++(*index));
        return true;
    }
    const QString prefix = name + QLatin1Char('=');
    if (current.startsWith(prefix)) {
        *out = current.mid(prefix.size());
        return true;
    }
    config->error = QStringLiteral("参数解析失败：%1").arg(name);
    return false;
}

bool toInt(const QString &text, int *out, int minValue, int maxValue, const QString &name,
           CloudConfig *config)
{
    bool ok = false;
    const int value = text.toInt(&ok);
    if (!ok || value < minValue || value > maxValue) {
        config->error = QStringLiteral("参数 %1 取值非法：%2（允许 %3~%4）")
                            .arg(name, text)
                            .arg(minValue)
                            .arg(maxValue);
        return false;
    }
    *out = value;
    return true;
}

bool toPort(const QString &text, quint16 *out, const QString &name, CloudConfig *config)
{
    int value = 0;
    if (!toInt(text, &value, 1, 65535, name, config))
        return false;
    *out = static_cast<quint16>(value);
    return true;
}

/** 允许 0 的端口：0 表示该监听不开启（用于关闭暂存/管理面） */
bool toPortOrZero(const QString &text, quint16 *out, const QString &name, CloudConfig *config)
{
    int value = 0;
    if (!toInt(text, &value, 0, 65535, name, config))
        return false;
    *out = static_cast<quint16>(value);
    return true;
}

bool toBytes(const QString &text, qint64 *out, const QString &name, CloudConfig *config)
{
    QString number = text.trimmed();
    qint64 factor = 1;
    const QString upper = number.toUpper();
    if (upper.endsWith(QLatin1String("GB"))) {
        factor = 1024LL * 1024 * 1024;
        number.chop(2);
    } else if (upper.endsWith(QLatin1String("MB"))) {
        factor = 1024LL * 1024;
        number.chop(2);
    } else if (upper.endsWith(QLatin1String("KB"))) {
        factor = 1024;
        number.chop(2);
    }
    bool ok = false;
    const qint64 value = number.toLongLong(&ok);
    if (!ok || value < 0) {
        config->error = QStringLiteral("参数 %1 取值非法：%2").arg(name, text);
        return false;
    }
    *out = value * factor;
    return true;
}

} // namespace

CloudConfig parseCloudOptions(const QStringList &arguments)
{
    CloudConfig config;
    const QStringList args = arguments;

    for (int i = 1; i < args.size(); ++i) {
        const QString &arg = args.at(i);
        if (arg == QLatin1String("-h") || arg == QLatin1String("--help")) {
            config.help = true;
            return config;
        }
        if (arg == QLatin1String("--version") || arg == QLatin1String("-v")) {
            config.version = true;
            return config;
        }
        if (arg == QLatin1String("--verbose"))
            config.verbose = true;
        else if (arg == QLatin1String("--log-json"))
            config.logJson = true;
        else if (arg == QLatin1String("--allow-plaintext"))
            config.allowPlaintext = true;
        else if (arg == QLatin1String("--allow-all"))
            config.allowAll = true;
        else if (arg == QLatin1String("--presence"))
            config.presence = true;
        else if (arg == QLatin1String("--list-nodes"))
            config.listNodes = true;
        else if (arg == QLatin1String("--list-acl"))
            config.listAcl = true;
        else if (arg == QLatin1String("--enable"))
            config.enableNode = true;
        else if (arg == QLatin1String("--disable"))
            config.disableNode = true;
        else if (arg == QLatin1String("--data-dir")) {
            if (!readValue(args, &i, arg, &config.dataDir, &config))
                return config;
        } else if (arg.startsWith(QLatin1String("--data-dir="))) {
            if (!readValue(args, &i, QStringLiteral("--data-dir"), &config.dataDir, &config))
                return config;
        } else if (arg == QLatin1String("--listen")) {
            if (!readValue(args, &i, arg, &config.listenAddr, &config))
                return config;
        } else if (arg.startsWith(QLatin1String("--listen="))) {
            if (!readValue(args, &i, QStringLiteral("--listen"), &config.listenAddr, &config))
                return config;
        } else if (arg == QLatin1String("--cert")) {
            if (!readValue(args, &i, arg, &config.certFile, &config))
                return config;
        } else if (arg.startsWith(QLatin1String("--cert="))) {
            if (!readValue(args, &i, QStringLiteral("--cert"), &config.certFile, &config))
                return config;
        } else if (arg == QLatin1String("--key")) {
            if (!readValue(args, &i, arg, &config.keyFile, &config))
                return config;
        } else if (arg.startsWith(QLatin1String("--key="))) {
            if (!readValue(args, &i, QStringLiteral("--key"), &config.keyFile, &config))
                return config;
        } else if (arg == QLatin1String("--ca")) {
            if (!readValue(args, &i, arg, &config.caFile, &config))
                return config;
        } else if (arg.startsWith(QLatin1String("--ca="))) {
            if (!readValue(args, &i, QStringLiteral("--ca"), &config.caFile, &config))
                return config;
        } else if (arg == QLatin1String("--log-file")) {
            if (!readValue(args, &i, arg, &config.logFile, &config))
                return config;
        } else if (arg.startsWith(QLatin1String("--log-file="))) {
            if (!readValue(args, &i, QStringLiteral("--log-file"), &config.logFile, &config))
                return config;
        } else if (arg == QLatin1String("--add-node")) {
            if (!readValue(args, &i, arg, &config.addNode, &config))
                return config;
        } else if (arg.startsWith(QLatin1String("--add-node="))) {
            if (!readValue(args, &i, QStringLiteral("--add-node"), &config.addNode, &config))
                return config;
        } else if (arg == QLatin1String("--name")) {
            if (!readValue(args, &i, arg, &config.nodeName, &config))
                return config;
        } else if (arg.startsWith(QLatin1String("--name="))) {
            if (!readValue(args, &i, QStringLiteral("--name"), &config.nodeName, &config))
                return config;
        } else if (arg == QLatin1String("--rotate-node")) {
            if (!readValue(args, &i, arg, &config.rotateNode, &config))
                return config;
        } else if (arg.startsWith(QLatin1String("--rotate-node="))) {
            if (!readValue(args, &i, QStringLiteral("--rotate-node"), &config.rotateNode, &config))
                return config;
        } else if (arg == QLatin1String("--remove-node")) {
            if (!readValue(args, &i, arg, &config.removeNode, &config))
                return config;
        } else if (arg.startsWith(QLatin1String("--remove-node="))) {
            if (!readValue(args, &i, QStringLiteral("--remove-node"), &config.removeNode, &config))
                return config;
        } else if (arg == QLatin1String("--node")) {
            if (!readValue(args, &i, arg, &config.targetNode, &config))
                return config;
        } else if (arg.startsWith(QLatin1String("--node="))) {
            if (!readValue(args, &i, QStringLiteral("--node"), &config.targetNode, &config))
                return config;
        } else if (arg == QLatin1String("--set-acl")) {
            QString value;
            if (!readValue(args, &i, arg, &value, &config))
                return config;
            config.setAcl.append(value);
        } else if (arg.startsWith(QLatin1String("--set-acl="))) {
            QString value;
            if (!readValue(args, &i, QStringLiteral("--set-acl"), &value, &config))
                return config;
            config.setAcl.append(value);
        } else if (arg == QLatin1String("--tunnel-port") || arg.startsWith(QLatin1String("--tunnel-port="))) {
            QString value;
            if (!readValue(args, &i, QStringLiteral("--tunnel-port"), &value, &config))
                return config;
            if (!toPort(value, &config.tunnelPort, QStringLiteral("--tunnel-port"), &config))
                return config;
        } else if (arg == QLatin1String("--spool-port") || arg.startsWith(QLatin1String("--spool-port="))) {
            QString value;
            if (!readValue(args, &i, QStringLiteral("--spool-port"), &value, &config))
                return config;
            if (!toPortOrZero(value, &config.spoolPort, QStringLiteral("--spool-port"), &config))
                return config;
        } else if (arg == QLatin1String("--admin-port") || arg.startsWith(QLatin1String("--admin-port="))) {
            QString value;
            if (!readValue(args, &i, QStringLiteral("--admin-port"), &value, &config))
                return config;
            if (!toPortOrZero(value, &config.adminPort, QStringLiteral("--admin-port"), &config))
                return config;
        } else if (arg == QLatin1String("--max-spool-bytes")
                   || arg.startsWith(QLatin1String("--max-spool-bytes="))) {
            QString value;
            if (!readValue(args, &i, QStringLiteral("--max-spool-bytes"), &value, &config))
                return config;
            if (!toBytes(value, &config.maxSpoolBytes, QStringLiteral("--max-spool-bytes"),
                         &config))
                return config;
        } else if (arg == QLatin1String("--max-spool-per-node")
                   || arg.startsWith(QLatin1String("--max-spool-per-node="))) {
            QString value;
            if (!readValue(args, &i, QStringLiteral("--max-spool-per-node"), &value, &config))
                return config;
            if (!toBytes(value, &config.maxSpoolBytesPerNode,
                         QStringLiteral("--max-spool-per-node"), &config))
                return config;
        } else if (arg == QLatin1String("--spool-ttl-hours")
                   || arg.startsWith(QLatin1String("--spool-ttl-hours="))) {
            QString value;
            if (!readValue(args, &i, QStringLiteral("--spool-ttl-hours"), &value, &config))
                return config;
            int hours = 0;
            if (!toInt(value, &hours, 1, 24 * 365, QStringLiteral("--spool-ttl-hours"), &config))
                return config;
            config.spoolTtlMs = static_cast<qint64>(hours) * 3600 * 1000;
        } else if (arg == QLatin1String("--heartbeat")
                   || arg.startsWith(QLatin1String("--heartbeat="))) {
            QString value;
            if (!readValue(args, &i, QStringLiteral("--heartbeat"), &value, &config))
                return config;
            if (!toInt(value, &config.heartbeatMs, 1000, 300000, QStringLiteral("--heartbeat"),
                       &config))
                return config;
        } else if (arg == QLatin1String("--dead-timeout")
                   || arg.startsWith(QLatin1String("--dead-timeout="))) {
            QString value;
            if (!readValue(args, &i, QStringLiteral("--dead-timeout"), &value, &config))
                return config;
            if (!toInt(value, &config.deadTimeoutMs, 1000, 3600000,
                       QStringLiteral("--dead-timeout"), &config))
                return config;
        } else if (arg == QLatin1String("--max-channels")
                   || arg.startsWith(QLatin1String("--max-channels="))) {
            QString value;
            if (!readValue(args, &i, QStringLiteral("--max-channels"), &value, &config))
                return config;
            if (!toInt(value, &config.maxChannelsPerNode, 1, 256,
                       QStringLiteral("--max-channels"), &config))
                return config;
        } else if (arg == QLatin1String("--max-connections")
                   || arg.startsWith(QLatin1String("--max-connections="))) {
            QString value;
            if (!readValue(args, &i, QStringLiteral("--max-connections"), &value, &config))
                return config;
            if (!toInt(value, &config.maxConnections, 1, 65536,
                       QStringLiteral("--max-connections"), &config))
                return config;
        } else if (arg == QLatin1String("--mqtt-port")
                   || arg.startsWith(QLatin1String("--mqtt-port="))) {
            QString value;
            if (!readValue(args, &i, QStringLiteral("--mqtt-port"), &value, &config))
                return config;
            if (!toPortOrZero(value, &config.mqttPort, QStringLiteral("--mqtt-port"), &config))
                return config;
        } else if (arg == QLatin1String("--mqtt-heartbeat")
                   || arg.startsWith(QLatin1String("--mqtt-heartbeat="))) {
            QString value;
            if (!readValue(args, &i, QStringLiteral("--mqtt-heartbeat"), &value, &config))
                return config;
            if (!toInt(value, &config.mqttHeartbeatSecs, 1, 3600,
                       QStringLiteral("--mqtt-heartbeat"), &config))
                return config;
        } else if (arg == QLatin1String("--mqtt-sweep")
                   || arg.startsWith(QLatin1String("--mqtt-sweep="))) {
            QString value;
            if (!readValue(args, &i, QStringLiteral("--mqtt-sweep"), &value, &config))
                return config;
            if (!toInt(value, &config.mqttSweepMs, 200, 60000, QStringLiteral("--mqtt-sweep"),
                       &config))
                return config;
        } else if (arg == QLatin1String("--mqtt-max-payload")
                   || arg.startsWith(QLatin1String("--mqtt-max-payload="))) {
            QString value;
            if (!readValue(args, &i, QStringLiteral("--mqtt-max-payload"), &value, &config))
                return config;
            if (!toBytes(value, &config.mqttMaxPayload, QStringLiteral("--mqtt-max-payload"),
                         &config))
                return config;
            if (config.mqttMaxPayload < 256 || config.mqttMaxPayload > 16LL * 1024 * 1024) {
                config.error = QStringLiteral("--mqtt-max-payload 取值范围为 256~16777216 字节");
                return config;
            }
        } else if (arg == QLatin1String("--mqtt-max-clients")
                   || arg.startsWith(QLatin1String("--mqtt-max-clients="))) {
            QString value;
            if (!readValue(args, &i, QStringLiteral("--mqtt-max-clients"), &value, &config))
                return config;
            if (!toInt(value, &config.mqttMaxClients, 1, 65536,
                       QStringLiteral("--mqtt-max-clients"), &config))
                return config;
        } else if (arg == QLatin1String("--mqtt-user")
                   || arg.startsWith(QLatin1String("--mqtt-user="))) {
            if (!readValue(args, &i, QStringLiteral("--mqtt-user"), &config.mqttUser, &config))
                return config;
        } else if (arg == QLatin1String("--mqtt-password")
                   || arg.startsWith(QLatin1String("--mqtt-password="))) {
            if (!readValue(args, &i, QStringLiteral("--mqtt-password"), &config.mqttPassword,
                           &config))
                return config;
        } else if (arg == QLatin1String("--log-max-size")
                   || arg.startsWith(QLatin1String("--log-max-size="))) {
            QString value;
            if (!readValue(args, &i, QStringLiteral("--log-max-size"), &value, &config))
                return config;
            if (!toBytes(value, &config.logMaxSize, QStringLiteral("--log-max-size"), &config))
                return config;
        } else if (arg == QLatin1String("--log-max-files")
                   || arg.startsWith(QLatin1String("--log-max-files="))) {
            QString value;
            if (!readValue(args, &i, QStringLiteral("--log-max-files"), &value, &config))
                return config;
            if (!toInt(value, &config.logMaxFiles, 1, 100, QStringLiteral("--log-max-files"),
                       &config))
                return config;
        } else {
            config.error = QStringLiteral("未知参数：%1（用 --help 查看用法）").arg(arg);
            return config;
        }
    }

    if (config.deadTimeoutMs <= config.heartbeatMs) {
        config.deadTimeoutMs = config.heartbeatMs * 3;
    }
    return config;
}

QString cloudHelpText()
{
    return QStringLiteral(
        "FileServerCloud —— 云端中转与离线暂存服务\n"
        "\n"
        "用法：FileServerCloud [选项]\n"
        "\n"
        "服务参数：\n"
        "  --data-dir <目录>            数据目录（中继凭据 + 暂存文件），默认 cloud-data\n"
        "  --listen <地址>              监听地址，默认 0.0.0.0\n"
        "  --tunnel-port <端口>         中继隧道端口，默认 9700\n"
        "  --spool-port <端口>          暂存/指标端口，默认 9701；0 表示关闭暂存与指标\n"
        "  --admin-port <端口>          管理端口（仅 127.0.0.1），默认 0（不监听）\n"
        "  --presence                   向中转端点广播彼此上下线（默认关闭，纯中继无需）\n"
        "  --cert <PEM> --key <PEM>     启用 TLS 1.2+ 的证书链与私钥\n"
        "  --ca <PEM>                   要求节点出示客户端证书时的 CA\n"
        "  --allow-plaintext            无证书时允许明文监听（仅本机测试）\n"
        "  --allow-all                  ACL 全通（默认需显式配置节点互通规则）\n"
        "  --max-spool-bytes <大小>     全局暂存配额，支持 KB/MB/GB，0 表示不限\n"
        "  --max-spool-per-node <大小>  单目标节点暂存配额，0 表示不限\n"
        "  --spool-ttl-hours <小时>     暂存对象存活时间，默认 168\n"
        "  --heartbeat <毫秒>           心跳间隔，默认 15000\n"
        "  --dead-timeout <毫秒>        连接判死时间，默认 45000\n"
        "  --max-channels <数量>        单节点并发通道上限，默认 16\n"
        "  --max-connections <数量>     隧道连接总数上限，默认 512\n"
        "\n"
        "MQTT 状态通道接入（默认关闭；云端只做接入与转发）：\n"
        "  --mqtt-port <端口>           MQTT 接入端口，默认 0（不监听）\n"
        "  --mqtt-heartbeat <秒>        心跳超时阈值，默认 30（超时即断开并清理会话）\n"
        "  --mqtt-sweep <毫秒>          心跳巡检间隔，默认 2000\n"
        "  --mqtt-max-payload <大小>    单条消息负荷上限，默认 65536（支持 KB/MB）\n"
        "  --mqtt-max-clients <数量>    并发客户端上限，默认 256\n"
        "  --mqtt-user/--mqtt-password  接入用户名与密码（都不给则允许匿名）\n"
        "\n"
        "中继凭据与 ACL 管理（执行后退出；云端只做转发，不参与节点业务）：\n"
        "  --add-node <SN> [--name <显示名>]   登记节点并打印一次性令牌\n"
        "  --rotate-node <SN>                  轮换节点令牌并打印新令牌\n"
        "  --remove-node <SN>                  删除节点及其暂存对象\n"
        "  --node <SN> [--enable|--disable]    启用/停用节点\n"
        "  --list-nodes                        打印节点清单（JSON）\n"
        "  --set-acl <from:to:op[,op]>         设置互通规则，from/to 支持 *\n"
        "  --list-acl                          打印 ACL 规则（JSON）\n"
        "\n"
        "日志：--verbose  --log-json  --log-file <路径>  --log-max-size <大小>  "
        "--log-max-files <数量>\n"
        "其它：--help  --version\n");
}
