#include "autostart.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QStringList>
#include <QSysInfo>
#include <QVector>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace {

const char kServiceRunFlag[] = "--service-run";
const char kInstallFlag[] = "--install-autostart";
const char kUninstallFlag[] = "--uninstall-autostart";
const char kStatusFlag[] = "--autostart-status";
const char kAutostartFlag[] = "--autostart";
const char kServiceNameFlag[] = "--service-name";

/** 控制类参数：安装服务时不能写进服务定义，否则每次启动都会重复执行安装/卸载 */
bool isControlOption(const QString &arg)
{
    const QString name = arg.section(QLatin1Char('='), 0, 0);
    return name == QLatin1String(kServiceRunFlag) || name == QLatin1String(kInstallFlag)
           || name == QLatin1String(kUninstallFlag) || name == QLatin1String(kStatusFlag)
           || name == QLatin1String(kAutostartFlag)
           || name == QLatin1String(kServiceNameFlag) || name == QLatin1String("--help")
           || name == QLatin1String("-h") || name == QLatin1String("--help-all")
           || name == QLatin1String("--version") || name == QLatin1String("-v");
}

bool takesValue(const QString &arg)
{
    return arg == QLatin1String(kServiceNameFlag) || arg == QLatin1String(kAutostartFlag);
}

} // namespace

