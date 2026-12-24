#include "syncplayer/log/ThemeManager.h"

#include "syncplayer/log/WindowChrome.h"

#include <QApplication>
#include <QColor>
#include <QFile>
#include <QPalette>
#include <QSettings>

// qrc 编译在静态库中，若没有符号引用会被链接器丢弃；这里显式初始化。
static void spInitSkinResources()
{
    Q_INIT_RESOURCE(skins);
}

static void ensureSkinResources()
{
    static const bool initialized = [] {
        spInitSkinResources();
        return true;
    }();
    (void)initialized;
}

namespace syncplayer::log {
namespace {

const char* kThemeKey = "ui/theme";

// 应用级调色板：与各皮肤 QSS 的主色保持一致，供原生控件与自绘标题栏使用。
QPalette paletteFor(const QString& theme)
{
    struct Colors {
        const char* window;
        const char* windowText;
        const char* base;
        const char* alternateBase;
        const char* button;
        const char* highlight;
        const char* highlightedText;
        const char* toolTipBase;
        const char* toolTipText;
        const char* mid;
    };
    static const Colors dark{
        "#111823", "#dbe4f3", "#0f1620", "#161e2d", "#161e2d",
        "#3d8bfd", "#ffffff", "#1b2436", "#e8f0ff", "#2f3d55"};
    static const Colors ocean{
        "#07222a", "#d6f1f4", "#0b2b33", "#0d3640", "#0b2b33",
        "#16c1c8", "#04222a", "#0d3640", "#e9ffff", "#14424c"};
    static const Colors light{
        "#f4f6fa", "#1f2733", "#ffffff", "#eef2f8", "#eef2f8",
        "#2f6fed", "#ffffff", "#ffffff", "#1f2733", "#c9d3e0"};

    const Colors& c = theme == QStringLiteral("light")
        ? light
        : (theme == QStringLiteral("ocean") ? ocean : dark);

    QPalette palette;
    palette.setColor(QPalette::Window, QColor(c.window));
    palette.setColor(QPalette::WindowText, QColor(c.windowText));
    palette.setColor(QPalette::Base, QColor(c.base));
    palette.setColor(QPalette::AlternateBase, QColor(c.alternateBase));
    palette.setColor(QPalette::Text, QColor(c.windowText));
    palette.setColor(QPalette::Button, QColor(c.button));
    palette.setColor(QPalette::ButtonText, QColor(c.windowText));
    palette.setColor(QPalette::Highlight, QColor(c.highlight));
    palette.setColor(QPalette::HighlightedText, QColor(c.highlightedText));
    palette.setColor(QPalette::ToolTipBase, QColor(c.toolTipBase));
    palette.setColor(QPalette::ToolTipText, QColor(c.toolTipText));
    palette.setColor(QPalette::Mid, QColor(c.mid));
    palette.setColor(QPalette::Light, QColor(c.window));
    palette.setColor(QPalette::Dark, QColor(c.base));
    palette.setColor(QPalette::Disabled, QPalette::Text, QColor(c.mid));
    palette.setColor(QPalette::Disabled, QPalette::WindowText, QColor(c.mid));
    palette.setColor(QPalette::Disabled, QPalette::ButtonText, QColor(c.mid));
    return palette;
}

} // namespace

QList<ThemeInfo> ThemeManager::themes()
{
    return {
        {QStringLiteral("dark"), QStringLiteral("深色"),
         QStringLiteral("深蓝夜色，适合暗场环境")},
        {QStringLiteral("light"), QStringLiteral("浅色"),
         QStringLiteral("明亮清爽，适合日常办公")},
        {QStringLiteral("ocean"), QStringLiteral("海洋"),
         QStringLiteral("青碧海色，适合舞台氛围")},
    };
}

QString ThemeManager::normalize(const QString& id)
{
    const QString value = id.trimmed().toLower();
    for (const ThemeInfo& theme : themes()) {
        if (theme.id == value) {
            return value;
        }
    }
    return QStringLiteral("dark");
}

QString ThemeManager::currentThemeId()
{
    const QSettings settings;
    return normalize(settings.value(QString::fromLatin1(kThemeKey)).toString());
}

void ThemeManager::setCurrentThemeId(const QString& id)
{
    QSettings settings;
    settings.setValue(QString::fromLatin1(kThemeKey), normalize(id));
}

QString ThemeManager::stylesheet(const QString& id)
{
    ensureSkinResources();
    const QString theme = normalize(id);
    QFile file(QStringLiteral(":/skins/%1.qss").arg(theme));
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
        return QString();
    }
    return QString::fromUtf8(file.readAll());
}

void ThemeManager::apply(QApplication& app, const QString& id)
{
    const QString theme = id.trimmed().isEmpty() ? currentThemeId() : normalize(id);
    // 先设调色板再套样式，保证原生控件与自绘标题栏取到同一套颜色。
    app.setPalette(paletteFor(theme));
    const QString qss = stylesheet(theme);
    if (!qss.isEmpty()) {
        app.setStyleSheet(qss);
    }
    if (!id.trimmed().isEmpty()) {
        setCurrentThemeId(theme);
    }
    // 应用级窗口装饰：任何顶层窗口显示时自动套自绘标题栏。
    WindowChrome::install(app);
    WindowChrome::refresh();
}

} // namespace syncplayer::log
