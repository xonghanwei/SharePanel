#include <QApplication>

#include "batchwindow.h"

int main(int argc, char *argv[])
{
    QApplication app(argc, argv);
    QApplication::setApplicationName(QStringLiteral("FileTransferTestUI"));
    QApplication::setApplicationVersion(QStringLiteral("1.0.0"));

    BatchWindow window;
    window.show();

    return app.exec();
}
