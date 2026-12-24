#pragma once

#include <QDialog>

#include "syncplayer/log/Log.h"

class QComboBox;
class QDateTimeEdit;
class QLabel;
class QLineEdit;
class QPushButton;
class QTableWidget;
class QTimer;

namespace syncplayer::log {

// 统一日志查看窗口：按级别/模块/时间区间/关键字筛选，支持导出。
// 三端复用同一实现。
class LogWindow final : public QDialog {
    Q_OBJECT

public:
    explicit LogWindow(QWidget* parent = nullptr);

    // 便捷入口：创建并显示（非模态）。
    static LogWindow* open(QWidget* parent = nullptr);

    void reload();

protected:
    void showEvent(QShowEvent* event) override;
    void closeEvent(QCloseEvent* event) override;

private:
    void buildUi();
    Filter currentFilter() const;
    void appendRow(const Record& record);
    void refreshModules();
    void updateTimeEditors();
    void exportRecords();
    bool matchesCurrentFilter(const Record& record) const;

    QComboBox* levelBox_ = nullptr;
    QComboBox* moduleBox_ = nullptr;
    QComboBox* rangeBox_ = nullptr;
    QDateTimeEdit* sinceEdit_ = nullptr;
    QDateTimeEdit* untilEdit_ = nullptr;
    QLineEdit* searchEdit_ = nullptr;
    QTableWidget* table_ = nullptr;
    QLabel* summaryLabel_ = nullptr;
    QPushButton* refreshButton_ = nullptr;
    QPushButton* exportButton_ = nullptr;
    QPushButton* clearButton_ = nullptr;
};

} // namespace syncplayer::log
