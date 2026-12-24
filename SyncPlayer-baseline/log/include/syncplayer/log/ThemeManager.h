#pragma once

#include <QList>
#include <QString>

class QApplication;

namespace syncplayer::log {

struct ThemeInfo {
    QString id;
    QString name;
    QString description;
};

// 统一皮肤管理：三端共用同一套 QSS，选择结果写入 QSettings 持久化。
// 皮肤资源内嵌在 sp_log 的 qrc 中（:/skins/*.qss）。
class ThemeManager {
public:
    static QList<ThemeInfo> themes();
    static QString currentThemeId();
    static void setCurrentThemeId(const QString& id);

    // 应用皮肤；id 为空时使用上次保存的选择（默认深色）。
    static void apply(QApplication& app, const QString& id = QString());
    static QString stylesheet(const QString& id);

private:
    static QString normalize(const QString& id);
};

} // namespace syncplayer::log