namespace Autostart {

QString defaultServiceName()
{
    return QStringLiteral("FileServer");
}

QStringList sanitizeArguments(const QStringList &arguments)
{
    QStringList out;
    for (int i = 0; i < arguments.size(); ++i) {
        const QString arg = arguments.at(i);
        if (isControlOption(arg)) {
            // --service-name X 形式：跳过它的取值
            if (takesValue(arg) && i + 1 < arguments.size()
                && !arguments.at(i + 1).startsWith(QLatin1Char('-')))
                ++i;
            continue;
        }
        out.append(arg);
    }
    return out;
}

QString defaultLogFile()
{
#ifdef Q_OS_WIN
    const QString dir = QFileInfo(QCoreApplication::applicationFilePath()).absolutePath()
                        + QStringLiteral("/logs");
    return dir + QStringLiteral("/fileserver.log");
#else
    // Linux/Android：Windows 才需要强制落文件（服务无控制台），这里只给一个合理默认值。
    return QDir::homePath() + QStringLiteral("/.local/state/fileserver/fileserver.log");
#endif
}

bool isServiceRunRequested(int argc, char **argv)
{
    for (int i = 1; i < argc; ++i) {
        if (argv[i] && qstrcmp(argv[i], kServiceRunFlag) == 0)
            return true;
    }
    return false;
}

#ifdef Q_OS_WIN

namespace {

QString winErrorText(DWORD code)
{
    wchar_t *buffer = nullptr;
    const DWORD len = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER
                                         | FORMAT_MESSAGE_FROM_SYSTEM
                                         | FORMAT_MESSAGE_IGNORE_INSERTS,
                                     nullptr, code, 0, reinterpret_cast<LPWSTR>(&buffer), 0,
                                     nullptr);
    QString text = len > 0 ? QString::fromWCharArray(buffer, static_cast<int>(len)).trimmed()
                           : QString();
    if (buffer)
        LocalFree(buffer);
    if (text.isEmpty())
        text = QStringLiteral("错误码 %1").arg(code);
    return text;
}

QString quoteWindowsArg(const QString &arg)
{
    if (!arg.isEmpty() && !arg.contains(QLatin1Char(' ')) && !arg.contains(QLatin1Char('\t'))
        && !arg.contains(QLatin1Char('"')))
        return arg;

    QString out = QStringLiteral("\"");
    int backslashes = 0;
    for (const QChar ch : arg) {
        if (ch == QLatin1Char('\\')) {
            ++backslashes;
            continue;
        }
        if (ch == QLatin1Char('"')) {
            out += QString(backslashes * 2 + 1, QLatin1Char('\\'));
            out += QLatin1Char('"');
            backslashes = 0;
            continue;
        }
        out += QString(backslashes, QLatin1Char('\\'));
        backslashes = 0;
        out += ch;
    }
    out += QString(backslashes * 2, QLatin1Char('\\'));
    out += QLatin1Char('"');
    return out;
}

QString buildServiceCommandLine(const QStringList &arguments)
{
    QStringList parts;
    parts << quoteWindowsArg(QCoreApplication::applicationFilePath());
    for (const QString &arg : arguments)
        parts << quoteWindowsArg(arg);
    parts << QLatin1String(kServiceRunFlag);
    return parts.join(QLatin1Char(' '));
}

QString serviceStateText(DWORD state)
{
    switch (state) {
    case SERVICE_STOPPED:
        return QStringLiteral("已停止");
    case SERVICE_START_PENDING:
        return QStringLiteral("正在启动");
    case SERVICE_STOP_PENDING:
        return QStringLiteral("正在停止");
    case SERVICE_RUNNING:
        return QStringLiteral("运行中");
    case SERVICE_CONTINUE_PENDING:
        return QStringLiteral("正在恢复");
    case SERVICE_PAUSE_PENDING:
        return QStringLiteral("正在暂停");
    case SERVICE_PAUSED:
        return QStringLiteral("已暂停");
    default:
        return QStringLiteral("未知(%1)").arg(state);
    }
}

QString startTypeText(DWORD type)
{
    if (type == SERVICE_AUTO_START)
        return QStringLiteral("开机自动启动");
    if (type == SERVICE_DISABLED)
        return QStringLiteral("已禁用");
    return QStringLiteral("手动启动");
}

// ---- 服务宿主 ----

SERVICE_STATUS_HANDLE g_statusHandle = nullptr;
SERVICE_STATUS g_serviceStatus = {};
const Runner *g_runner = nullptr;
const StopHandler *g_stopHandler = nullptr;
// SCM 不会把服务命令行传给 ServiceMain（只给服务名），这里保存进程自身的 argv。
QVector<QByteArray> g_serviceArguments;

DWORD WINAPI serviceCtrlHandler(DWORD control, DWORD, LPVOID, LPVOID)
{
    switch (control) {
    case SERVICE_CONTROL_STOP:
    case SERVICE_CONTROL_SHUTDOWN:
        g_serviceStatus.dwCurrentState = SERVICE_STOP_PENDING;
        g_serviceStatus.dwWaitHint = 15000;
        SetServiceStatus(g_statusHandle, &g_serviceStatus);
        if (g_stopHandler && *g_stopHandler)
            (*g_stopHandler)();
        return NO_ERROR;
    case SERVICE_CONTROL_INTERROGATE:
        SetServiceStatus(g_statusHandle, &g_serviceStatus);
        return NO_ERROR;
    default:
        return NO_ERROR;
    }
}

void WINAPI serviceMain(DWORD, LPWSTR *)
{
    g_statusHandle = RegisterServiceCtrlHandlerExW(L"FileServer", serviceCtrlHandler, nullptr);
    if (!g_statusHandle)
        return;

    g_serviceStatus.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    g_serviceStatus.dwCurrentState = SERVICE_START_PENDING;
    g_serviceStatus.dwControlsAccepted = 0;
    g_serviceStatus.dwWin32ExitCode = NO_ERROR;
    SetServiceStatus(g_statusHandle, &g_serviceStatus);

    // SCM 传给 ServiceMain 的 argv[0] 是服务名，真正的启动参数在进程命令行里，
    // 由 runAsService() 从 main() 的 argv 保存下来。
    QVector<char *> pointers;
    for (QByteArray &item : g_serviceArguments)
        pointers.append(item.data());
    if (pointers.isEmpty()) {
        QByteArray fallback("FileServer");
        g_serviceArguments.append(fallback);
        pointers.append(g_serviceArguments.last().data());
    }

    g_serviceStatus.dwCurrentState = SERVICE_RUNNING;
    g_serviceStatus.dwControlsAccepted = SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN;
    SetServiceStatus(g_statusHandle, &g_serviceStatus);

    int exitCode = 1;
    if (g_runner && *g_runner)
        exitCode = (*g_runner)(static_cast<int>(pointers.size()), pointers.data());

    g_serviceStatus.dwCurrentState = SERVICE_STOPPED;
    g_serviceStatus.dwControlsAccepted = 0;
    g_serviceStatus.dwWin32ExitCode =
        exitCode == 0 ? NO_ERROR : ERROR_SERVICE_SPECIFIC_ERROR;
    g_serviceStatus.dwServiceSpecificExitCode = static_cast<DWORD>(exitCode);
    SetServiceStatus(g_statusHandle, &g_serviceStatus);
}

} // namespace

