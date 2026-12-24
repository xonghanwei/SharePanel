#include "ProcessControl.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QList>
#include <QProcess>
#include <QStringList>
#include <QThread>

#if defined(Q_OS_WIN)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#include <windows.h>
#include <tlhelp32.h>
#include <winver.h>
#elif defined(Q_OS_LINUX)
#include <csignal>
#include <dirent.h>
#include <unistd.h>
#endif

namespace syncplayer::manager {

namespace {

#if defined(Q_OS_WIN)
QList<DWORD> findPids(const QString& exePath, const QString& processName)
{
    Q_UNUSED(exePath);
    QList<DWORD> pids;
    const QString wantedName = processName.toLower();
    if (wantedName.isEmpty()) {
        return pids;
    }
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) {
        return pids;
    }
    PROCESSENTRY32W entry = {};
    entry.dwSize = sizeof(entry);
    if (Process32FirstW(snapshot, &entry)) {
        do {
            const QString name = QString::fromWCharArray(entry.szExeFile).toLower();
            if (name == wantedName) {
                pids.append(entry.th32ProcessID);
            }
        } while (Process32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return pids;
}

BOOL CALLBACK closeWindowForPid(HWND window, LPARAM param)
{
    const auto* target = reinterpret_cast<const QList<DWORD>*>(param);
    DWORD pid = 0;
    GetWindowThreadProcessId(window, &pid);
    if (target->contains(pid)) {
        PostMessageW(window, WM_CLOSE, 0, 0);
    }
    return TRUE;
}

bool terminatePid(DWORD pid)
{
    HANDLE handle = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid);
    if (handle == nullptr) {
        return false;
    }
    const bool ok = TerminateProcess(handle, 0) != FALSE;
    WaitForSingleObject(handle, 3000);
    CloseHandle(handle);
    return ok;
}
#elif defined(Q_OS_LINUX)
QString normalizedPath(const QString& path)
{
    if (path.isEmpty()) {
        return {};
    }
    return QDir::cleanPath(QFileInfo(path).absoluteFilePath());
}

QList<qint64> findPids(const QString& exePath, const QString& processName)
{
    QList<qint64> pids;
    const QString wantedPath = normalizedPath(exePath);
    DIR* dir = opendir("/proc");
    if (dir == nullptr) {
        return pids;
    }
    while (dirent* entry = readdir(dir)) {
        bool ok = false;
        const qint64 pid = QString::fromLatin1(entry->d_name).toLongLong(&ok);
        if (!ok || pid <= 0) {
            continue;
        }
        const QString link = QStringLiteral("/proc/%1/exe").arg(pid);
        const QString target = QFileInfo(link).symLinkTarget();
        if (target.isEmpty()) {
            continue;
        }
        const QString name = QFileInfo(target).fileName();
        bool matched = !processName.isEmpty() && name == processName;
        if (!matched && !wantedPath.isEmpty()) {
            matched = QDir::cleanPath(target) == wantedPath;
        }
        if (matched) {
            pids.append(pid);
        }
    }
    closedir(dir);
    return pids;
}
#endif

} // namespace

ProcessStatus ProcessControl::query(const QString& exePath, const QString& processName)
{
    ProcessStatus status;
#if defined(Q_OS_WIN)
    const QList<DWORD> pids = findPids(exePath, processName);
    if (!pids.isEmpty()) {
        status.running = true;
        status.pid = pids.first();
    }
#elif defined(Q_OS_LINUX)
    const QList<qint64> pids = findPids(exePath, processName);
    if (!pids.isEmpty()) {
        status.running = true;
        status.pid = pids.first();
    }
#else
    Q_UNUSED(exePath);
    Q_UNUSED(processName);
#endif
    return status;
}

bool ProcessControl::start(const QString& exePath, const QString& arguments,
                           const QString& workDir, QString* error)
{
    if (exePath.isEmpty() || !QFileInfo::exists(exePath)) {
        if (error != nullptr) {
            *error = QStringLiteral("程序路径不存在: %1").arg(exePath);
        }
        return false;
    }
    QStringList args;
#if QT_VERSION >= QT_VERSION_CHECK(5, 15, 0)
    args = QProcess::splitCommand(arguments);
#else
    args = arguments.split(QLatin1Char(' '), Qt::SkipEmptyParts);
#endif
    const QString directory = workDir.isEmpty() ? QFileInfo(exePath).absolutePath() : workDir;
    if (!QProcess::startDetached(exePath, args, directory)) {
        if (error != nullptr) {
            *error = QStringLiteral("启动进程失败: %1").arg(exePath);
        }
        return false;
    }
    return true;
}

bool ProcessControl::stop(const QString& exePath, const QString& processName, QString* error)
{
#if defined(Q_OS_WIN)
    const QList<DWORD> pids = findPids(exePath, processName);
    if (pids.isEmpty()) {
        return true;
    }
    EnumWindows(closeWindowForPid, reinterpret_cast<LPARAM>(&pids));
    for (int attempt = 0; attempt < 15; ++attempt) {
        if (findPids(exePath, processName).isEmpty()) {
            return true;
        }
        QThread::msleep(200);
    }
    bool ok = true;
    for (DWORD pid : findPids(exePath, processName)) {
        ok = terminatePid(pid) && ok;
    }
    if (!ok && error != nullptr) {
        *error = QStringLiteral("结束进程失败");
    }
    return ok;
#elif defined(Q_OS_LINUX)
    const QList<qint64> pids = findPids(exePath, processName);
    if (pids.isEmpty()) {
        return true;
    }
    for (qint64 pid : pids) {
        ::kill(static_cast<pid_t>(pid), SIGTERM);
    }
    for (int attempt = 0; attempt < 15; ++attempt) {
        if (findPids(exePath, processName).isEmpty()) {
            return true;
        }
        QThread::msleep(200);
    }
    for (qint64 pid : findPids(exePath, processName)) {
        ::kill(static_cast<pid_t>(pid), SIGKILL);
    }
    return true;
#else
    Q_UNUSED(exePath);
    Q_UNUSED(processName);
    if (error != nullptr) {
        *error = QStringLiteral("当前平台不支持结束进程");
    }
    return false;
#endif
}

QString ProcessControl::fileVersion(const QString& exePath)
{
#if defined(Q_OS_WIN)
    if (exePath.isEmpty()) {
        return {};
    }
    DWORD ignored = 0;
    const DWORD size = GetFileVersionInfoSizeW(
        reinterpret_cast<LPCWSTR>(exePath.utf16()), &ignored);
    if (size == 0) {
        return {};
    }
    QByteArray buffer(static_cast<int>(size), '\0');
    if (!GetFileVersionInfoW(reinterpret_cast<LPCWSTR>(exePath.utf16()), 0, size,
                             buffer.data())) {
        return {};
    }
    VS_FIXEDFILEINFO* info = nullptr;
    UINT infoSize = 0;
    if (!VerQueryValueW(buffer.data(), L"\\", reinterpret_cast<void**>(&info), &infoSize) ||
        info == nullptr) {
        return {};
    }
    return QStringLiteral("%1.%2.%3.%4")
        .arg(HIWORD(info->dwFileVersionMS))
        .arg(LOWORD(info->dwFileVersionMS))
        .arg(HIWORD(info->dwFileVersionLS))
        .arg(LOWORD(info->dwFileVersionLS));
#else
    Q_UNUSED(exePath);
    return QStringLiteral("unknown");
#endif
}

QString ProcessControl::sha256(const QString& filePath)
{
    QFile file(filePath);
    if (!file.open(QIODevice::ReadOnly)) {
        return {};
    }
    QCryptographicHash hash(QCryptographicHash::Sha256);
    if (!hash.addData(&file)) {
        return {};
    }
    return QString::fromLatin1(hash.result().toHex());
}

} // namespace syncplayer::manager
