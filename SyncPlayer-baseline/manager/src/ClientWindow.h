#pragma once

#include <QMainWindow>

class QLabel;
class QPlainTextEdit;
class QTableWidget;
class QTimer;

namespace syncplayer::manager {

class ClientService;

// 设备端窗口：展示多个被管理程序的运行状态，支持本机启停与日志查看。
class ClientWindow final : public QMainWindow {
    Q_OBJECT

public:
    explicit ClientWindow(ClientService& service, QWidget* parent = nullptr);

private:
    void refresh();
    void appendLog(const QString& text);
    QString selectedAppId() const;

    ClientService& service_;
    QTableWidget* appTable_ = nullptr;
    QPlainTextEdit* logView_ = nullptr;
    QLabel* infoLabel_ = nullptr;
    QTimer* timer_ = nullptr;
};

} // namespace syncplayer::manager