int install(const QString &serviceName, const QStringList &arguments, bool startNow,
            QString *message)
{
    const QString commandLine = buildServiceCommandLine(arguments);
    const std::wstring name = serviceName.toStdWString();
    const std::wstring display = (serviceName + QStringLiteral(" 文件服务")).toStdWString();

    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr,
                                   SC_MANAGER_CREATE_SERVICE | SC_MANAGER_CONNECT);
    if (!scm) {
        *message = QStringLiteral("无法打开服务管理器：%1\n提示：安装/卸载 Windows 服务需要以管理员身份运行。")
                       .arg(winErrorText(GetLastError()));
        return 1;
    }

    SC_HANDLE service = CreateServiceW(
        scm, name.c_str(), display.c_str(), SERVICE_ALL_ACCESS, SERVICE_WIN32_OWN_PROCESS,
        SERVICE_AUTO_START, SERVICE_ERROR_NORMAL, commandLine.toStdWString().c_str(), nullptr,
        nullptr, nullptr, nullptr, nullptr);

    bool created = service != nullptr;
    if (!service) {
        const DWORD error = GetLastError();
        if (error == ERROR_SERVICE_EXISTS) {
            service = OpenServiceW(scm, name.c_str(), SERVICE_ALL_ACCESS);
            if (service) {
                if (!ChangeServiceConfigW(service, SERVICE_NO_CHANGE, SERVICE_AUTO_START,
                                          SERVICE_ERROR_NORMAL,
                                          commandLine.toStdWString().c_str(), nullptr, nullptr,
                                          nullptr, nullptr, nullptr, nullptr)) {
                    *message = QStringLiteral("服务已存在，但更新启动命令失败：%1")
                                   .arg(winErrorText(GetLastError()));
                    CloseServiceHandle(service);
                    CloseServiceHandle(scm);
                    return 1;
                }
            }
        }
        if (!service) {
            *message = QStringLiteral("创建服务 %1 失败：%2").arg(serviceName, winErrorText(error));
            CloseServiceHandle(scm);
            return 1;
        }
    }

    // 描述 + 延迟自动启动 + 失败自动重启：避免开机时和系统服务抢资源，进程异常退出后自动拉起。
    SERVICE_DESCRIPTIONW description = {};
    description.lpDescription =
        const_cast<LPWSTR>(L"FileServer 文件服务（开机后台常驻，无需手动启动）");
    ChangeServiceConfig2W(service, SERVICE_CONFIG_DESCRIPTION, &description);

    SERVICE_DELAYED_AUTO_START_INFO delayed = {};
    delayed.fDelayedAutostart = TRUE;
    ChangeServiceConfig2W(service, SERVICE_CONFIG_DELAYED_AUTO_START_INFO, &delayed);

    SC_ACTION actions[3] = {{SC_ACTION_RESTART, 5000},
                            {SC_ACTION_RESTART, 10000},
                            {SC_ACTION_RESTART, 30000}};
    SERVICE_FAILURE_ACTIONSW failure = {};
    failure.dwResetPeriod = 86400;
    failure.cActions = 3;
    failure.lpsaActions = actions;
    ChangeServiceConfig2W(service, SERVICE_CONFIG_FAILURE_ACTIONS, &failure);

    bool started = false;
    QString startError;
    if (startNow && !StartServiceW(service, 0, nullptr)) {
        const DWORD error = GetLastError();
        if (error == ERROR_SERVICE_ALREADY_RUNNING) {
            started = true;
        } else {
            startError = winErrorText(error);
        }
    } else if (startNow) {
        started = true;
    }

    CloseServiceHandle(service);
    CloseServiceHandle(scm);

    QStringList lines;
    lines << QStringLiteral("%1 Windows 服务：%2")
                 .arg(created ? QStringLiteral("已安装") : QStringLiteral("已更新"), serviceName);
    lines << QStringLiteral("启动方式：开机自动启动（延迟），崩溃后自动重启");
    lines << QStringLiteral("服务命令：%1").arg(commandLine);
    if (startNow) {
        lines << (started ? QStringLiteral("服务已启动")
                          : QStringLiteral("服务启动失败：%1（可稍后执行 net start %2）")
                                .arg(startError, serviceName));
    } else {
        lines << QStringLiteral("执行 net start %1 可立即启动").arg(serviceName);
    }
    *message = lines.join(QLatin1Char('\n'));
    return started || !startNow ? 0 : 1;
}

