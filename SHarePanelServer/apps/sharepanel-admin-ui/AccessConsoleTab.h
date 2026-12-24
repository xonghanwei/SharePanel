#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QUrl>
#include <QWidget>

#include <functional>

class QLabel;
class QPlainTextEdit;
class QPushButton;
class QTableWidget;
class QTimer;

// Aggregate view of the access-server Web console inside the desktop UI.
// Shares the exact same /api/* endpoints as the Web page so both views stay
// consistent: online clients, client/server online-offline events, links to
// every server Web/UI console, and supervised process start/exit controls.
class AccessConsoleTab final : public QWidget {
public:
    explicit AccessConsoleTab(QWidget* parent = nullptr);

    void setEndpoint(const QUrl& url);
    void setCredentials(const QString& account, const QString& password);
    void refresh();
    QString statusText() const;

private:
    void buildUi();
    void ensureLoggedIn(const std::function<void()>& onReady);
    void requestJson(const QString& path,
                     const std::function<void(const QJsonObject&)>& onSuccess);
    void postJson(const QString& path, const QJsonObject& body,
                  const std::function<void(const QJsonObject&, bool)>& onDone);
    void loadClients();
    void loadEvents();
    void loadLinks();
    void loadProcesses();
    void setStatus(const QString& text, bool error = false);
    void launchDesktopUi(int row);

    QUrl endpoint_;
    QString account_;
    QString password_;
    QJsonArray links_;
    bool authenticated_ = false;
    QNetworkAccessManager network_;
    QTimer* refreshTimer_ = nullptr;
    QPushButton* openWebButton_ = nullptr;
    QPushButton* refreshButton_ = nullptr;
    QLabel* summaryLabel_ = nullptr;
    QLabel* statusLabel_ = nullptr;
    QTableWidget* clientsTable_ = nullptr;
    QPlainTextEdit* eventsView_ = nullptr;
    QTableWidget* linksTable_ = nullptr;
    QTableWidget* processesTable_ = nullptr;
};
