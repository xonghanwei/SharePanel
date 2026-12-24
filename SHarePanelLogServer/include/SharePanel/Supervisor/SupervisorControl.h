#pragma once

#include <QByteArray>
#include <QCoreApplication>
#include <QHostAddress>
#include <QJsonDocument>
#include <QJsonObject>
#include <QObject>
#include <QString>
#include <QTcpSocket>
#include <QTimer>

#include <functional>

namespace sc {
namespace supervisor {

// Client side of the supervisor control protocol.
//
// When the process is launched by sharepanel-supervisor these variables are
// injected automatically:
//   SHAREPANEL_SUPERVISOR_CHANNEL=127.0.0.1:<port>
//   SHAREPANEL_SUPERVISOR_PROCESS=<name>
//   SHAREPANEL_SUPERVISOR_TOKEN=<hex>
//
// Call SupervisorControl::attach(app) once during startup. On receiving
// {"kind":"shutdown",...} the process quits cleanly via app.quit(), or invokes
// the optional onShutdown callback for custom shutdown sequencing.
//
// Desktop UI processes can pass an onUiVisibility callback to show/hide their
// window when the supervisor sends {"kind":"ui.visibility","visible":...}.
// The callback enables uiCapable in the registration message by default.
// When started outside the supervisor, attach() is a no-op.
class SupervisorControl final : public QObject {
public:
    static SupervisorControl* attach(
        QCoreApplication& app,
        std::function<void(const QString& reason)> onShutdown = {},
        std::function<void(bool visible)> onUiVisibility = {},
        bool uiCapable = false) {
        const QByteArray channel = qgetenv("SHAREPANEL_SUPERVISOR_CHANNEL");
        const QByteArray process = qgetenv("SHAREPANEL_SUPERVISOR_PROCESS");
        const QByteArray token = qgetenv("SHAREPANEL_SUPERVISOR_TOKEN");
        if (channel.isEmpty() || process.isEmpty() || token.isEmpty()) {
            return nullptr;
        }
        const int colon = channel.lastIndexOf(':');
        if (colon <= 0) {
            return nullptr;
        }
        bool portOk = false;
        const quint16 port = static_cast<quint16>(channel.mid(colon + 1).toUShort(&portOk));
        if (!portOk || port == 0) {
            return nullptr;
        }
        const QString host = QString::fromUtf8(channel.left(colon));
        const bool declaredUiCapable =
            uiCapable || static_cast<bool>(onUiVisibility);
        auto* control = new SupervisorControl(
            app, host, port, QString::fromUtf8(process),
            QString::fromUtf8(token), std::move(onShutdown),
            std::move(onUiVisibility), declaredUiCapable);
        control->connectToSupervisor();
        return control;
    }

private:
    SupervisorControl(QCoreApplication& app, QString host, quint16 port,
                      QString process, QString token,
                      std::function<void(const QString& reason)> onShutdown,
                      std::function<void(bool visible)> onUiVisibility,
                      bool uiCapable)
        : QObject(&app),
          app_(app),
          host_(std::move(host)),
          port_(port),
          process_(std::move(process)),
          token_(std::move(token)),
          onShutdown_(std::move(onShutdown)),
          onUiVisibility_(std::move(onUiVisibility)),
          uiCapable_(uiCapable) {
        socket_ = new QTcpSocket(this);
        connect(socket_, &QTcpSocket::connected, this, [this]() {
            send(QJsonObject{{QStringLiteral("kind"), QStringLiteral("register")},
                             {QStringLiteral("process"), process_},
                             {QStringLiteral("token"), token_},
                             {QStringLiteral("uiCapable"), uiCapable_}});
        });
        connect(socket_, &QTcpSocket::readyRead, this, [this]() { onReadyRead(); });
        connect(socket_, &QTcpSocket::disconnected, this, [this]() {
            reconnectTimer_.start(1000);
        });
        connect(socket_, &QTcpSocket::errorOccurred, this, [this]() {
            reconnectTimer_.start(1000);
        });
        reconnectTimer_.setSingleShot(true);
        connect(&reconnectTimer_, &QTimer::timeout, this,
                [this]() { connectToSupervisor(); });
    }

    void connectToSupervisor() {
        if (socket_->state() == QAbstractSocket::UnconnectedState) {
            socket_->connectToHost(host_, port_);
        }
    }

    void send(const QJsonObject& object) {
        if (socket_->state() != QAbstractSocket::ConnectedState) {
            return;
        }
        socket_->write(QJsonDocument(object).toJson(QJsonDocument::Compact) + "\n");
        socket_->flush();
    }

    void onReadyRead() {
        buffer_ += socket_->readAll();
        int newline = buffer_.indexOf('\n');
        while (newline >= 0) {
            const QByteArray line = buffer_.left(newline).trimmed();
            buffer_.remove(0, newline + 1);
            if (!line.isEmpty()) {
                handleLine(line);
            }
            newline = buffer_.indexOf('\n');
        }
    }

    void handleLine(const QByteArray& line) {
        QJsonParseError error;
        const QJsonDocument doc = QJsonDocument::fromJson(line, &error);
        if (error.error != QJsonParseError::NoError || !doc.isObject()) {
            return;
        }
        const QJsonObject object = doc.object();
        if (object.value(QStringLiteral("token")).toString() != token_ ||
            object.value(QStringLiteral("process")).toString() != process_) {
            return;
        }
        const QString kind = object.value(QStringLiteral("kind")).toString();
        if (kind == QLatin1String("shutdown")) {
            const QString reason = object.value(QStringLiteral("reason")).toString();
            send(QJsonObject{{QStringLiteral("kind"), QStringLiteral("shutdown.ack")},
                             {QStringLiteral("process"), process_},
                             {QStringLiteral("token"), token_}});
            // Defer the quit so the ack is flushed first and the socket callback
            // does not destroy its own event loop synchronously.
            QTimer::singleShot(0, &app_, [this, reason]() {
                if (onShutdown_) {
                    onShutdown_(reason);
                } else {
                    app_.quit();
                }
            });
        } else if (kind == QLatin1String("ui.visibility")) {
            const bool visible = object.value(QStringLiteral("visible")).toBool(true);
            bool applied = false;
            if (onUiVisibility_) {
                onUiVisibility_(visible);
                applied = true;
            }
            send(QJsonObject{{QStringLiteral("kind"), QStringLiteral("ui.visibility.ack")},
                             {QStringLiteral("process"), process_},
                             {QStringLiteral("token"), token_},
                             {QStringLiteral("visible"), visible},
                             {QStringLiteral("applied"), applied}});
        }
    }

    QCoreApplication& app_;
    QString host_;
    quint16 port_;
    QString process_;
    QString token_;
    std::function<void(const QString& reason)> onShutdown_;
    std::function<void(bool visible)> onUiVisibility_;
    bool uiCapable_ = false;
    QTcpSocket* socket_ = nullptr;
    QTimer reconnectTimer_;
    QByteArray buffer_;
};

} // namespace supervisor
} // namespace sc