int uninstall(const QString &serviceName, QString *message)
{
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) {
        *message = QStringLiteral("无法打开服务管理器：%1\n提示：卸载 Windows 服务需要以管理员身份运行。")
                       .arg(winErrorText(GetLastError()));
        return 1;
    }

    SC_HANDLE service = OpenServiceW(
        scm, serviceName.toStdWString().c_str(),
        SERVICE_STOP | SERVICE_QUERY_STATUS | SERVICE_CHANGE_CONFIG | DELETE);
    if (!service) {
        const DWORD error = GetLastError();
        CloseServiceHandle(scm);
        if (error == ERROR_SERVICE_DOES_NOT_EXIST) {
            *message = QStringLiteral("服务 %1 未安装，无需卸载").arg(serviceName);
            return 0;
        }
        *message = QStringLiteral("打开服务 %1 失败：%2").arg(serviceName, winErrorText(error));
        return 1;
    }

    SERVICE_STATUS status = {};
    if (ControlService(service, SERVICE_CONTROL_STOP, &status)) {
        // 给进程留出收尾时间（在途会话最多 drain 秒）。
        for (int i = 0; i < 40; ++i) {
            Sleep(500);
            SERVICE_STATUS_PROCESS info = {};
            DWORD needed = 0;
            if (!QueryServiceStatusEx(service, SC_STATUS_PROCESS_INFO,
                                      reinterpret_cast<LPBYTE>(&info), sizeof(info), &needed))
                break;
            if (info.dwCurrentState == SERVICE_STOPPED)
                break;
        }
    }

    if (!DeleteService(service)) {
        const DWORD error = GetLastError();
        CloseServiceHandle(service);
        CloseServiceHandle(scm);
        if (error == ERROR_SERVICE_MARKED_FOR_DELETE) {
            *message = QStringLiteral("服务 %1 已标记删除，系统会在所有句柄释放后移除").arg(serviceName);
            return 0;
        }
        *message = QStringLiteral("删除服务 %1 失败：%2").arg(serviceName, winErrorText(error));
        return 1;
    }

    CloseServiceHandle(service);
    CloseServiceHandle(scm);
    *message = QStringLiteral("已卸载 Windows 服务：%1").arg(serviceName);
    return 0;
}

