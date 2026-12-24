#include "clioptions.h"

#include <QCommandLineOption>
#include <QCommandLineParser>
#include <QDir>
#include <QFile>
#include <QFileInfo>

#include "protocol.h"
#include "cloudprotocol.h"

namespace {

bool parsePort(const QString &text, quint16 *port)
{
    bool ok = false;
    const int value = text.toInt(&ok);
    if (!ok || value < 0 || value > 65535)
        return false;
    *port = static_cast<quint16>(value);
    return true;
}

bool parseRange(const QString &text, int min, int max, int *value)
{
    bool ok = false;
    const int parsed = text.toInt(&ok);
    if (!ok || parsed < min || parsed > max)
        return false;
    *value = parsed;
    return true;
}

bool parseByteCount(const QString &text, qint64 *value)
{
    bool ok = false;
    const qint64 parsed = text.trimmed().toLongLong(&ok);
    if (!ok || parsed < 0)
        return false;
    *value = parsed;
    return true;
}

/** 读取 FTP 清单文件：每行一个 spec，# 开头为注释，空行忽略 */
bool readSpecList(const QString &path, QStringList *specs, QString *error)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        *error = QStringLiteral("无法读取 FTP 清单文件 %1：%2").arg(path, file.errorString());
        return false;
    }

    while (!file.atEnd()) {
        QString line = QString::fromUtf8(file.readLine()).trimmed();
        if (line.startsWith(QChar(0xFEFF)))
            line.remove(0, 1);
        if (line.isEmpty() || line.startsWith(QLatin1Char('#')))
            continue;
        specs->append(line);
    }
    return true;
}

bool parseDirRateSpec(const QString &spec, DirRateRule *rule, QString *error)
{
    const int eq = spec.lastIndexOf(QLatin1Char('='));
    if (eq <= 0 || eq == spec.size() - 1) {
        *error = QStringLiteral("--limit-rate-dir 需要 <dir>=<bytes> 形式：%1").arg(spec);
        return false;
    }

    const QString dir = normalizeRelPath(spec.left(eq).trimmed());
    if (dir != QLatin1String(".")
        && (QDir::isAbsolutePath(dir) || dir == QLatin1String("..")
            || dir.startsWith(QLatin1String("../")) || dir.contains(QLatin1String("/../"))
            || dir.endsWith(QLatin1String("/..")))) {
        *error = QStringLiteral("--limit-rate-dir 必须是相对同步根的目录：%1").arg(spec);
        return false;
    }

    bool ok = false;
    const qint64 rate = spec.mid(eq + 1).trimmed().toLongLong(&ok);
    if (!ok || rate <= 0) {
        *error = QStringLiteral("--limit-rate-dir 的速率必须为正整数（字节/秒）：%1").arg(spec);
        return false;
    }

    rule->relPath = dir;
    rule->rate = rate;
    return true;
}

CliResult fail(CliResult *result, const QString &message)
{
    result->status = CliStatus::Error;
    result->error = message;
    return *result;
}

} // namespace

