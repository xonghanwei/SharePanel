#include <QApplication>
#include <QMessageBox>
#include <QStringList>

#include <cstdio>

#include "ClientService.h"
#include "ClientWebServer.h"
#include "ClientWindow.h"
#include "ManagerConfig.h"
#include "ManagerService.h"
#include "ManagerWindow.h"

using namespace syncplayer::manager;

int main(int argc, char** argv)
{
    QApplication app(argc, argv);
    QApplication::setApplicationName(QStringLiteral("sp_manager"));
    QApplication::setOrganizationName(QStringLiteral("SyncPlayer"));

    QString configPath = QStringLiteral("manager.ini");
    QString modeOverride;
    const QStringList arguments = app.arguments();
    for (int i = 1; i < arguments.size(); ++i) {
        if (arguments[i] == QLatin1String("--config") && i + 1 < arguments.size()) {
            configPath = arguments[++i];
        } else if (arguments[i] == QLatin1String("--mode") && i + 1 < arguments.size()) {
            modeOverride = arguments[++i];
        }
    }

    QString error;
    ManagerConfig config = ManagerConfig::load(configPath, &error);
    if (!error.isEmpty()) {
        std::fprintf(stderr, "%s\n", error.toUtf8().constData());
        QMessageBox::critical(nullptr, QStringLiteral("sp_manager"), error);
        return 1;
    }
    if (!modeOverride.isEmpty()) {
        config.mode = modeOverride.trimmed().toLower();
    }

    if (config.mode == QLatin1String("client")) {
        ClientService service(config);
        if (!service.start(&error)) {
            QMessageBox::critical(nullptr, QStringLiteral("SyncPlayer 设备端"), error);
            return 1;
        }
        ClientWebServer web(service, config);
        if (!web.start(&error)) {
            std::fprintf(stderr, "web start failed: %s\n", error.toUtf8().constData());
        }
        ClientWindow window(service);
        window.show();
        return app.exec();
    }

    ManagerService service(config);
    if (!service.start(&error)) {
        QMessageBox::critical(nullptr, QStringLiteral("SyncPlayer 管理端"), error);
        return 1;
    }
    ManagerWindow window(service);
    window.show();
    return app.exec();
}