Status query(const QString &serviceName)
{
    Status status;
    status.supported = true;
    status.serviceName = serviceName;

    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) {
        status.detail = QStringLiteral("无法打开服务管理器：%1").arg(winErrorText(GetLastError()));
        return status;
    }

    SC_HANDLE service = OpenServiceW(scm, serviceName.toStdWString().c_str(),
                                     SERVICE_QUERY_STATUS | SERVICE_QUERY_CONFIG);
    if (!service) {
        const DWORD error = GetLastError();
        CloseServiceHandle(scm);
        if (error == ERROR_SERVICE_DOES_NOT_EXIST) {
            status.detail = QStringLiteral("服务未安装：执行 --install-autostart 注册开机自启动");
        } else if (error == ERROR_ACCESS_DENIED) {
            status.detail = QStringLiteral("无权查询服务状态（需要管理员权限）");
        } else {
            status.detail = QStringLiteral("查询服务失败：%1").arg(winErrorText(error));
        }
        return status;
    }

    status.installed = true;

    SERVICE_STATUS_PROCESS info = {};
    DWORD needed = 0;
    if (QueryServiceStatusEx(service, SC_STATUS_PROCESS_INFO,
                             reinterpret_cast<LPBYTE>(&info), sizeof(info), &needed)) {
        status.running = info.dwCurrentState == SERVICE_RUNNING;
        status.detail = QStringLiteral("状态：%1").arg(serviceStateText(info.dwCurrentState));
        if (status.running)
            status.detail += QStringLiteral("，PID %1").arg(info.dwProcessId);
    }

    DWORD bytesNeeded = 0;
    QueryServiceConfigW(service, nullptr, 0, &bytesNeeded);
    if (bytesNeeded > 0) {
        QByteArray buffer(static_cast<int>(bytesNeeded), '\0');
        auto *config = reinterpret_cast<LPQUERY_SERVICE_CONFIGW>(buffer.data());
        if (QueryServiceConfigW(service, config, bytesNeeded, &bytesNeeded)) {
            if (config->lpBinaryPathName)
                status.definition = QString::fromWCharArray(config->lpBinaryPathName);
            status.detail += QStringLiteral("，%1").arg(startTypeText(config->dwStartType));
        }
    }

    CloseServiceHandle(service);
    CloseServiceHandle(scm);
    return status;
}

int runAsService(int argc, char **argv, const Runner &runner, const StopHandler &stopHandler)
{
    g_runner = &runner;
    g_stopHandler = &stopHandler;

    g_serviceArguments.clear();
    for (int i = 0; i < argc; ++i)
        g_serviceArguments.append(QByteArray(argv[i] ? argv[i] : ""));

    SERVICE_TABLE_ENTRYW table[2] = {{const_cast<LPWSTR>(L""), serviceMain},
                                     {nullptr, nullptr}};
    if (!StartServiceCtrlDispatcherW(table)) {
        const DWORD error = GetLastError();
        if (error == ERROR_FAILED_SERVICE_CONTROLLER_CONNECT) {
            // 不是由 SCM 拉起（例如命令行手动加了 --service-run）：按普通进程运行。
            return runner(argc, argv);
        }
        return 1;
    }
    return 0;
}

#else // !Q_OS_WIN

