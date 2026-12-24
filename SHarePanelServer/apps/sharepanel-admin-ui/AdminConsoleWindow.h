#pragma once

#include <cstdint>
#include <vector>

#include <QMainWindow>
#include <QString>
#include <QStringList>
#include <QUrl>

#include "SharePanel/SDK/SharePanelServerSdk.h"

class AccessConsoleTab;

class QComboBox;
class QLabel;
class QLineEdit;
class QPushButton;
class QTableWidget;
class QTabWidget;
class QWidget;

class AdminConsoleWindow final : public QMainWindow {
public:
    explicit AdminConsoleWindow(QWidget* parent = nullptr,
                                const QUrl& consoleUrl = QUrl());
    ~AdminConsoleWindow() override;

    QString statusText() const;

private:
    void buildUi();
    QWidget* buildHeader();
    QWidget* buildConnectionCard();
    QWidget* buildProgramTypeTab();
    QWidget* buildGroupTab();
    QWidget* buildAccountTab();
    QTableWidget* createTable(const QStringList& headers, int stretchColumn);

    void connectDatabase();
    bool openDatabase(const sc::sdk::GroupServerOptions& options);
    void closeDatabase();
    bool ensureReady();
    void refreshAll();
    void refreshProgramTypes();
    void refreshGroups();
    void refreshAccounts();
    void updateActionStates();
    void updateConnectionBadge();
    QString defaultDatabasePath() const;
    QString programTypeLabel(std::uint32_t programTypeId) const;
    const sc::GroupInfo* findGroup(std::uint32_t groupId) const;
    const sc::ProgramTypeInfo* findProgramType(std::uint32_t programTypeId) const;
    void fillProgramTypeCombo(QComboBox* combo, bool includePlaceholder,
                              const QString& placeholder);
    QString selectedText(QTableWidget* table, int column) const;
    void selectRowByText(QTableWidget* table, int column, const QString& text);
    void setStatus(const QString& text, bool error = false);

    void createProgramType();
    void deleteSelectedProgramType();
    void createGroup();
    void modifySelectedGroupProgramType();
    void deleteSelectedGroup();
    void createClientAccount();
    void deleteSelectedClientAccount();

    sc::sdk::GroupAdminHandle admin_;
    bool connected_ = false;
    QString superAccount_;
    QString superPassword_;
    std::vector<sc::ProgramTypeInfo> programTypes_;
    std::vector<sc::GroupInfo> groups_;
    std::vector<sc::ClientAccountInfo> accounts_;

    QComboBox* driverCombo_ = nullptr;
    QLineEdit* dbPathEdit_ = nullptr;
    QLineEdit* pgHostEdit_ = nullptr;
    QLineEdit* pgPortEdit_ = nullptr;
    QLineEdit* pgDbEdit_ = nullptr;
    QLineEdit* pgUserEdit_ = nullptr;
    QComboBox* pgSslModeCombo_ = nullptr;
    QLineEdit* pgPasswordEdit_ = nullptr;
    QLineEdit* accountEdit_ = nullptr;
    QLineEdit* passwordEdit_ = nullptr;
    QPushButton* connectButton_ = nullptr;
    QLabel* connectionBadge_ = nullptr;
    QLabel* statusLabel_ = nullptr;
    QTabWidget* tabs_ = nullptr;
    AccessConsoleTab* accessConsoleTab_ = nullptr;

    QTableWidget* programTypeTable_ = nullptr;
    QLabel* programTypeEmptyLabel_ = nullptr;
    QPushButton* ptRefreshButton_ = nullptr;
    QPushButton* ptCreateButton_ = nullptr;
    QPushButton* ptDeleteButton_ = nullptr;

    QTableWidget* groupTable_ = nullptr;
    QLabel* groupEmptyLabel_ = nullptr;
    QLabel* groupHintLabel_ = nullptr;
    QPushButton* groupRefreshButton_ = nullptr;
    QPushButton* groupCreateButton_ = nullptr;
    QPushButton* groupModifyTypeButton_ = nullptr;
    QPushButton* groupDeleteButton_ = nullptr;

    QComboBox* accountGroupFilter_ = nullptr;
    QTableWidget* accountTable_ = nullptr;
    QLabel* accountEmptyLabel_ = nullptr;
    QLabel* accountHintLabel_ = nullptr;
    QPushButton* accountRefreshButton_ = nullptr;
    QPushButton* accountCreateButton_ = nullptr;
    QPushButton* accountDeleteButton_ = nullptr;
};
