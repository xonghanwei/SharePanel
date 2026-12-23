QT += core network
QT -= gui

CONFIG += c++17 shared
CONFIG -= app_bundle

TEMPLATE = lib
TARGET = FileServerLib
DEFINES += FILESERVERLIB_LIBRARY

# 产物统一放 bin/：
#   Windows → FileServerLib.dll + libFileServerLib.a（导入库）
#   Linux   → libFileServerLib.so.1.0.0 + libFileServerLib.so.1 / .so（符号链接）
#   Android → bin/android/<abi>/libFileServerLib_<abi>.so
DESTDIR = $$PWD/../bin

# Linux 桌面共享库带 SONAME，升级小版本不破坏已链接的宿主；Android 由 Qt 统一命名
unix:!android: VERSION = 1.0.0

win32: BUILD_SUBDIR = windows
else: unix: BUILD_SUBDIR = linux
# Android：每次 qmake 只构建一个 ABI（build-android.sh 按 ABI 分别调用），
# 目标目录与中间产物都按 ABI 隔离，避免多 ABI 互相覆盖。
android {
    for(abi, ANDROID_ABIS) {
        BUILD_SUBDIR = android/$$abi
        DESTDIR = $$PWD/../bin/android/$$abi
    }
}

OBJECTS_DIR = $$PWD/../build/lib/$$BUILD_SUBDIR/obj
MOC_DIR = $$PWD/../build/lib/$$BUILD_SUBDIR/moc

INCLUDEPATH += $$PWD/include $$PWD/../fileserver/src

win32: LIBS += -lws2_32

# 公共头文件 + 需要 moc 的内部头（HttpServer / OutboundTask / TaskPlanner 是 QObject）
HEADERS += \
    include/fileserver.h \
    $$PWD/../fileserver/src/httpserver.h \
    $$PWD/../fileserver/src/outbound_task.h \
    $$PWD/../fileserver/src/taskplanner.h \
    $$PWD/../fileserver/src/nodeconfig.h \
    $$PWD/../fileserver/src/discovery.h \
    $$PWD/../fileserver/src/transfermanager.h

# 复用 fileserver 的源码，不复制实现；main.cpp / clioptions 不参与。
# 出站任务（--send/--pull/--send-dir/--pull-dir）随库导出，供宿主直接调用目录拉取。
SOURCES += \
    src/fileserver.cpp \
    $$PWD/../fileserver/src/protocol.cpp \
    $$PWD/../fileserver/src/fileservice.cpp \
    $$PWD/../fileserver/src/log.cpp \
    $$PWD/../fileserver/src/filelockregistry.cpp \
    $$PWD/../fileserver/src/fileindex.cpp \
    $$PWD/../fileserver/src/ratelimiter.cpp \
    $$PWD/../fileserver/src/quotastate.cpp \
    $$PWD/../fileserver/src/servercore.cpp \
    $$PWD/../fileserver/src/httpserver.cpp \
    $$PWD/../fileserver/src/inbound_session.cpp \
    $$PWD/../fileserver/src/outbound_task.cpp \
    $$PWD/../fileserver/src/taskplanner.cpp \
    $$PWD/../fileserver/src/ftpclient.cpp \
    $$PWD/../fileserver/src/nodeconfig.cpp \
    $$PWD/../fileserver/src/discovery.cpp \
    $$PWD/../fileserver/src/transfermanager.cpp
