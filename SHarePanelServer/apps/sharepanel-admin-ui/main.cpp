#include <QApplication>
#include <QCoreApplication>

#include "AdminConsoleWindow.h"

int main(int argc, char** argv) {
    QApplication app(argc, argv);
    QCoreApplication::setOrganizationName(QStringLiteral("SharePanel"));
    QCoreApplication::setApplicationName(QStringLiteral("sharepanel-admin-ui"));
    AdminConsoleWindow window;
    window.show();
    return app.exec();
}
