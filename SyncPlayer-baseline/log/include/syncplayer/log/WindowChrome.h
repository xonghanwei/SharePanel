#pragma once

#include <QObject>

class QApplication;
class QWidget;

namespace syncplayer::log {

// 应用级窗口装饰器：监听所有顶层窗口的显示，自动套用无边框 + 自绘标题栏。
// 已经自带无边框顶栏的窗口（主窗口、素材库）会按 FrameLess 标记跳过，行为保持不变。
// 颜色全部取自 QPalette（由 ThemeManager 按皮肤设置），不写死。
class WindowChrome final : public QObject {
public:
    static void install(QApplication& app);
    // 皮肤切换后刷新已装饰窗口的边框与标题栏。
    static void refresh();

    ~WindowChrome() override;

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;

private:
    explicit WindowChrome(QObject* parent = nullptr);

    void decorate(QWidget* window);
    static void applyNativeDarkTitle(QWidget* window);
    static bool isMessageLikeWindow(const QWidget* window);
};

} // namespace syncplayer::log