CliResult parseCliOptions(const QStringList &arguments)
{
    CliResult result;

    QCommandLineParser parser;
    parser.setApplicationDescription(
        QStringLiteral("无 UI 文件服务器：线程池承载并发传输，同一进程同时接收推送与提供拉取"));

    parser.addHelpOption();
    parser.addVersionOption();
    parser.addOptions({
        QCommandLineOption(QStringLiteral("watchdog-timeout-ms"),
                           QStringLiteral("软件看门狗超时（毫秒，0 关闭；默认 30000）"),
                           QStringLiteral("ms"), QStringLiteral("30000")),
        QCommandLineOption(QStringLiteral("watchdog-heartbeat-ms"),
                           QStringLiteral("软件看门狗心跳间隔（毫秒；默认 1000）"),
                           QStringLiteral("ms"), QStringLiteral("1000")),
        QCommandLineOption(QStringLiteral("watchdog-dump"),
                           QStringLiteral("软件看门狗诊断文件（默认输出到 stderr）"),
                           QStringLiteral("path")),
        QCommandLineOption(QStringLiteral("watchdog-self-test-ms"),
                           QStringLiteral("阻塞事件循环以验证看门狗（毫秒，预期以 70 退出）"),
                           QStringLiteral("ms"), QStringLiteral("0")),
    });

    const QCommandLineOption listenPortOpt(
        QStringLiteral("listen-port"), QStringLiteral("监听端口（0 表示不监听）"),
        QStringLiteral("port"), QStringLiteral("9600"));
    const QCommandLineOption listenAddressOpt(
        QStringLiteral("listen-address"), QStringLiteral("监听绑定地址（0.0.0.0 表示全部）"),
        QStringLiteral("address"), QStringLiteral("0.0.0.0"));
    const QCommandLineOption httpPortOpt(
        QStringLiteral("http-port"),
        QStringLiteral("浏览器访问端口（0 表示关闭网页版；默认 9601）"),
        QStringLiteral("port"), QStringLiteral("9601"));
    const QCommandLineOption discoveryPortOpt(
        QStringLiteral("discovery-port"),
        QStringLiteral("终端自动发现的 UDP 端口（0 表示关闭发现；默认 9610）"),
        QStringLiteral("port"), QStringLiteral("9610"));
    const QCommandLineOption nodeNameOpt(
        QStringLiteral("node-name"), QStringLiteral("终端发现里显示的节点名（默认取主机名）"),
        QStringLiteral("name"));
    const QCommandLineOption peerOpt(
        QStringLiteral("peer"),
        QStringLiteral("种子节点 host 或 host:discoveryPort，可重复（用于跨网段发现）"),
        QStringLiteral("host[:port]"));
    const QCommandLineOption storeDirOpt(
        QStringLiteral("store-dir"), QStringLiteral("对外/接收文件的根目录"),
        QStringLiteral("dir"), QDir::currentPath());
    const QCommandLineOption anyPathOpt(
        QStringLiteral("allow-any-path"),
        QStringLiteral("允许远端使用绝对路径（默认仅限 store-dir 内的相对路径）"));
    const QCommandLineOption timeoutOpt(
        QStringLiteral("timeout"), QStringLiteral("连接/空闲超时（秒，1~3600）"),
        QStringLiteral("sec"), QStringLiteral("30"));
    const QCommandLineOption chunkOpt(
        QStringLiteral("chunk"), QStringLiteral("数据帧负载大小（字节，1024~4194304）"),
        QStringLiteral("bytes"), QStringLiteral("65536"));
    const QCommandLineOption authKeyOpt(
        QStringLiteral("auth-key"),
        QStringLiteral("共享密钥：启用 HMAC-SHA256 握手鉴权（服务端要求、客户端提供）"),
        QStringLiteral("key"));
    const QCommandLineOption maxThreadsOpt(
        QStringLiteral("max-threads"), QStringLiteral("工作线程总上限（1~256）"),
        QStringLiteral("n"), QStringLiteral("20"));
    const QCommandLineOption maxInboundOpt(
        QStringLiteral("max-inbound"), QStringLiteral("入站会话并发上限（1~256）"),
        QStringLiteral("n"));
    const QCommandLineOption maxOutboundOpt(
        QStringLiteral("max-outbound"), QStringLiteral("出站任务并发上限（1~256）"),
        QStringLiteral("n"));
    const QCommandLineOption drainOpt(
        QStringLiteral("drain"), QStringLiteral("停止时等待在途会话收尾的最长秒数（0~300）"),
        QStringLiteral("sec"), QStringLiteral("10"));
    const QCommandLineOption limitRateOpt(
        QStringLiteral("limit-rate"),
        QStringLiteral("进程级全局带宽上限（字节/秒，0 表示不限速）"),
        QStringLiteral("bytes"), QStringLiteral("0"));
    const QCommandLineOption quotaOpt(
        QStringLiteral("quota"),
        QStringLiteral("store-dir 容量上限（字节，0 表示不限制；仅约束接收写入）"),
        QStringLiteral("bytes"), QStringLiteral("0"));
    const QCommandLineOption limitRateTaskOpt(
        QStringLiteral("limit-rate-task"),
        QStringLiteral("单连接/单任务带宽上限（字节/秒，0 表示不限制）"),
        QStringLiteral("bytes"), QStringLiteral("0"));
    const QCommandLineOption limitRateDirOpt(
        QStringLiteral("limit-rate-dir"),
        QStringLiteral("目录限速，可重复：<dir>=<bytes>（dir 为相对同步根的目录，'.' 表示同步根；"
                       "目录下并发连接共享该上限）"),
        QStringLiteral("dir=bytes"));
    const QCommandLineOption quotaDirOpt(
        QStringLiteral("quota-dir"),
        QStringLiteral("目录配额，可重复：<dir>=<bytes>（dir 为 store-dir 内相对路径）"),
        QStringLiteral("dir=bytes"));
    const QCommandLineOption quotaRefreshOpt(
        QStringLiteral("quota-refresh"),
        QStringLiteral("配额周期校准间隔（秒，0~3600；0 表示关闭）"),
        QStringLiteral("sec"), QStringLiteral("60"));
    const QCommandLineOption lockStaleOpt(
        QStringLiteral("lock-stale"),
        QStringLiteral("跨进程文件锁的过期判定秒数（0~3600；0 表示不自动接管）"),
        QStringLiteral("sec"), QStringLiteral("30"));
    const QCommandLineOption noIpcLockOpt(
        QStringLiteral("no-ipc-lock"),
        QStringLiteral("禁用跨进程文件锁（仅进程内互斥；多实例共享 store-dir 时不安全）"));
    const QCommandLineOption verboseOpt(QStringLiteral("verbose"),
                                        QStringLiteral("输出协议级调试日志"));
    const QCommandLineOption logJsonOpt(
        QStringLiteral("log-json"),
        QStringLiteral("日志改为每行一个 JSON 对象（NDJSON），便于集中采集"));
    const QCommandLineOption logFileOpt(
        QStringLiteral("log-file"),
        QStringLiteral("把日志追加写入指定文件（同时关闭控制台输出与进度行）"),
        QStringLiteral("path"));
    const QCommandLineOption logMaxSizeOpt(
        QStringLiteral("log-max-size"),
        QStringLiteral("单个日志文件上限（字节），达到后轮转；0 表示不轮转（需 --log-file）"),
        QStringLiteral("bytes"), QStringLiteral("0"));
    const QCommandLineOption logMaxFilesOpt(
        QStringLiteral("log-max-files"),
        QStringLiteral("轮转保留的文件份数（含当前文件，1~1000）"),
        QStringLiteral("n"), QStringLiteral("5"));
    const QCommandLineOption logFieldsOpt(
        QStringLiteral("log-fields"),
        QStringLiteral("JSON 事件字段白名单（逗号分隔），未列出的业务字段被裁掉"),
        QStringLiteral("list"));
    const QCommandLineOption hostOpt(QStringLiteral("host"),
                                     QStringLiteral("出站目标地址（IP 或主机名）"),
                                     QStringLiteral("host"));
    const QCommandLineOption targetPortOpt(QStringLiteral("port"),
                                           QStringLiteral("出站目标端口（1~65535）"),
                                           QStringLiteral("port"), QStringLiteral("9600"));
    const QCommandLineOption sendOpt(
        QStringLiteral("send"),
        QStringLiteral("推送任务，可重复：<local>[=<remote>]；remote 缺省为源文件名"),
        QStringLiteral("local[=remote]"));
    const QCommandLineOption pullOpt(
        QStringLiteral("pull"),
        QStringLiteral("拉取任务，可重复：<remote>[=<local>]；local 缺省为当前目录下的远端文件名"),
        QStringLiteral("remote[=local]"));
    const QCommandLineOption sendDirOpt(
        QStringLiteral("send-dir"),
        QStringLiteral("目录推送，可重复且递归：<localDir>[=<remoteDir>]；remoteDir 缺省为目录名"),
        QStringLiteral("local[=remote]"));
    const QCommandLineOption pullDirOpt(
        QStringLiteral("pull-dir"),
        QStringLiteral("目录拉取，可重复且递归：<remoteDir>[=<localDir>]；localDir 缺省为目录名"),
        QStringLiteral("remote[=local]"));
    const QCommandLineOption opOpt(QStringLiteral("op"),
                                   QStringLiteral("单任务兼容模式：send 或 pull"),
                                   QStringLiteral("send|pull"));
    const QCommandLineOption sourceOpt(QStringLiteral("source"),
                                       QStringLiteral("--op send 时的本地源文件"),
                                       QStringLiteral("path"));
    const QCommandLineOption remoteOpt(QStringLiteral("remote"),
                                       QStringLiteral("--op pull 时的远端路径"),
                                       QStringLiteral("path"));
    const QCommandLineOption destOpt(QStringLiteral("dest"),
                                     QStringLiteral("--op 模式的目标路径"),
                                     QStringLiteral("path"));
    const QCommandLineOption protoOpt(QStringLiteral("proto"),
                                      QStringLiteral("出站协议版本：1、2 或 3（3=块级续传）"),
                                      QStringLiteral("1|2|3"), QStringLiteral("3"));
    const QCommandLineOption parallelOpt(
        QStringLiteral("parallel-blocks"),
        QStringLiteral("块级多段并行段数（1~64，默认 1=串行；需 --proto 3）"),
        QStringLiteral("n"), QStringLiteral("1"));
    const QCommandLineOption retriesOpt(QStringLiteral("retries"),
                                        QStringLiteral("出站失败重试次数（0~10）"),
                                        QStringLiteral("n"), QStringLiteral("3"));
    const QCommandLineOption noResumeOpt(QStringLiteral("no-resume"),
                                         QStringLiteral("忽略 .part，从 0 开始"));
    const QCommandLineOption overwriteOpt(QStringLiteral("overwrite"),
                                          QStringLiteral("允许覆盖已存在的最终文件"));
    const QCommandLineOption excludeOpt(
        QStringLiteral("exclude"),
        QStringLiteral("目录同步排除规则，可重复：glob 作用于相对路径（'*' 不跨目录，'**' 跨目录）"),
        QStringLiteral("glob"));
    const QCommandLineOption includeOpt(
        QStringLiteral("include"),
        QStringLiteral("目录同步包含规则，可重复：非空时仅同步命中项，排除规则优先"),
        QStringLiteral("glob"));
    const QCommandLineOption followLinksOpt(
        QStringLiteral("follow-links"),
        QStringLiteral("目录扫描/清单跟随符号链接（默认跳过符号链接）"));
    const QCommandLineOption syncHashOpt(
        QStringLiteral("sync-hash"),
        QStringLiteral("增量判定改用 SHA-256（比 size+mtime 更严格；用于 --pull-dir，"
                       "或配合 --send-dir --remote-check）"));
    const QCommandLineOption remoteCheckOpt(
        QStringLiteral("remote-check"),
        QStringLiteral("send-dir 推送前先取远端清单，按 size+mtime（--sync-hash 时按 SHA-256）"
                       "跳过已是最新的文件（--overwrite 时强制全部推送）"));
    const QCommandLineOption deleteExtrasOpt(
        QStringLiteral("delete"),
        QStringLiteral("镜像删除多余文件：--pull-dir 删除本地多余文件；"
                       "--send-dir 需配合 --remote-check 删除远端多余文件（谨慎，不可恢复）"));
    const QCommandLineOption dryRunOpt(
        QStringLiteral("dry-run"),
        QStringLiteral("预览镜像删除：配合 --delete 时只输出待删清单（[DELETE_PLAN]），"
                       "不实际删除；文件传输照常"));
    const QCommandLineOption failFastOpt(QStringLiteral("fail-fast"),
                                         QStringLiteral("任一任务失败后不再启动排队任务"));
    const QCommandLineOption dirParallelOpt(
        QStringLiteral("dir-parallel"),
        QStringLiteral("单个目录任务内并发传输的文件数（1~16，默认 1=顺序）"),
        QStringLiteral("n"), QStringLiteral("1"));
    const QCommandLineOption orderByOpt(
        QStringLiteral("order-by"),
        QStringLiteral("目录任务内文件传输顺序：name（默认）/size/mtime"),
        QStringLiteral("key"), QStringLiteral("name"));
    const QCommandLineOption orderDescOpt(
        QStringLiteral("order-desc"), QStringLiteral("按 --order-by 降序排列（默认升序）"));
    const QCommandLineOption ftpHostOpt(
        QStringLiteral("ftp-host"), QStringLiteral("FTP 服务器地址（存在 --ftp-* 任务时必填）"),
        QStringLiteral("host"));
    const QCommandLineOption ftpPortOpt(
        QStringLiteral("ftp-port"), QStringLiteral("FTP 控制端口（1~65535）"),
        QStringLiteral("port"), QStringLiteral("21"));
    const QCommandLineOption ftpUserOpt(
        QStringLiteral("ftp-user"), QStringLiteral("FTP 登录用户名"),
        QStringLiteral("user"), QStringLiteral("anonymous"));
    const QCommandLineOption ftpPasswordOpt(
        QStringLiteral("ftp-password"), QStringLiteral("FTP 登录密码（默认随用户名）"),
        QStringLiteral("password"));
    const QCommandLineOption ftpTimeoutOpt(
        QStringLiteral("ftp-timeout"), QStringLiteral("FTP 连接/空闲超时（秒，1~3600）"),
        QStringLiteral("sec"), QStringLiteral("30"));
    const QCommandLineOption ftpUploadOpt(
        QStringLiteral("ftp-upload"),
        QStringLiteral("FTP 上传，可重复：<local>[=<remote>]；remote 缺省为源文件名"),
        QStringLiteral("local[=remote]"));
    const QCommandLineOption ftpDownloadOpt(
        QStringLiteral("ftp-download"),
        QStringLiteral("FTP 下载，可重复：<remote>[=<local>]；local 缺省为当前目录下的远端文件名"),
        QStringLiteral("remote[=local]"));
    const QCommandLineOption ftpUploadDirOpt(
        QStringLiteral("ftp-upload-dir"),
        QStringLiteral("FTP 目录递归上传，可重复：<localDir>[=<remoteDir>]；remoteDir 缺省为目录名"),
        QStringLiteral("local[=remote]"));
    const QCommandLineOption ftpDownloadDirOpt(
        QStringLiteral("ftp-download-dir"),
        QStringLiteral("FTP 目录递归下载，可重复：<remoteDir>[=<localDir>]；localDir 缺省为目录名"),
        QStringLiteral("remote[=local]"));
    const QCommandLineOption ftpUploadListOpt(
        QStringLiteral("ftp-upload-list"),
        QStringLiteral("FTP 上传清单文件，可重复：每行一个 <local>[=<remote>]（# 注释与空行忽略）"),
        QStringLiteral("file"));
    const QCommandLineOption ftpDownloadListOpt(
        QStringLiteral("ftp-download-list"),
        QStringLiteral("FTP 下载清单文件，可重复：每行一个 <remote>[=<local>]（# 注释与空行忽略）"),
        QStringLiteral("file"));
    const QCommandLineOption ftpUploadResumeOpt(
        QStringLiteral("ftp-upload-resume"),
        QStringLiteral("允许 FTP 上传从远端已有长度续传（REST+STOR；假设残片是同源前缀）"));
    const QCommandLineOption ftpTlsOpt(
        QStringLiteral("ftp-tls"),
        QStringLiteral("显式 FTPS：连接后 AUTH TLS 升级控制连接（数据连接同样加密）"));
    const QCommandLineOption ftpTlsImplicitOpt(
        QStringLiteral("ftp-tls-implicit"),
        QStringLiteral("隐式 FTPS：连接即 TLS；未显式指定 --ftp-port 时默认 990"));
    const QCommandLineOption ftpTlsInsecureOpt(
        QStringLiteral("ftp-tls-insecure"),
        QStringLiteral("跳过 FTPS 证书链与主机名校验（仅自签/测试场景）"));
    const QCommandLineOption ftpCaOpt(
        QStringLiteral("ftp-ca"),
        QStringLiteral("FTPS 追加信任的 CA 证书（PEM 文件）"),
        QStringLiteral("file"));
    const QCommandLineOption ftpActiveOpt(
        QStringLiteral("ftp-active"),
        QStringLiteral("FTP 主动模式数据连接（PORT，IPv6 用 EPRT）；仅支持明文"));
    const QCommandLineOption ftpDeleteOpt(
        QStringLiteral("ftp-delete"),
        QStringLiteral("FTP 目录任务镜像删除多余文件并清理空目录（谨慎，不可恢复）"));
    const QCommandLineOption installAutostartOpt(
        QStringLiteral("install-autostart"),
        QStringLiteral("注册开机后台自启动并立即启动（Windows 服务 / Linux systemd 单元）"));
    const QCommandLineOption uninstallAutostartOpt(
        QStringLiteral("uninstall-autostart"),
        QStringLiteral("卸载开机自启动（停止并删除服务/单元）"));
    const QCommandLineOption autostartStatusOpt(
        QStringLiteral("autostart-status"),
        QStringLiteral("查询自启动是否安装、服务是否在运行，然后退出"));
    const QCommandLineOption autostartOpt(
        QStringLiteral("autostart"),
        QStringLiteral("一条命令开关自启动：on 注册并启动、off 停止并卸载、status 查询"),
        QStringLiteral("on|off|status"));
    const QCommandLineOption serviceNameOpt(
        QStringLiteral("service-name"),
        QStringLiteral("自启动服务名 / systemd 单元名（默认 FileServer）"),
        QStringLiteral("name"), QStringLiteral("FileServer"));
    const QCommandLineOption serviceRunOpt(
        QStringLiteral("service-run"),
        QStringLiteral("内部使用：由 Windows 服务管理器拉起时进入服务宿主模式"));

    // 云端中转（P25）
    const QCommandLineOption cloudUrlOpt(
        QStringLiteral("cloud-url"),
        QStringLiteral("云端中转入口：fstls://host:9700（TLS）或 fs://host:9700（明文，仅测试）"),
        QStringLiteral("url"));
    const QCommandLineOption cloudSpoolUrlOpt(
        QStringLiteral("cloud-spool-url"),
        QStringLiteral("云端暂存 REST 入口（默认取 --cloud-url 的端口 +1）"),
        QStringLiteral("url"));
    const QCommandLineOption cloudTokenOpt(
        QStringLiteral("cloud-token"),
        QStringLiteral("云平台为本节点签发的一次性令牌"),
        QStringLiteral("token"));
    const QCommandLineOption cloudTokenFileOpt(
        QStringLiteral("cloud-token-file"),
        QStringLiteral("从文件读取令牌（优先于 --cloud-token；适合放进 systemd 凭据）"),
        QStringLiteral("file"));
    const QCommandLineOption cloudModeOpt(
        QStringLiteral("cloud-mode"),
        QStringLiteral("中转策略：auto（默认，优先实时中转，目标离线走暂存）/ relay / spool"),
        QStringLiteral("auto|relay|spool"), QStringLiteral("auto"));
    const QCommandLineOption cloudCaOpt(
        QStringLiteral("cloud-ca"),
        QStringLiteral("云端 TLS 追加信任的 CA 证书（PEM 文件）"),
        QStringLiteral("file"));
    const QCommandLineOption cloudPinOpt(
        QStringLiteral("cloud-pin"),
        QStringLiteral("云端证书 SHA-256 指纹（十六进制，可含冒号），用于证书钉扎"),
        QStringLiteral("hex"));
    const QCommandLineOption cloudInsecureOpt(
        QStringLiteral("cloud-insecure"),
        QStringLiteral("跳过云端证书校验（仅自签/测试环境，生产禁用）"));
    const QCommandLineOption cloudRetryOpt(
        QStringLiteral("cloud-retry"),
        QStringLiteral("云端断线重连的最大退避次数（0 表示无限重连）"),
        QStringLiteral("n"), QStringLiteral("5"));
    const QCommandLineOption cloudConnectTimeoutOpt(
        QStringLiteral("cloud-connect-timeout"),
        QStringLiteral("云端建连与握手超时（秒，1~3600）"),
        QStringLiteral("sec"), QStringLiteral("10"));
    const QCommandLineOption cloudMaxChannelsOpt(
        QStringLiteral("cloud-max-channels"),
        QStringLiteral("本节点经云端并发的通道上限（1~64）"),
        QStringLiteral("n"), QStringLiteral("8"));
    const QCommandLineOption cloudSpoolDrainOpt(
        QStringLiteral("cloud-spool-drain"),
        QStringLiteral("暂存箱巡检间隔（秒，0 表示只在握手时拉取）"),
        QStringLiteral("sec"), QStringLiteral("60"));
    const QCommandLineOption distMqttMaxFileOpt(
        QStringLiteral("dist-mqtt-max-file"),
        QStringLiteral("MQTT 文件分发的单文件上限（字节，1 KiB~1 GiB）；超限文件自动改走云端暂存"),
        QStringLiteral("bytes"), QStringLiteral("33554432"));
    const QCommandLineOption toSnOpt(
        QStringLiteral("to-sn"),
        QStringLiteral("经云端中转的目标节点 SN（替代 --host/--port，与 --host 互斥）"),
        QStringLiteral("sn"));
    const QCommandLineOption cloudAllowSnOpt(
        QStringLiteral("cloud-allow-sn"),
        QStringLiteral("允许经云端向我发起通道的 SN，可重复；未设置表示不限制"),
        QStringLiteral("sn"));

    // 云连接：TCP 隧道专属配置
    const QCommandLineOption cloudTcpHostOpt(
        QStringLiteral("cloud-tcp-host"),
        QStringLiteral("云服务器 TCP 隧道主机（与 --cloud-url 等价，二者取其一）"),
        QStringLiteral("host"));
    const QCommandLineOption cloudTcpPortOpt(
        QStringLiteral("cloud-tcp-port"), QStringLiteral("云服务器 TCP 隧道端口（默认 9700）"),
        QStringLiteral("port"), QStringLiteral("9700"));
    const QCommandLineOption cloudTcpTlsOpt(
        QStringLiteral("cloud-tcp-tls"), QStringLiteral("TCP 隧道使用 TLS（默认开启）"));
    const QCommandLineOption cloudTcpPlainOpt(
        QStringLiteral("cloud-tcp-plain"), QStringLiteral("TCP 隧道使用明文（仅测试环境）"));
    const QCommandLineOption cloudHeartbeatOpt(
        QStringLiteral("cloud-heartbeat"), QStringLiteral("TCP 隧道心跳间隔（秒，1~3600）"),
        QStringLiteral("sec"), QStringLiteral("15"));

    // 云连接：MQTT 状态通道专属配置
    const QCommandLineOption cloudMqttHostOpt(
        QStringLiteral("cloud-mqtt-host"), QStringLiteral("MQTT 服务器主机（给出即启用状态通道）"),
        QStringLiteral("host"));
    const QCommandLineOption cloudMqttPortOpt(
        QStringLiteral("cloud-mqtt-port"), QStringLiteral("MQTT 服务器端口（默认 1883）"),
        QStringLiteral("port"), QStringLiteral("1883"));
    const QCommandLineOption cloudMqttTlsOpt(QStringLiteral("cloud-mqtt-tls"),
                                             QStringLiteral("MQTT 使用 TLS"));
    const QCommandLineOption cloudMqttCaOpt(
        QStringLiteral("cloud-mqtt-ca"), QStringLiteral("MQTT TLS 追加信任的 CA（PEM 文件）"),
        QStringLiteral("file"));
    const QCommandLineOption cloudMqttPinOpt(
        QStringLiteral("cloud-mqtt-pin"), QStringLiteral("MQTT 证书 SHA-256 指纹"),
        QStringLiteral("hex"));
    const QCommandLineOption cloudMqttInsecureOpt(
        QStringLiteral("cloud-mqtt-insecure"), QStringLiteral("跳过 MQTT 证书校验（仅测试）"));
    const QCommandLineOption cloudMqttUserOpt(
        QStringLiteral("cloud-mqtt-user"), QStringLiteral("MQTT 用户名"), QStringLiteral("user"));
    const QCommandLineOption cloudMqttPasswordOpt(
        QStringLiteral("cloud-mqtt-password"), QStringLiteral("MQTT 密码"),
        QStringLiteral("password"));
    const QCommandLineOption cloudMqttPasswordFileOpt(
        QStringLiteral("cloud-mqtt-password-file"),
        QStringLiteral("从文件读取 MQTT 密码（优先于 --cloud-mqtt-password）"),
        QStringLiteral("file"));
    const QCommandLineOption cloudMqttClientIdOpt(
        QStringLiteral("cloud-mqtt-client-id"), QStringLiteral("MQTT 客户端 ID（默认由 SN 派生）"),
        QStringLiteral("id"));
    const QCommandLineOption cloudMqttTopicPrefixOpt(
        QStringLiteral("cloud-mqtt-topic-prefix"), QStringLiteral("MQTT 主题前缀"),
        QStringLiteral("prefix"), QStringLiteral("fsrelay/nodes"));
    const QCommandLineOption cloudMqttQosOpt(
        QStringLiteral("cloud-mqtt-qos"), QStringLiteral("MQTT 服务质量 0 或 1"),
        QStringLiteral("0|1"), QStringLiteral("1"));
    const QCommandLineOption cloudMqttKeepAliveOpt(
        QStringLiteral("cloud-mqtt-keepalive"), QStringLiteral("MQTT 心跳间隔（秒，5~3600）"),
        QStringLiteral("sec"), QStringLiteral("30"));
    const QCommandLineOption cloudMqttConnectTimeoutOpt(
        QStringLiteral("cloud-mqtt-connect-timeout"),
        QStringLiteral("MQTT 建连超时（秒，1~300）"), QStringLiteral("sec"),
        QStringLiteral("10"));
    const QCommandLineOption cloudMqttPublishTimeoutOpt(
        QStringLiteral("cloud-mqtt-publish-timeout"),
        QStringLiteral("MQTT 发布超时（毫秒，500~120000）"), QStringLiteral("ms"),
        QStringLiteral("5000"));
    const QCommandLineOption cloudMqttReconnectMaxOpt(
        QStringLiteral("cloud-mqtt-reconnect-max"),
        QStringLiteral("MQTT 最大重连退避（毫秒，1000~600000）"), QStringLiteral("ms"),
        QStringLiteral("30000"));
    const QCommandLineOption cloudMqttStatusIntervalOpt(
        QStringLiteral("cloud-mqtt-status-interval"),
        QStringLiteral("MQTT 状态上报间隔（秒，5~3600）"), QStringLiteral("sec"),
        QStringLiteral("30"));
    const QCommandLineOption cloudMqttNoCleanSessionOpt(
        QStringLiteral("cloud-mqtt-no-clean-session"),
        QStringLiteral("MQTT 使用持久会话（默认 clean session）"));
    const QCommandLineOption cloudMqttHeartbeatOpt(
        QStringLiteral("cloud-mqtt-heartbeat"),
        QStringLiteral("MQTT 心跳间隔（秒，5~3600，默认 30；等价于 keepalive）"),
        QStringLiteral("sec"));
    const QCommandLineOption cloudMqttMaxPayloadOpt(
        QStringLiteral("cloud-mqtt-max-payload"),
        QStringLiteral("单条 MQTT 消息 payload 上限（字节，256~16777216，默认 65536）"),
        QStringLiteral("bytes"));
    const QCommandLineOption cloudMqttMinIntervalOpt(
        QStringLiteral("cloud-mqtt-min-interval"),
        QStringLiteral("MQTT 两次发送的最小间隔（毫秒，0~60000，默认 200）"),
        QStringLiteral("ms"));
    const QCommandLineOption drogonWebPortOpt(
        QStringLiteral("drogon-web-port"),
        QStringLiteral("P4 Drogon 并行 Web 端口（0=不启用，默认 0）"), QStringLiteral("port"),
        QStringLiteral("0"));
    const QCommandLineOption drogonWebHostOpt(
        QStringLiteral("drogon-web-host"),
        QStringLiteral("P4 Drogon 并行 Web 监听地址（默认 0.0.0.0）"), QStringLiteral("host"),
        QStringLiteral("0.0.0.0"));
    const QCommandLineOption cloudMqttMaxQueueOpt(
        QStringLiteral("cloud-mqtt-max-queue"),
        QStringLiteral("MQTT 限流缓存队列上限（条，1~10000，默认 64）"),
        QStringLiteral("count"));

    parser.addOptions({listenPortOpt, listenAddressOpt, httpPortOpt, discoveryPortOpt,
                       nodeNameOpt, peerOpt, storeDirOpt, anyPathOpt, timeoutOpt,
                       chunkOpt, authKeyOpt, maxThreadsOpt, maxInboundOpt, maxOutboundOpt,
                       drainOpt, limitRateOpt, quotaOpt, limitRateTaskOpt, limitRateDirOpt,
                       quotaDirOpt,
                       quotaRefreshOpt, lockStaleOpt, noIpcLockOpt, verboseOpt, logJsonOpt,
                       logFileOpt, logMaxSizeOpt,
                       logMaxFilesOpt, logFieldsOpt, hostOpt, targetPortOpt,
                       sendOpt, pullOpt, sendDirOpt, pullDirOpt, opOpt, sourceOpt, remoteOpt,
                       destOpt, protoOpt, parallelOpt, retriesOpt, noResumeOpt, overwriteOpt,
                       excludeOpt, includeOpt, followLinksOpt, syncHashOpt, remoteCheckOpt,
                       deleteExtrasOpt, dryRunOpt, failFastOpt, dirParallelOpt, orderByOpt,
                       orderDescOpt, ftpHostOpt, ftpPortOpt, ftpUserOpt, ftpPasswordOpt,
                       ftpTimeoutOpt, ftpUploadOpt, ftpDownloadOpt, ftpUploadDirOpt,
                       ftpDownloadDirOpt, ftpUploadListOpt, ftpDownloadListOpt,
                       ftpUploadResumeOpt, ftpTlsOpt, ftpTlsImplicitOpt, ftpTlsInsecureOpt,
                       ftpCaOpt, ftpActiveOpt, ftpDeleteOpt, installAutostartOpt,
                       uninstallAutostartOpt, autostartStatusOpt, autostartOpt, serviceNameOpt,
                       serviceRunOpt, cloudUrlOpt, cloudSpoolUrlOpt, cloudTokenOpt,
                       cloudTokenFileOpt, cloudModeOpt, cloudCaOpt, cloudPinOpt, cloudInsecureOpt,
                       cloudRetryOpt, cloudConnectTimeoutOpt, cloudMaxChannelsOpt,
                       cloudSpoolDrainOpt, toSnOpt, cloudAllowSnOpt,
                       distMqttMaxFileOpt,
                       cloudTcpHostOpt, cloudTcpPortOpt, cloudTcpTlsOpt, cloudTcpPlainOpt,
                       cloudHeartbeatOpt, cloudMqttHostOpt, cloudMqttPortOpt, cloudMqttTlsOpt,
                       cloudMqttCaOpt, cloudMqttPinOpt, cloudMqttInsecureOpt, cloudMqttUserOpt,
                       cloudMqttPasswordOpt, cloudMqttPasswordFileOpt, cloudMqttClientIdOpt,
                       cloudMqttTopicPrefixOpt, cloudMqttQosOpt, cloudMqttKeepAliveOpt,
                       cloudMqttConnectTimeoutOpt, cloudMqttPublishTimeoutOpt,
                       cloudMqttReconnectMaxOpt, cloudMqttStatusIntervalOpt,
                       cloudMqttNoCleanSessionOpt, cloudMqttHeartbeatOpt,
                       cloudMqttMaxPayloadOpt, cloudMqttMinIntervalOpt,
                       cloudMqttMaxQueueOpt, drogonWebPortOpt, drogonWebHostOpt});

    if (!parser.parse(arguments)) {
        result.status = CliStatus::Error;
        result.error = parser.errorText();
        result.helpText = parser.helpText();
        return result;
    }
    if (parser.isSet(QStringLiteral("help"))) {
        result.status = CliStatus::Help;
        result.helpText = parser.helpText();
        return result;
    }
    if (parser.isSet(QStringLiteral("version"))) {
        result.status = CliStatus::Version;
        return result;
    }

    CliOptions &opts = result.options;

    bool drogonPortOk = false;
    const int drogonPortValue = parser.value(QStringLiteral("drogon-web-port")).toInt(&drogonPortOk);
    if (drogonPortOk && drogonPortValue >= 0 && drogonPortValue <= 65535)
        opts.drogonWebPort = static_cast<quint16>(drogonPortValue);
    opts.drogonWebHost = parser.value(QStringLiteral("drogon-web-host"));

    opts.watchdogTimeoutMs = parser.value(QStringLiteral("watchdog-timeout-ms")).toInt();
    opts.watchdogHeartbeatMs = parser.value(QStringLiteral("watchdog-heartbeat-ms")).toInt();
    opts.watchdogDump = parser.value(QStringLiteral("watchdog-dump"));
    opts.watchdogSelfTestMs = parser.value(QStringLiteral("watchdog-self-test-ms")).toInt();

    opts.installAutostart = parser.isSet(installAutostartOpt);
    opts.uninstallAutostart = parser.isSet(uninstallAutostartOpt);
    opts.autostartStatus = parser.isSet(autostartStatusOpt);
    // --autostart on|off|status：等价于上面三个开关，便于脚本与文档里只记一个命令
    opts.autostartMode = parser.value(autostartOpt).trimmed().toLower();
    if (parser.isSet(autostartOpt)) {
        if (opts.autostartMode == QLatin1String("on")
            || opts.autostartMode == QLatin1String("enable")) {
            opts.installAutostart = true;
        } else if (opts.autostartMode == QLatin1String("off")
                   || opts.autostartMode == QLatin1String("disable")) {
            opts.uninstallAutostart = true;
        } else if (opts.autostartMode == QLatin1String("status")) {
            opts.autostartStatus = true;
        } else {
            return fail(&result, QStringLiteral("--autostart 取值非法：%1（可选 on / off / status）")
                                     .arg(opts.autostartMode));
        }
    }
    opts.serviceRun = parser.isSet(serviceRunOpt);
    opts.serviceName = parser.value(serviceNameOpt).trimmed();
    if (opts.serviceName.isEmpty())
        return fail(&result, QStringLiteral("--service-name 不能为空"));
    const int autostartCommands = (opts.installAutostart ? 1 : 0)
                                  + (opts.uninstallAutostart ? 1 : 0)
                                  + (opts.autostartStatus ? 1 : 0);
    if (autostartCommands > 1)
        return fail(&result,
                    QStringLiteral("--install-autostart / --uninstall-autostart / "
                                   "--autostart-status / --autostart 只能使用其中一个"));

    if (!parsePort(parser.value(listenPortOpt), &opts.listenPort))
        return fail(&result, QStringLiteral("--listen-port 取值非法：%1")
                                 .arg(parser.value(listenPortOpt)));
    opts.listenEnabled = opts.listenPort != 0;
    if (!parsePort(parser.value(httpPortOpt), &opts.httpPort))
        return fail(&result, QStringLiteral("--http-port 取值非法：%1")
                                 .arg(parser.value(httpPortOpt)));
    if (!parsePort(parser.value(discoveryPortOpt), &opts.discoveryPort))
        return fail(&result, QStringLiteral("--discovery-port 取值非法：%1")
                                 .arg(parser.value(discoveryPortOpt)));
    opts.nodeName = parser.value(nodeNameOpt).trimmed();
    for (const QString &peer : parser.values(peerOpt)) {
        const QString seed = peer.trimmed();
        if (!seed.isEmpty() && !opts.peers.contains(seed))
            opts.peers.append(seed);
    }
    opts.listenAddress = parser.value(listenAddressOpt).trimmed();
    if (opts.listenAddress.isEmpty())
        opts.listenAddress = QStringLiteral("0.0.0.0");

    opts.storeDir = QFileInfo(parser.value(storeDirOpt)).absoluteFilePath();
    opts.allowAnyPath = parser.isSet(anyPathOpt);
    opts.verbose = parser.isSet(verboseOpt);
    opts.logJson = parser.isSet(logJsonOpt);
    opts.logFile = parser.value(logFileOpt).trimmed();
    if (parser.isSet(logFileOpt) && opts.logFile.isEmpty())
        return fail(&result, QStringLiteral("--log-file 需要非空的文件路径"));

    if (!parseByteCount(parser.value(logMaxSizeOpt), &opts.logMaxSize))
        return fail(&result, QStringLiteral("--log-max-size 需要非负整数（字节）"));
    if (!parseRange(parser.value(logMaxFilesOpt), 1, 1000, &opts.logMaxFiles))
        return fail(&result, QStringLiteral("--log-max-files 取值范围为 1~1000"));
    if ((opts.logMaxSize > 0 || parser.isSet(logMaxFilesOpt)) && opts.logFile.isEmpty())
        return fail(&result,
                    QStringLiteral("--log-max-size/--log-max-files 需要与 --log-file 同时使用"));

    opts.logFields.clear();
    if (parser.isSet(logFieldsOpt)) {
        const QStringList parts = parser.value(logFieldsOpt).split(QLatin1Char(','));
        for (const QString &part : parts) {
            const QString name = part.trimmed();
            if (name.isEmpty())
                continue;
            bool valid = name.size() <= 32;
            for (const QChar ch : name) {
                if (!(ch.isLetterOrNumber() || ch == QLatin1Char('_'))) {
                    valid = false;
                    break;
                }
            }
            if (!valid)
                return fail(&result,
                            QStringLiteral("--log-fields 含非法字段名：%1").arg(name));
            opts.logFields.append(name.toLower());
        }
        if (opts.logFields.isEmpty())
            return fail(&result, QStringLiteral("--log-fields 不能为空列表"));
        if (!opts.logJson)
            return fail(&result, QStringLiteral("--log-fields 仅用于 --log-json 模式"));
    }

    if (!parseRange(parser.value(timeoutOpt), 1, 3600, &opts.timeoutSecs))
        return fail(&result, QStringLiteral("--timeout 取值非法：%1")
                                 .arg(parser.value(timeoutOpt)));
    if (!parseRange(parser.value(chunkOpt), 1024, 4 * 1024 * 1024, &opts.chunkSize))
        return fail(&result, QStringLiteral("--chunk 取值非法：%1")
                                 .arg(parser.value(chunkOpt)));
    opts.authKey = parser.value(authKeyOpt);
    if (parser.isSet(authKeyOpt) && opts.authKey.size() < 8)
        return fail(&result, QStringLiteral("--auth-key 至少 8 个字符"));
    if (!parseRange(parser.value(maxThreadsOpt), 1, 256, &opts.maxThreads))
        return fail(&result, QStringLiteral("--max-threads 取值非法：%1")
                                 .arg(parser.value(maxThreadsOpt)));
    if (!parseRange(parser.value(drainOpt), 0, 300, &opts.drainSecs))
        return fail(&result, QStringLiteral("--drain 取值非法：%1")
                                 .arg(parser.value(drainOpt)));
    if (!parseByteCount(parser.value(limitRateOpt), &opts.limitRate))
        return fail(&result, QStringLiteral("--limit-rate 取值非法：%1")
                                 .arg(parser.value(limitRateOpt)));
    if (!parseByteCount(parser.value(quotaOpt), &opts.quota))
        return fail(&result, QStringLiteral("--quota 取值非法：%1")
                                 .arg(parser.value(quotaOpt)));
    if (!parseByteCount(parser.value(limitRateTaskOpt), &opts.limitRateTask))
        return fail(&result, QStringLiteral("--limit-rate-task 取值非法：%1")
                                 .arg(parser.value(limitRateTaskOpt)));
    if (!parseRange(parser.value(quotaRefreshOpt), 0, 3600, &opts.quotaRefreshSecs))
        return fail(&result, QStringLiteral("--quota-refresh 取值非法：%1")
                                 .arg(parser.value(quotaRefreshOpt)));
    if (!parseRange(parser.value(lockStaleOpt), 0, 3600, &opts.lockStaleSecs))
        return fail(&result, QStringLiteral("--lock-stale 取值非法：%1")
                                 .arg(parser.value(lockStaleOpt)));
    opts.ipcLock = !parser.isSet(noIpcLockOpt);

    const QStringList quotaDirSpecs = parser.values(quotaDirOpt);
    for (const QString &spec : quotaDirSpecs) {
        QuotaRule rule;
        QString quotaDirError;
        if (!parseQuotaDirSpec(spec, &rule, &quotaDirError))
            return fail(&result, quotaDirError);
        opts.quotaDirs.append(rule);
    }

    const QStringList dirRateSpecs = parser.values(limitRateDirOpt);
    for (const QString &spec : dirRateSpecs) {
        DirRateRule rule;
        QString dirRateError;
        if (!parseDirRateSpec(spec, &rule, &dirRateError))
            return fail(&result, dirRateError);
        opts.dirRates.append(rule);
    }

    if (parser.isSet(maxInboundOpt)) {
        if (!parseRange(parser.value(maxInboundOpt), 1, 256, &opts.maxInbound))
            return fail(&result, QStringLiteral("--max-inbound 取值非法：%1")
                                     .arg(parser.value(maxInboundOpt)));
    } else {
        opts.maxInbound = qMax(1, (opts.maxThreads * 4 + 4) / 5);
        if (opts.maxInbound > opts.maxThreads)
            opts.maxInbound = opts.maxThreads;
    }

    if (parser.isSet(maxOutboundOpt)) {
        if (!parseRange(parser.value(maxOutboundOpt), 1, 256, &opts.maxOutbound))
            return fail(&result, QStringLiteral("--max-outbound 取值非法：%1")
                                     .arg(parser.value(maxOutboundOpt)));
    } else {
        opts.maxOutbound = opts.maxThreads - opts.maxInbound;
    }

    if (opts.maxInbound + opts.maxOutbound > opts.maxThreads)
        return fail(&result, QStringLiteral("线程预算超限：max-inbound(%1) + max-outbound(%2) "
                                            "> max-threads(%3)")
                                 .arg(opts.maxInbound)
                                 .arg(opts.maxOutbound)
                                 .arg(opts.maxThreads));

    opts.host = parser.value(hostOpt).trimmed();
    if (!parsePort(parser.value(targetPortOpt), &opts.targetPort) || opts.targetPort == 0)
        return fail(&result, QStringLiteral("--port 取值非法：%1")
                                 .arg(parser.value(targetPortOpt)));

    opts.sendSpecs = parser.values(sendOpt);
    opts.pullSpecs = parser.values(pullOpt);
    opts.sendDirSpecs = parser.values(sendDirOpt);
    opts.pullDirSpecs = parser.values(pullDirOpt);
    opts.op = parser.value(opOpt).trimmed().toLower();
    if (!opts.op.isEmpty() && opts.op != QLatin1String("send")
        && opts.op != QLatin1String("pull"))
        return fail(&result, QStringLiteral("--op 只能是 send 或 pull：%1").arg(opts.op));
    if (!opts.op.isEmpty()
        && (!opts.sendSpecs.isEmpty() || !opts.pullSpecs.isEmpty()
            || !opts.sendDirSpecs.isEmpty() || !opts.pullDirSpecs.isEmpty()))
        return fail(&result, QStringLiteral("--op 不能与 --send/--pull/--send-dir/--pull-dir 同时使用"));

    opts.sourcePath = parser.value(sourceOpt).trimmed();
    opts.remotePath = parser.value(remoteOpt).trimmed();
    opts.destPath = parser.value(destOpt).trimmed();

    // FTP 客户端（P22/P23）：与自有协议任务共用出站池，但只读取 --ftp-* 配置。
    opts.ftpHost = parser.value(ftpHostOpt).trimmed();
    opts.ftpUser = parser.value(ftpUserOpt).trimmed();
    if (parser.isSet(ftpUserOpt) && opts.ftpUser.isEmpty())
        return fail(&result, QStringLiteral("--ftp-user 不能为空"));
    if (!parser.isSet(ftpPasswordOpt)) {
        opts.ftpPassword = opts.ftpUser == QLatin1String("anonymous")
                               ? QStringLiteral("anonymous")
                               : QString();
    } else {
        opts.ftpPassword = parser.value(ftpPasswordOpt);
    }

    if (parser.isSet(ftpTlsOpt) && parser.isSet(ftpTlsImplicitOpt))
        return fail(&result,
                    QStringLiteral("--ftp-tls 与 --ftp-tls-implicit 只能使用其中一种"));
    opts.ftpTls = parser.isSet(ftpTlsImplicitOpt) ? 2 : (parser.isSet(ftpTlsOpt) ? 1 : 0);
    opts.ftpTlsInsecure = parser.isSet(ftpTlsInsecureOpt);
    opts.ftpCaFile = parser.value(ftpCaOpt).trimmed();
    if (parser.isSet(ftpCaOpt) && opts.ftpCaFile.isEmpty())
        return fail(&result, QStringLiteral("--ftp-ca 需要非空的 PEM 文件路径"));
    if (!opts.ftpCaFile.isEmpty() && !QFileInfo::exists(opts.ftpCaFile))
        return fail(&result, QStringLiteral("--ftp-ca 文件不存在：%1").arg(opts.ftpCaFile));
    if ((opts.ftpTlsInsecure || !opts.ftpCaFile.isEmpty()) && opts.ftpTls == 0)
        return fail(&result,
                    QStringLiteral("--ftp-tls-insecure/--ftp-ca 需要配合 --ftp-tls 或 --ftp-tls-implicit"));
    opts.ftpActive = parser.isSet(ftpActiveOpt);
    if (opts.ftpActive && opts.ftpTls != 0)
        return fail(&result,
                    QStringLiteral("--ftp-active 仅支持明文 FTP，不能与 --ftp-tls/--ftp-tls-implicit 同用"));

    // 隐式 FTPS 未显式指定端口时默认 990。
    const QString portText = parser.isSet(ftpPortOpt)
                                 ? parser.value(ftpPortOpt)
                                 : (opts.ftpTls == 2 ? QStringLiteral("990")
                                                     : QStringLiteral("21"));
    if (!parsePort(portText, &opts.ftpPort) || opts.ftpPort == 0)
        return fail(&result, QStringLiteral("--ftp-port 取值非法：%1").arg(portText));
    if (!parseRange(parser.value(ftpTimeoutOpt), 1, 3600, &opts.ftpTimeoutSecs))
        return fail(&result, QStringLiteral("--ftp-timeout 取值非法：%1")
                                 .arg(parser.value(ftpTimeoutOpt)));

    opts.ftpUploadSpecs = parser.values(ftpUploadOpt);
    opts.ftpDownloadSpecs = parser.values(ftpDownloadOpt);
    opts.ftpUploadDirSpecs = parser.values(ftpUploadDirOpt);
    opts.ftpDownloadDirSpecs = parser.values(ftpDownloadDirOpt);
    for (const QString &path : parser.values(ftpUploadListOpt)) {
        if (!readSpecList(path, &opts.ftpUploadSpecs, &result.error))
            return fail(&result, result.error);
    }
    for (const QString &path : parser.values(ftpDownloadListOpt)) {
        if (!readSpecList(path, &opts.ftpDownloadSpecs, &result.error))
            return fail(&result, result.error);
    }
    opts.ftpUploadResume = parser.isSet(ftpUploadResumeOpt);
    opts.ftpDelete = parser.isSet(ftpDeleteOpt);
    if (opts.ftpDelete && !opts.hasFtpDirTasks())
        return fail(&result,
                    QStringLiteral("--ftp-delete 仅用于 --ftp-upload-dir/--ftp-download-dir"));

    // 云端中转（P25）
    opts.cloudUrl = parser.value(cloudUrlOpt).trimmed();
    opts.cloudSpoolUrl = parser.value(cloudSpoolUrlOpt).trimmed();
    opts.cloudMode = parser.value(cloudModeOpt).trimmed().toLower();
    opts.cloudToken = parser.value(cloudTokenOpt).trimmed();
    opts.cloudTokenFile = parser.value(cloudTokenFileOpt).trimmed();
    opts.cloudCaFile = parser.value(cloudCaOpt).trimmed();
    opts.cloudPin = parser.value(cloudPinOpt).trimmed();
    opts.cloudInsecure = parser.isSet(cloudInsecureOpt);
    opts.toSn = parser.value(toSnOpt).trimmed();
    opts.cloudAllowSns = parser.values(cloudAllowSnOpt);
    if (!parseRange(parser.value(cloudRetryOpt), 0, 1000, &opts.cloudRetry))
        return fail(&result, QStringLiteral("--cloud-retry 取值非法：%1")
                                 .arg(parser.value(cloudRetryOpt)));
    if (!parseRange(parser.value(cloudConnectTimeoutOpt), 1, 3600,
                    &opts.cloudConnectTimeout))
        return fail(&result, QStringLiteral("--cloud-connect-timeout 取值非法：%1")
                                 .arg(parser.value(cloudConnectTimeoutOpt)));
    if (!parseRange(parser.value(cloudMaxChannelsOpt), 1, 64, &opts.cloudMaxChannels))
        return fail(&result, QStringLiteral("--cloud-max-channels 取值范围为 1~64"));
    if (!parseRange(parser.value(cloudSpoolDrainOpt), 0, 3600, &opts.cloudSpoolDrain))
        return fail(&result, QStringLiteral("--cloud-spool-drain 取值范围为 0~3600"));
    if (!parseRange(parser.value(distMqttMaxFileOpt), 1024, 1073741824,
                    &opts.distMqttMaxFileBytes))
        return fail(&result,
                    QStringLiteral("--dist-mqtt-max-file 取值范围为 1 KiB ~ 1 GiB（字节）：%1")
                        .arg(parser.value(distMqttMaxFileOpt)));

    if (opts.cloudMode != QLatin1String("auto") && opts.cloudMode != QLatin1String("relay")
        && opts.cloudMode != QLatin1String("spool")) {
        return fail(&result, QStringLiteral("--cloud-mode 只能是 auto / relay / spool"));
    }
    if (opts.cloudMode != QLatin1String("auto") && opts.cloudUrl.isEmpty())
        return fail(&result, QStringLiteral("--cloud-mode 需要配合 --cloud-url 使用"));
    if (!opts.toSn.isEmpty()) {
        if (opts.cloudUrl.isEmpty())
            return fail(&result, QStringLiteral("--to-sn 需要配合 --cloud-url 使用"));
        if (!CloudProtocol::looksLikeSn(opts.toSn))
            return fail(&result,
                        QStringLiteral("--to-sn 不是合法节点 SN（应为 FS-YYYYMMDD-XXXXXX）：%1")
                            .arg(opts.toSn));
    }
    if (!opts.cloudUrl.isEmpty()) {
        bool tls = true;
        QString cloudHost;
        quint16 cloudPort = 0;
        QString urlError;
        if (!CloudTransport::parseUrl(opts.cloudUrl, 9700, &tls, &cloudHost, &cloudPort,
                                      &urlError))
            return fail(&result, QStringLiteral("--cloud-url 非法：%1").arg(urlError));
        if (opts.cloudSpoolUrl.isEmpty()) {
            opts.cloudSpoolUrl = QStringLiteral("%1://%2:%3")
                                     .arg(tls ? QStringLiteral("fstls") : QStringLiteral("fs"),
                                          cloudHost)
                                     .arg(static_cast<int>(cloudPort) + 1);
        } else {
            bool spoolTls = true;
            QString spoolHost;
            quint16 spoolPort = 0;
            if (!CloudTransport::parseUrl(opts.cloudSpoolUrl, 9701, &spoolTls, &spoolHost,
                                          &spoolPort, &urlError))
                return fail(&result,
                            QStringLiteral("--cloud-spool-url 非法：%1").arg(urlError));
        }
        if (!opts.cloudTokenFile.isEmpty()) {
            QFile tokenFile(opts.cloudTokenFile);
            if (!tokenFile.open(QIODevice::ReadOnly))
                return fail(&result, QStringLiteral("--cloud-token-file 无法读取：%1")
                                         .arg(opts.cloudTokenFile));
            opts.cloudToken = QString::fromUtf8(tokenFile.readAll()).trimmed();
        }
        if (opts.cloudToken.isEmpty())
            return fail(&result,
                        QStringLiteral("云端模式需要 --cloud-token 或 --cloud-token-file"));
        if (!opts.cloudCaFile.isEmpty() && !QFileInfo::exists(opts.cloudCaFile))
            return fail(&result,
                        QStringLiteral("--cloud-ca 文件不存在：%1").arg(opts.cloudCaFile));
        if (opts.cloudInsecure)
            opts.cloudPin.clear();
        for (const QString &sn : opts.cloudAllowSns) {
            if (sn == QLatin1String("*"))
                continue;
            if (!CloudProtocol::looksLikeSn(sn.trimmed()))
                return fail(&result,
                            QStringLiteral("--cloud-allow-sn 不是合法 SN：%1").arg(sn));
        }
        if (opts.cloudMode == QLatin1String("spool") && !opts.pullSpecs.isEmpty())
            return fail(&result, QStringLiteral("--cloud-mode spool 只支持推送（--pull 需实时中转）"));
        if (opts.cloudTcpHost.isEmpty()) {
            opts.cloudTcpHost = cloudHost;
            opts.cloudTcpPort = cloudPort;
            opts.cloudTcpTls = tls;
        }
    } else if ((!opts.cloudToken.isEmpty() || !opts.cloudTokenFile.isEmpty())
               && !parser.isSet(cloudTcpHostOpt)) {
        return fail(&result,
                    QStringLiteral("--cloud-token/--cloud-token-file 需要配合 --cloud-url 或 --cloud-tcp-host"));
    }

    // 云连接：TCP 隧道专属参数（可与 --cloud-url 混用，显式项优先）
    if (parser.isSet(cloudTcpHostOpt))
        opts.cloudTcpHost = parser.value(cloudTcpHostOpt).trimmed();
    if (parser.isSet(cloudTcpPortOpt) || opts.cloudTcpHost.isEmpty()) {
        const QString tcpPortText = parser.value(cloudTcpPortOpt);
        if (!parsePort(tcpPortText, &opts.cloudTcpPort) || opts.cloudTcpPort == 0)
            return fail(&result, QStringLiteral("--cloud-tcp-port 取值非法：%1").arg(tcpPortText));
    }
    if (parser.isSet(cloudTcpTlsOpt))
        opts.cloudTcpTls = true;
    if (parser.isSet(cloudTcpPlainOpt))
        opts.cloudTcpTls = false;
    if (!parseRange(parser.value(cloudHeartbeatOpt), 1, 3600, &opts.cloudHeartbeat))
        return fail(&result, QStringLiteral("--cloud-heartbeat 取值范围为 1~3600"));

    // 云连接：MQTT 状态通道专属参数（与 TCP 完全独立）
    opts.cloudMqttHost = parser.value(cloudMqttHostOpt).trimmed();
    const QString mqttPortText = parser.value(cloudMqttPortOpt);
    if (!parsePort(mqttPortText, &opts.cloudMqttPort) || opts.cloudMqttPort == 0)
        return fail(&result, QStringLiteral("--cloud-mqtt-port 取值非法：%1").arg(mqttPortText));
    opts.cloudMqttTls = parser.isSet(cloudMqttTlsOpt);
    opts.cloudMqttCaFile = parser.value(cloudMqttCaOpt).trimmed();
    opts.cloudMqttPin = parser.value(cloudMqttPinOpt).trimmed();
    opts.cloudMqttInsecure = parser.isSet(cloudMqttInsecureOpt);
    opts.cloudMqttUser = parser.value(cloudMqttUserOpt).trimmed();
    opts.cloudMqttPassword = parser.value(cloudMqttPasswordOpt);
    opts.cloudMqttPasswordFile = parser.value(cloudMqttPasswordFileOpt).trimmed();
    opts.cloudMqttClientId = parser.value(cloudMqttClientIdOpt).trimmed();
    const QString topicPrefix = parser.value(cloudMqttTopicPrefixOpt).trimmed();
    if (!topicPrefix.isEmpty())
        opts.cloudMqttTopicPrefix = topicPrefix;
    if (!parseRange(parser.value(cloudMqttQosOpt), 0, 1, &opts.cloudMqttQos))
        return fail(&result, QStringLiteral("--cloud-mqtt-qos 只能是 0 或 1"));
    if (!parseRange(parser.value(cloudMqttKeepAliveOpt), 5, 3600, &opts.cloudMqttKeepAlive))
        return fail(&result, QStringLiteral("--cloud-mqtt-keepalive 取值范围为 5~3600"));
    if (!parseRange(parser.value(cloudMqttConnectTimeoutOpt), 1, 300,
                    &opts.cloudMqttConnectTimeout))
        return fail(&result, QStringLiteral("--cloud-mqtt-connect-timeout 取值范围为 1~300"));
    if (!parseRange(parser.value(cloudMqttPublishTimeoutOpt), 500, 120000,
                    &opts.cloudMqttPublishTimeout))
        return fail(&result, QStringLiteral("--cloud-mqtt-publish-timeout 取值范围为 500~120000"));
    if (!parseRange(parser.value(cloudMqttReconnectMaxOpt), 1000, 600000,
                    &opts.cloudMqttReconnectMax))
        return fail(&result, QStringLiteral("--cloud-mqtt-reconnect-max 取值范围为 1000~600000"));
    if (!parseRange(parser.value(cloudMqttStatusIntervalOpt), 5, 3600,
                    &opts.cloudMqttStatusInterval))
        return fail(&result, QStringLiteral("--cloud-mqtt-status-interval 取值范围为 5~3600"));
    opts.cloudMqttCleanSession = !parser.isSet(cloudMqttNoCleanSessionOpt);
    if (parser.isSet(cloudMqttHeartbeatOpt)
        && !parseRange(parser.value(cloudMqttHeartbeatOpt), 5, 3600, &opts.cloudMqttKeepAlive))
        return fail(&result, QStringLiteral("--cloud-mqtt-heartbeat 取值范围为 5~3600"));
    if (parser.isSet(cloudMqttMaxPayloadOpt)
        && !parseRange(parser.value(cloudMqttMaxPayloadOpt), 256, 16 * 1024 * 1024,
                       &opts.cloudMqttMaxPayload))
        return fail(&result, QStringLiteral("--cloud-mqtt-max-payload 取值范围为 256~16777216"));
    if (parser.isSet(cloudMqttMinIntervalOpt)
        && !parseRange(parser.value(cloudMqttMinIntervalOpt), 0, 60000,
                       &opts.cloudMqttMinInterval))
        return fail(&result, QStringLiteral("--cloud-mqtt-min-interval 取值范围为 0~60000"));
    if (parser.isSet(cloudMqttMaxQueueOpt)
        && !parseRange(parser.value(cloudMqttMaxQueueOpt), 1, 10000, &opts.cloudMqttMaxQueue))
        return fail(&result, QStringLiteral("--cloud-mqtt-max-queue 取值范围为 1~10000"));
    if (opts.cloudMqttInsecure)
        opts.cloudMqttPin.clear();
    if (!opts.cloudMqttPasswordFile.isEmpty()) {
        QFile passwordFile(opts.cloudMqttPasswordFile);
        if (!passwordFile.open(QIODevice::ReadOnly))
            return fail(&result, QStringLiteral("--cloud-mqtt-password-file 无法读取：%1")
                                     .arg(opts.cloudMqttPasswordFile));
        opts.cloudMqttPassword = QString::fromUtf8(passwordFile.readAll()).trimmed();
    }
    if (!opts.cloudMqttHost.isEmpty()) {
        if (!opts.cloudMqttCaFile.isEmpty() && !QFileInfo::exists(opts.cloudMqttCaFile))
            return fail(&result,
                        QStringLiteral("--cloud-mqtt-ca 文件不存在：%1").arg(opts.cloudMqttCaFile));
        if (opts.cloudMqttTopicPrefix.isEmpty())
            return fail(&result, QStringLiteral("--cloud-mqtt-topic-prefix 不能为空"));
    }

    int proto = 3;
    if (!parseRange(parser.value(protoOpt), 1, 3, &proto))
        return fail(&result, QStringLiteral("--proto 只能是 1、2 或 3：%1")
                                 .arg(parser.value(protoOpt)));
    opts.protoVersion = proto;
    if (!parseRange(parser.value(parallelOpt), Protocol::kMinParallelBlocks,
                    Protocol::kMaxParallelBlocks, &opts.parallelBlocks))
        return fail(&result, QStringLiteral("--parallel-blocks 取值范围为 1~64"));
    if (opts.parallelBlocks > 1 && opts.protoVersion < 3)
        return fail(&result,
                    QStringLiteral("--parallel-blocks 需要 --proto 3（块级多段并行基于 v3 位图）"));
    if (!parseRange(parser.value(retriesOpt), 0, 10, &opts.retries))
        return fail(&result, QStringLiteral("--retries 取值非法：%1")
                                 .arg(parser.value(retriesOpt)));
    opts.resume = !parser.isSet(noResumeOpt);
    opts.overwrite = parser.isSet(overwriteOpt);
    opts.failFast = parser.isSet(failFastOpt);
    if (!parseRange(parser.value(dirParallelOpt), 1, 16, &opts.dirParallel))
        return fail(&result, QStringLiteral("--dir-parallel 取值范围为 1~16"));
    const QString orderBy = parser.value(orderByOpt).trimmed().toLower();
    if (orderBy != QLatin1String("name") && orderBy != QLatin1String("size")
        && orderBy != QLatin1String("mtime"))
        return fail(&result, QStringLiteral("--order-by 仅支持 name/size/mtime"));
    opts.orderBy = orderBy;
    opts.orderDesc = parser.isSet(orderDescOpt);

    for (const QString &pattern : parser.values(excludeOpt)) {
        const QString trimmed = pattern.trimmed();
        if (trimmed.isEmpty())
            return fail(&result, QStringLiteral("--exclude 规则不能为空"));
        opts.excludePatterns.append(trimmed);
    }
    for (const QString &pattern : parser.values(includeOpt)) {
        const QString trimmed = pattern.trimmed();
        if (trimmed.isEmpty())
            return fail(&result, QStringLiteral("--include 规则不能为空"));
        opts.includePatterns.append(trimmed);
    }
    opts.followLinks = parser.isSet(followLinksOpt);
    opts.syncHash = parser.isSet(syncHashOpt);
    opts.remoteCheck = parser.isSet(remoteCheckOpt);
    opts.deleteExtras = parser.isSet(deleteExtrasOpt);
    opts.dryRun = parser.isSet(dryRunOpt);
    if (opts.remoteCheck && opts.sendDirSpecs.isEmpty())
        return fail(&result, QStringLiteral("--remote-check 仅用于 --send-dir"));
    if (opts.deleteExtras && opts.pullDirSpecs.isEmpty()
        && !(opts.remoteCheck && !opts.sendDirSpecs.isEmpty()))
        return fail(&result,
                    QStringLiteral("--delete 仅用于 --pull-dir，或配合 --send-dir --remote-check"));
    if (opts.dryRun && !opts.deleteExtras && !opts.ftpDelete)
        return fail(&result, QStringLiteral("--dry-run 需要与 --delete 或 --ftp-delete 同用"));
    if (opts.syncHash && opts.pullDirSpecs.isEmpty()
        && !(opts.remoteCheck && !opts.sendDirSpecs.isEmpty()))
        return fail(&result,
                    QStringLiteral("--sync-hash 仅用于 --pull-dir，或配合 --send-dir --remote-check"));
    if ((!opts.excludePatterns.isEmpty() || !opts.includePatterns.isEmpty())
        && opts.sendDirSpecs.isEmpty() && opts.pullDirSpecs.isEmpty())
        return fail(&result,
                    QStringLiteral("--exclude/--include 仅用于 --send-dir/--pull-dir"));
    const bool anyDirTask = !opts.sendDirSpecs.isEmpty() || !opts.pullDirSpecs.isEmpty()
                            || opts.hasFtpDirTasks();
    if (parser.isSet(dirParallelOpt) && !anyDirTask)
        return fail(&result, QStringLiteral("--dir-parallel 仅用于目录同步任务"));
    if ((parser.isSet(orderByOpt) || parser.isSet(orderDescOpt)) && !anyDirTask)
        return fail(&result, QStringLiteral("--order-by/--order-desc 仅用于目录同步任务"));
    if (parser.isSet(limitRateDirOpt) && !anyDirTask)
        return fail(&result, QStringLiteral("--limit-rate-dir 仅用于目录同步任务"));

    if (opts.hasFtpTasks()) {
        if (opts.ftpHost.isEmpty())
            return fail(&result,
                        QStringLiteral("使用 --ftp-* 任务时必须提供 --ftp-host"));
        if (!opts.op.isEmpty())
            return fail(&result,
                        QStringLiteral("--op 不能与 --ftp-* 任务同时使用"));
    }

    if (opts.hasOutboundTasks()) {
        if (opts.hasProtocolTasks() && opts.host.isEmpty() && opts.toSn.isEmpty())
            return fail(&result,
                        QStringLiteral("使用 --send/--pull/--send-dir/--pull-dir/--op 时必须提供 "
                                       "--host 或 --cloud-url + --to-sn"));
        if (!opts.sendDirSpecs.isEmpty() || !opts.pullDirSpecs.isEmpty()) {
            if (opts.protoVersion < 2)
                return fail(&result, QStringLiteral("--send-dir/--pull-dir 需要 --proto 2 或更高（v1 不支持目录清单）"));
        }
        if (opts.op == QLatin1String("send") && opts.sourcePath.isEmpty())
            return fail(&result, QStringLiteral("--op send 需要 --source"));
        if (opts.op == QLatin1String("pull") && opts.remotePath.isEmpty())
            return fail(&result, QStringLiteral("--op pull 需要 --remote"));
    } else if (!opts.listenEnabled && opts.httpPort == 0) {
        return fail(&result, QStringLiteral("--listen-port 0 且 --http-port 0 表示不提供任何服务；"
                                            "未提供 --send/--pull/--send-dir/--pull-dir/--op 任务"));
    }

    result.status = CliStatus::Ok;
    return result;
}
