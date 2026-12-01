#pragma once

#include <cstdint>
#include <memory>

#include <QList>
#include <QMainWindow>
#include <QString>

#include "SharePanel/Net/LocalClient.h"
#include "SharePanel/Net/LocalServer.h"

class QComboBox;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QPushButton;
class QSpinBox;
class QTimer;

namespace Ui {

struct MainWindowWidgets {
    QSpinBox* serverPort = nullptr;
    QPushButton* startServerButton = nullptr;
    QPushButton* stopServerButton = nullptr;
    QLabel* serverState = nullptr;

    QPushButton* connectA = nullptr;
    QPushButton* connectB = nullptr;
    QLineEdit* scopeA = nullptr;
    QLineEdit* scopeB = nullptr;

    QComboBox* deliveryMode = nullptr;
    QSpinBox* targetId = nullptr;
    QSpinBox* groupId = nullptr;
    QSpinBox* destinationId = nullptr;
    QComboBox* payloadSize = nullptr;
    QSpinBox* messageCount = nullptr;
    QSpinBox* intervalUs = nullptr;
    QSpinBox* batchSize = nullptr;
    QPushButton* sendButton = nullptr;
    QPushButton* stopSendButton = nullptr;

    QComboBox* priorityLevel = nullptr;
    QSpinBox* priorityDataSize = nullptr;
    QPushButton* bidA = nullptr;
    QPushButton* bidB = nullptr;
    QPushButton* sendGrantedA = nullptr;
    QPushButton* sendGrantedB = nullptr;

    QLabel* stats = nullptr;
    QPlainTextEdit* log = nullptr;
};

} // namespace Ui

class MainWindow : public QMainWindow {
public:
    explicit MainWindow(QWidget* parent = nullptr);
    ~MainWindow() override;

private:
    void buildUi();
    void appendLog(const QString& line);
    void refreshStats();
    void startServer();
    void stopServer();
    void connectClients();
    void startSend();
    void stopSend();
    void sendBatch();
    void requestPriorityA();
    void requestPriorityB();
    void sendGrantedA();
    void sendGrantedB();
    void onPriorityResult(std::uint32_t clientId,
                          const sc::priority::PriorityResult& result);
    static QList<std::uint32_t> parseScopes(const QString& text);

    Ui::MainWindowWidgets ui;
    sc::LocalServer server_;
    std::unique_ptr<sc::LocalClient> clientA_;
    std::unique_ptr<sc::LocalClient> clientB_;
    QTimer* sendTimer_ = nullptr;
    QTimer* statsTimer_ = nullptr;
    std::uint64_t remaining_ = 0;
    std::uint64_t sent_ = 0;
};
