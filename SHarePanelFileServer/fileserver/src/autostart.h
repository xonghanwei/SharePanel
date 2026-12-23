#pragma once

#include <QString>
#include <QStringList>

#include <functional>

/**
 * 开机自启动 / 后台常驻管理。
 *
 * - Windows：注册为 SCM 服务（自动启动 + 崩溃自动重启 + 延迟启动），
 *   服务模式下由 SCM 以 `--service-run` 拉起同一个可执行文件。
 * - Linux（含 ARM64）：生成 systemd 单元（Restart=always），root 写
 *   /etc/systemd/system，普通用户写 ~/.config/systemd/user。
 * - Android：不走这里，由 APK 内的开机广播 + 前台服务实现（见 README）。
 */
namespace Autostart {

struct Status {
    bool supported = false;   // 当前平台是否支持本模块的自启动
    bool installed = false;   // 自启动项是否已安装
    bool running = false;     // 服务当前是否处于运行状态
    QString serviceName;      // 服务名 / systemd 单元名
    QString definition;       // 服务定义（Windows 命令行或 systemd 单元路径）
    QString detail;           // 面向用户的说明
};

QString defaultServiceName();

/** 去掉安装/卸载/状态查询等控制类参数，留下常驻运行所需的参数 */
QStringList sanitizeArguments(const QStringList &arguments);

/** 服务没有控制台：Windows 服务默认日志文件（exe 同级的 logs 目录） */
QString defaultLogFile();

/** 服务模式是否由 SCM 拉起（仅 Windows 生效） */
bool isServiceRunRequested(int argc, char **argv);

int install(const QString &serviceName, const QStringList &arguments, bool startNow,
            QString *message);
int uninstall(const QString &serviceName, QString *message);
Status query(const QString &serviceName);

using Runner = std::function<int(int, char **)>;
using StopHandler = std::function<void()>;

/**
 * 以「服务宿主」身份运行：Windows 走 StartServiceCtrlDispatcher；
 * 其它平台直接调用 runner（systemd 里 Type=simple 不需要特殊宿主）。
 * argc/argv 用于「不是由 SCM 拉起」时的回退（例如命令行手动加 --service-run）。
 */
int runAsService(int argc, char **argv, const Runner &runner,
                 const StopHandler &stopHandler);

} // namespace Autostart