namespace {

QString normalizeUnitName(const QString &serviceName)
{
    QString name = serviceName.toLower();
    for (int i = 0; i < name.size(); ++i) {
        const QChar ch = name.at(i);
        if (!(ch.isLetterOrNumber() || ch == QLatin1Char('-') || ch == QLatin1Char('_')))
            name[i] = QLatin1Char('-');
    }
    if (name.isEmpty())
        name = QStringLiteral("fileserver");
    return QStringLiteral("fileserver-") + name + QStringLiteral(".service");
}

bool isRoot()
{
    return ::geteuid() == 0;
}

bool useUserUnit()
{
    return !isRoot();
}

QString unitDirectory()
{
    if (!useUserUnit())
        return QStringLiteral("/etc/systemd/system");
    const QString config = qEnvironmentVariable("XDG_CONFIG_HOME");
    const QString base = config.isEmpty() ? QDir::homePath() + QStringLiteral("/.config")
                                          : config;
    return base + QStringLiteral("/systemd/user");
}

QString unitPath(const QString &serviceName)
{
    return unitDirectory() + QLatin1Char('/') + normalizeUnitName(serviceName);
}

QString systemctlBinary()
{
    return QStringLiteral("systemctl");
}

int runSystemctl(const QStringList &arguments, QString *output, QString *error)
{
    QProcess process;
    process.setProgram(systemctlBinary());
    process.setArguments(arguments);
    process.start();
    if (!process.waitForStarted(5000)) {
        *error = QStringLiteral("无法执行 systemctl：%1").arg(process.errorString());
        return -1;
    }
    process.waitForFinished(20000);
    const QString stdoutText = QString::fromUtf8(process.readAllStandardOutput()).trimmed();
    const QString stderrText = QString::fromUtf8(process.readAllStandardError()).trimmed();
    if (output)
        *output = stdoutText;
    if (process.exitStatus() != QProcess::NormalExit) {
        *error = stderrText.isEmpty() ? QStringLiteral("systemctl 异常退出") : stderrText;
        return -1;
    }
    if (process.exitCode() != 0 && !stderrText.isEmpty())
        *error = stderrText;
    return process.exitCode();
}

QStringList systemctlPrefix()
{
    return useUserUnit() ? QStringList{QStringLiteral("--user")} : QStringList();
}

QString systemdQuote(const QString &arg)
{
    QString out = QStringLiteral("\"");
    for (const QChar ch : arg) {
        if (ch == QLatin1Char('"') || ch == QLatin1Char('\\'))
            out += QLatin1Char('\\');
        out += ch;
    }
    out += QLatin1Char('"');
    return out;
}

QString buildUnitText(const QString &serviceName, const QStringList &arguments)
{
    QStringList command;
    command << systemdQuote(QCoreApplication::applicationFilePath());
    for (const QString &arg : arguments)
        command << systemdQuote(arg);

    const QString wantedBy =
        useUserUnit() ? QStringLiteral("default.target") : QStringLiteral("multi-user.target");

    QStringList lines;
    lines << QStringLiteral("[Unit]");
    lines << QStringLiteral("Description=FileServer 文件服务（开机后台常驻：%1）").arg(serviceName);
    lines << QStringLiteral("After=network-online.target");
    lines << QStringLiteral("Wants=network-online.target");
    lines << QStringLiteral("StartLimitIntervalSec=0");
    lines << QString();
    lines << QStringLiteral("[Service]");
    lines << QStringLiteral("Type=simple");
    lines << QStringLiteral("WorkingDirectory=%1")
                 .arg(QFileInfo(QCoreApplication::applicationFilePath()).absolutePath());
    lines << QStringLiteral("ExecStart=%1").arg(command.join(QLatin1Char(' ')));
    lines << QStringLiteral("Restart=always");
    lines << QStringLiteral("RestartSec=3");
    lines << QStringLiteral("KillSignal=SIGTERM");
    lines << QStringLiteral("TimeoutStopSec=30");
    lines << QStringLiteral("Environment=QT_QPA_PLATFORM=offscreen");
    lines << QString();
    lines << QStringLiteral("[Install]");
    lines << QStringLiteral("WantedBy=%1").arg(wantedBy);
    lines << QString();
    return lines.join(QLatin1Char('\n'));
}

} // namespace

