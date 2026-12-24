#include <QApplication>
#include <QCommandLineOption>
#include <QCommandLineParser>
#include <QCoreApplication>
#include <QTimer>
#include <QUrl>
#include <iostream>

#include "AccessConsoleTab.h"
#include "AdminConsoleWindow.h"
#include "SharePanel/Runtime/SoftwareWatchdog.h"
#include "SharePanel/Supervisor/SupervisorControl.h"

int main(int argc, char** argv) {
    QApplication app(argc, argv);
    QCoreApplication::setOrganizationName(QStringLiteral("SharePanel"));
    QCoreApplication::setApplicationName(QStringLiteral("sharepanel-admin-ui"));

    QCommandLineParser parser;
    parser.setApplicationDescription(
        QStringLiteral("SharePanel access server super administrator desktop console"));
    parser.addHelpOption();
    sc::addSoftwareWatchdogOptions(parser);
    QCommandLineOption consoleUrlOption(
        QStringLiteral("console-url"),
        QStringLiteral("Access server Web console URL"),
        QStringLiteral("url"),
        qEnvironmentVariableIsSet("SHAREPANEL_ADMIN_CONSOLE_URL")
            ? qEnvironmentVariable("SHAREPANEL_ADMIN_CONSOLE_URL")
            : QStringLiteral("http://127.0.0.1:18080/"));
    QCommandLineOption selfTestOption(
        QStringLiteral("self-test-ms"),
        QStringLiteral("Print UI_READY diagnostics after N milliseconds (0 disables)"),
        QStringLiteral("ms"), QStringLiteral("0"));
    parser.addOption(consoleUrlOption);
    parser.addOption(selfTestOption);
    parser.process(app);

    const QUrl consoleUrl(parser.value(consoleUrlOption));
    AdminConsoleWindow window(nullptr, consoleUrl);
    sc::supervisor::SupervisorControl::attach(
        app, {}, [&window](bool visible) {
            window.setVisible(visible);
            std::cout << "UI_READY visibility=" << (visible ? "show" : "hide")
                      << std::endl;
        });
    window.show();

    bool ok = false;
    const int selfTestMs = parser.value(selfTestOption).toInt(&ok);
    if (ok && selfTestMs >= 0) {
        QTimer::singleShot(selfTestMs, &app, [&app, &window, consoleUrl, selfTestMs]() {
            std::cout << "UI_READY console=" << consoleUrl.toString().toStdString()
                      << " status=" << window.statusText().toStdString() << std::endl;
            if (selfTestMs > 0) {
                app.quit();
            }
        });
    }
    auto watchdog = sc::startSoftwareWatchdog(
        parser, QStringLiteral("接入服务器聚合监控界面"), &app);
    return app.exec();
}
