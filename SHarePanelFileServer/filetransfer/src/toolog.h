#pragma once

#include <QDateTime>
#include <QString>
#include <cstdio>

#ifdef Q_OS_WIN
#include <windows.h>
#endif

/** 控制台输出：stdout 用于状态/进度，stderr 用于错误与调试（统一按 UTF-8 输出） */
namespace Tools {

/** Windows 控制台切换为 UTF-8 代码页，避免中文输出乱码；其他平台为空实现 */
inline void setupConsole()
{
#ifdef Q_OS_WIN
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
#endif
}

inline QString stamp() { return QDateTime::currentDateTime().toString(QStringLiteral("HH:mm:ss")); }

inline void info(const QString &text)
{
    fprintf(stdout, "[%s] %s\n", qPrintable(stamp()), text.toUtf8().constData());
    fflush(stdout);
}

inline void warn(const QString &text)
{
    fprintf(stdout, "[%s] 警告：%s\n", qPrintable(stamp()), text.toUtf8().constData());
    fflush(stdout);
}

inline void error(const QString &text)
{
    fprintf(stderr, "[%s] 错误：%s\n", qPrintable(stamp()), text.toUtf8().constData());
    fflush(stderr);
}

inline void debug(bool enabled, const QString &text)
{
    if (!enabled)
        return;
    fprintf(stderr, "[%s] DEBUG: %s\n", qPrintable(stamp()), text.toUtf8().constData());
    fflush(stderr);
}

/** 进度行使用 \r 覆盖刷新，调用方在结束时调用 progressEnd() */
inline void progress(const QString &text)
{
    fprintf(stdout, "\r%s", text.toUtf8().constData());
    fflush(stdout);
}

inline void progressEnd() { fprintf(stdout, "\n"); fflush(stdout); }

} // namespace Tools
