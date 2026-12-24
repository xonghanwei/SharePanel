#pragma once

#include <QJsonObject>
#include <QMainWindow>
#include <QString>

class QLabel;
class QPlainTextEdit;
class QTableWidget;
class QTimer;

namespace syncplayer::manager {

class ManagerService;

// 管理端窗口：多客户端、多程序启停/升级，多文件上传下载与共享库。
class ManagerWindow final : public QMainWindow {
    Q_OBJECT

public:
    explicit ManagerWindow(ManagerService& service, QWidget* parent = nullptr);

private:
    void buildUi();
    void refreshClients();
    void refreshShared();
    void refreshTasks();
    void appendLog(const QString& text);
    void onStart();
    void onStop();
    void onRestart();
    void onDownloadFromClient();
    void onUploadToClient();
    void onUpgrade();
    void onRollback();
    void onImportShared();
    void onDeleteShared();
    void onSaveShared();
    QString selectedDeviceId() const;
    QString selectedAppId() const;
    bool requireSelection(QString* deviceId, QString* appId);
    void sendCommand(const QString& type, const QJsonObject& payload);

    ManagerService& service_;
    QTableWidget* clientTable_ = nullptr;
    QTableWidget* sharedTable_ = nullptr;
    QTableWidget* taskTable_ = nullptr;
    QPlainTextEdit* logView_ = nullptr;
    QLabel* statusLabel_ = nullptr;
    QTimer* timer_ = nullptr;
};

} // namespace syncplayer::manager