int install(const QString &serviceName, const QStringList &arguments, bool startNow,
            QString *message)
{
    const QString path = unitPath(serviceName);
    const QString dir = unitDirectory();
    if (!QDir().mkpath(dir)) {
        *message = QStringLiteral("无法创建单元目录：%1").arg(dir);
        return 1;
    }

    QFile file(path);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Text)) {
        *message = QStringLiteral("无法写入 systemd 单元 %1：%2\n提示：系统级自启动需要 root 权限。")
                       .arg(path, file.errorString());
        return 1;
    }
    file.write(buildUnitText(serviceName, arguments).toUtf8());
    file.close();

    QString error;
    const QString unit = QFileInfo(path).fileName();
    runSystemctl(systemctlPrefix() + QStringList{QStringLiteral("daemon-reload")}, nullptr,
                 &error);

    if (useUserUnit()) {
        // 用户级单元默认只在登录后运行；开启 linger 让它在开机后立即启动。
        QProcess linger;
        linger.setProgram(QStringLiteral("loginctl"));
        linger.setArguments({QStringLiteral("enable-linger"), qEnvironmentVariable("USER")});
        linger.start();
        linger.waitForFinished(5000);
    }

    int code = runSystemctl(
        systemctlPrefix() + QStringList{QStringLiteral("enable"), unit}, nullptr, &error);
    if (code != 0) {
        *message = QStringLiteral("已写入 %1，但 systemctl enable 失败：%2").arg(path, error);
        return 1;
    }

    QStringList lines;
    lines << QStringLiteral("已安装 systemd 自启动：%1").arg(path);
    lines << QStringLiteral("单元：%1（Restart=always，异常退出 3 秒后自动重启）").arg(unit);
    if (startNow) {
        code = runSystemctl(systemctlPrefix() + QStringList{QStringLiteral("start"), unit},
                            nullptr, &error);
        lines << (code == 0 ? QStringLiteral("服务已启动")
                            : QStringLiteral("启动失败：%1").arg(error));
    }
    if (useUserUnit())
        lines << QStringLiteral("当前为非 root：使用用户级单元（~/.config/systemd/user），已尝试 "
                                "loginctl enable-linger 以便开机即运行");
    else
        lines << QStringLiteral("当前为 root：使用系统级单元 /etc/systemd/system");
    *message = lines.join(QLatin1Char('\n'));
    return code == 0 ? 0 : 1;
}

int uninstall(const QString &serviceName, QString *message)
{
    const QString path = unitPath(serviceName);
    if (!QFileInfo::exists(path)) {
        *message = QStringLiteral("未找到自启动单元 %1，无需卸载").arg(path);
        return 0;
    }

    QString error;
    const QString unit = QFileInfo(path).fileName();
    runSystemctl(systemctlPrefix() + QStringList{QStringLiteral("stop"), unit}, nullptr, &error);
    runSystemctl(systemctlPrefix() + QStringList{QStringLiteral("disable"), unit}, nullptr,
                 &error);
    if (!QFile::remove(path)) {
        *message = QStringLiteral("删除单元文件失败：%1").arg(path);
        return 1;
    }
    runSystemctl(systemctlPrefix() + QStringList{QStringLiteral("daemon-reload")}, nullptr,
                 &error);
    *message = QStringLiteral("已卸载 systemd 自启动：%1").arg(path);
    return 0;
}

Status query(const QString &serviceName)
{
    Status status;
    status.supported = true;
    status.serviceName = normalizeUnitName(serviceName);
    status.definition = unitPath(serviceName);
    status.installed = QFileInfo::exists(status.definition);

    if (!status.installed) {
        status.detail = QStringLiteral("自启动单元未安装：执行 --install-autostart 注册");
        return status;
    }

    QString enabledText;
    QString activeText;
    QString error;
    runSystemctl(systemctlPrefix() + QStringList{QStringLiteral("is-enabled"), status.serviceName},
                 &enabledText, &error);
    runSystemctl(systemctlPrefix() + QStringList{QStringLiteral("is-active"), status.serviceName},
                 &activeText, &error);
    status.running = activeText == QLatin1String("active");
    status.detail = QStringLiteral("已启用：%1，当前状态：%2")
                        .arg(enabledText.isEmpty() ? QStringLiteral("未知") : enabledText,
                             activeText.isEmpty() ? QStringLiteral("未知") : activeText);
    return status;
}

int runAsService(int argc, char **argv, const Runner &runner, const StopHandler &)
{
    // Linux 由 systemd 直接托管前台进程，无需服务控制宿主。
    return runner(argc, argv);
}

#endif

} // namespace Autostart
