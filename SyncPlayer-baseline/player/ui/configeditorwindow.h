#pragma once

#include <QPoint>
#include <QString>
#include <QWidget>

class QLabel;
class QPlainTextEdit;

// 配置文件编辑器：漂浮子窗口（无系统标题栏），直接编辑当前实例使用的 ini。
// 形态与播放列表面板一致：深色背景、同色系描边、可拖动、可缩放。
class ConfigEditorWindow final : public QWidget {
    Q_OBJECT

public:
    explicit ConfigEditorWindow(QWidget* parent = nullptr);

    // 载入并显示指定配置文件；路径为空时只提示“找不到配置文件”。
    void openFor(const QString& path);

protected:
    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;

private:
    void load();
    void save();

    QString path_;
    QLabel* pathLabel_ = nullptr;
    QLabel* statusLabel_ = nullptr;
    QPlainTextEdit* editor_ = nullptr;
    bool placed_ = false;
    bool dragging_ = false;
    QPoint dragOffset_;
};
